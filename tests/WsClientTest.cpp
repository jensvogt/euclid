// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#define BOOST_TEST_MODULE WsClientTest
#include <boost/test/unit_test.hpp>

// C++ includes
#include <thread>

// Boost includes
#include <boost/asio/ip/tcp.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>

// Euclid includes
#include <euclid/cli/http/WsClient.h>

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace websocket = beast::websocket;
using tcp = asio::ip::tcp;

namespace {

    // One connection, served on a thread of its own over a real socket: accepts the upgrade only
    // with the bearer token the client was given - the way the gateway authenticates the upgrade
    // request like any other - and then echoes every message back.
    struct EchoServer {
        asio::io_context ioc;
        tcp::acceptor acceptor{ioc, tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0)};
        std::thread thread;
        std::string seenAuthorization;
        std::string seenAccount;

        EchoServer() {
            thread = std::thread([this] {
                try {
                    tcp::socket socket = acceptor.accept();
                    beast::flat_buffer buffer;
                    http::request<http::string_body> req;
                    http::read(socket, buffer, req);
                    seenAuthorization = std::string(req[http::field::authorization]);
                    seenAccount = std::string(req["x-euclid-account-id"]);
                    if (seenAuthorization != "Bearer good-token") {
                        http::response<http::string_body> res{http::status::unauthorized, 11};
                        res.body() = R"({"message":"Missing or invalid bearer token"})";
                        res.prepare_payload();
                        http::write(socket, res);
                        return;
                    }
                    websocket::stream<tcp::socket> ws(std::move(socket));
                    ws.accept(req);
                    while (true) {
                        beast::flat_buffer message;
                        ws.read(message);
                        ws.text(true);
                        ws.write(message.data());
                    }
                } catch (const std::exception &) {
                    // The client went away - the end of the test.
                }
            });
        }

        ~EchoServer() {
            if (thread.joinable()) thread.join();
        }

        [[nodiscard]] std::string endpoint() const {
            return "http://127.0.0.1:" + std::to_string(acceptor.local_endpoint().port());
        }
    };

    Euclid::CLI::Credentials::Entry credentials(const std::string &token) {
        Euclid::CLI::Credentials::Entry entry;
        entry.token = token;
        entry.accountId = "000000000000";
        entry.region = "eu-central-1";
        return entry;
    }

}// namespace

BOOST_AUTO_TEST_CASE(Connect_SendsTheCredentialAndEchoes) {
    EchoServer server;
    {
        Euclid::CLI::WsClient client(server.endpoint(), credentials("good-token"));
        client.Connect(std::chrono::seconds(5));
        BOOST_CHECK(client.IsOpen());

        // Queued from another thread while this one waits in Read(), which is what carries it out.
        std::thread sender([&client] { client.Send(R"({"type":"logs-subscribe"})"); });
        const auto echoed = client.Read(std::chrono::milliseconds(5000));
        sender.join();
        BOOST_REQUIRE(echoed.has_value());
        BOOST_CHECK_EQUAL(*echoed, R"({"type":"logs-subscribe"})");

        bool timedOut = false;
        BOOST_CHECK(!client.Read(std::chrono::milliseconds(50), &timedOut).has_value());
        BOOST_CHECK(timedOut);

        client.Close();
        BOOST_CHECK(!client.Read(std::chrono::milliseconds(2000)).has_value());
    }
    BOOST_CHECK_EQUAL(server.seenAuthorization, "Bearer good-token");
    BOOST_CHECK_EQUAL(server.seenAccount, "000000000000");
}

BOOST_AUTO_TEST_CASE(Connect_RefusedUpgrade_SaysWhy) {
    EchoServer server;
    Euclid::CLI::WsClient client(server.endpoint(), credentials("bad-token"));
    try {
        client.Connect(std::chrono::seconds(5));
        BOOST_FAIL("expected the upgrade to be refused");
    } catch (const std::runtime_error &e) {
        const std::string what = e.what();
        BOOST_CHECK_MESSAGE(what.find("401") != std::string::npos, what);
        BOOST_CHECK_MESSAGE(what.find("invalid bearer token") != std::string::npos, what);
    }
}
