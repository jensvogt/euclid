// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#define BOOST_TEST_MODULE SmtpClientTest
#include <boost/test/unit_test.hpp>

#include <chrono>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/read_until.hpp>
#include <boost/asio/write.hpp>

#include <euclid/core/CryptoUtils.h>
#include <euclid/core/SmtpClient.h>

using namespace Euclid::Core;
namespace net = boost::asio;
using tcp = net::ip::tcp;

// The client against a scripted server on loopback: what it says, in what order, and which of
// the server's refusals it reports as worth trying again. Plain text only - TLS needs a
// certificate this test would have to carry, and the upgrade itself is OpenSSL's.

namespace {

    // Answers each command with what respond() returns for it, one connection, then stops.
    // The DATA content is collected rather than answered line by line, as a server does.
    class FakeSmtpServer {

    public:

        using Respond = std::function<std::string(const std::string &command)>;

        explicit FakeSmtpServer(Respond respond, std::string greeting = "220 fake.test ESMTP") : _acceptor(_ioc, tcp::endpoint(net::ip::address_v4::loopback(), 0)),
                                                                                                  _respond(std::move(respond)), _greeting(std::move(greeting)) {
            _thread = std::thread([this] { serve(); });
        }

        ~FakeSmtpServer() {
            // A blocking accept is not woken by closing the acceptor from another thread, so a
            // test that never connected connects here, and the server thread ends on its own.
            {
                boost::system::error_code ignored;
                net::io_context ioc;
                tcp::socket socket(ioc);
                socket.connect(_acceptor.local_endpoint(), ignored);
                socket.close(ignored);
            }
            if (_thread.joinable()) _thread.join();
        }

        [[nodiscard]] std::string port() const { return std::to_string(_acceptor.local_endpoint().port()); }

        [[nodiscard]] std::vector<std::string> commands() {
            std::lock_guard lock(_mutex);
            return _commands;
        }

        [[nodiscard]] std::string data() {
            std::lock_guard lock(_mutex);
            return _data;
        }

    private:

        void serve() {
            try {
                tcp::socket socket(_ioc);
                _acceptor.accept(socket);
                if (_greeting.empty()) {
                    // Says nothing at all, for as long as the client is willing to wait.
                    std::string ignored;
                    boost::system::error_code ec;
                    net::read_until(socket, net::dynamic_buffer(ignored), "\r\n", ec);
                    return;
                }
                net::write(socket, net::buffer(_greeting + "\r\n"));

                std::string in;
                bool inData = false;
                for (;;) {
                    boost::system::error_code ec;
                    const auto n = net::read_until(socket, net::dynamic_buffer(in), "\r\n", ec);
                    if (ec) return;
                    const auto line = in.substr(0, n - 2);
                    in.erase(0, n);

                    if (inData) {
                        if (line == ".") {
                            inData = false;
                            net::write(socket, net::buffer(_respond("<end of data>") + "\r\n"));
                        } else {
                            std::lock_guard lock(_mutex);
                            _data += line + "\r\n";
                        }
                        continue;
                    }
                    {
                        std::lock_guard lock(_mutex);
                        _commands.push_back(line);
                    }
                    const auto reply = _respond(line);
                    net::write(socket, net::buffer(reply + "\r\n"));
                    if (line == "DATA" && reply.starts_with("354")) inData = true;
                    if (line == "QUIT") return;
                }
            } catch (const std::exception &) {
                // The acceptor closed under it: the test is over.
            }
        }

        net::io_context _ioc;
        tcp::acceptor _acceptor;
        Respond _respond;
        std::string _greeting;
        std::thread _thread;
        std::mutex _mutex;
        std::vector<std::string> _commands;
        std::string _data;
    };

    // A server that accepts everything, and offers what extensions says after EHLO.
    FakeSmtpServer::Respond accepting(const std::vector<std::string> &extensions = {}) {
        return [extensions](const std::string &command) -> std::string {
            if (command.starts_with("EHLO")) {
                std::string reply = extensions.empty() ? "250 fake.test" : "250-fake.test";
                for (std::size_t i = 0; i < extensions.size(); ++i) reply += "\r\n250" + std::string(i + 1 == extensions.size() ? " " : "-") + extensions[i];
                return reply;
            }
            if (command == "DATA") return "354 go ahead";
            if (command == "QUIT") return "221 bye";
            return "250 ok";
        };
    }

    SmtpOptions optionsFor(const FakeSmtpServer &server, const SmtpSecurity security = SmtpSecurity::OPPORTUNISTIC) {
        SmtpOptions options;
        options.host = "127.0.0.1";
        options.port = server.port();
        options.security = security;
        options.heloName = "client.test";
        options.timeout = std::chrono::seconds(5);
        return options;
    }

    EmailMessage message() {
        EmailMessage message;
        message.from = "euclid@example.com";
        message.to = {"ops@example.com"};
        message.subject = "Disk full";
        message.body = "line one\nline two\n";
        message.messageId = "abc@example.com";
        return message;
    }

    std::optional<SmtpError> sendExpectingError(const SmtpOptions &options, const EmailMessage &email) {
        try {
            SendEmail(options, email);
        } catch (const SmtpError &e) {
            return e;
        }
        return std::nullopt;
    }

}// namespace

// ── Addresses ───────────────────────────────────────────────────────────────

BOOST_AUTO_TEST_CASE(PlainAddressesAreValid) {
    BOOST_TEST(IsValidEmailAddress("ops@example.com"));
    BOOST_TEST(IsValidEmailAddress("first.last+tag@mail.example.co.uk"));
    BOOST_TEST(IsValidEmailAddress("root@localhost"));
}

BOOST_AUTO_TEST_CASE(AnythingThatCouldEndACommandOrAHeaderIsNot) {

    // The address goes into RCPT TO:<...> and the To: header: a CR, an LF or an angle bracket
    // would let whoever subscribed write their own command or header.
    BOOST_TEST(!IsValidEmailAddress("ops@example.com\r\nRCPT TO:<other@example.com>"));
    BOOST_TEST(!IsValidEmailAddress("ops@example.com>"));
    BOOST_TEST(!IsValidEmailAddress("Ops <ops@example.com>"));
    BOOST_TEST(!IsValidEmailAddress("ops @example.com"));
    BOOST_TEST(!IsValidEmailAddress("ops@exa mple.com"));
    BOOST_TEST(!IsValidEmailAddress("ops"));
    BOOST_TEST(!IsValidEmailAddress("@example.com"));
    BOOST_TEST(!IsValidEmailAddress("ops@"));
    BOOST_TEST(!IsValidEmailAddress("ops@example..com"));
    BOOST_TEST(!IsValidEmailAddress(".ops@example.com"));
    BOOST_TEST(!IsValidEmailAddress("ops@-example.com"));
}

BOOST_AUTO_TEST_CASE(TheDomainIsLowerCased) {
    BOOST_TEST(EmailDomain("Ops@Example.COM") == "example.com");
}

// ── Message ─────────────────────────────────────────────────────────────────

BOOST_AUTO_TEST_CASE(AsciiHeadersAreLeftAloneAndLineBreaksDropped) {
    BOOST_TEST(EncodeHeaderValue("Disk full") == "Disk full");
    BOOST_TEST(EncodeHeaderValue("Disk full\r\nBcc: everyone@example.com") == "Disk full  Bcc: everyone@example.com");
}

BOOST_AUTO_TEST_CASE(OtherHeadersAreEncodedWordsThatDecodeToTheSameText) {
    const std::string subject = "Prüfung fehlgeschlagen – Grüße aus München, schon wieder und noch länger als eine Zeile";
    const auto encoded = EncodeHeaderValue(subject);

    BOOST_TEST(encoded.starts_with("=?UTF-8?B?"));
    std::string decoded;
    std::size_t start = 0;
    while ((start = encoded.find("=?UTF-8?B?", start)) != std::string::npos) {
        start += 10;
        const auto end = encoded.find("?=", start);
        BOOST_TEST_REQUIRE(end != std::string::npos);
        BOOST_TEST(end - start <= 63);
        decoded += CryptoUtils::Base64Decode(encoded.substr(start, end - start));
        start = end + 2;
    }
    BOOST_TEST(decoded == subject);
}

BOOST_AUTO_TEST_CASE(TheBodyIsBase64WithCanonicalLineEnds) {
    const auto data = BuildEmailMessage(message(), std::chrono::sys_days{std::chrono::year{2026} / 12 / 22} + std::chrono::hours(11));

    BOOST_TEST(data.find("Date: Tue, 22 Dec 2026 11:00:00 +0000\r\n") != std::string::npos);
    BOOST_TEST(data.find("From: euclid@example.com\r\n") != std::string::npos);
    BOOST_TEST(data.find("To: ops@example.com\r\n") != std::string::npos);
    BOOST_TEST(data.find("Message-ID: <abc@example.com>\r\n") != std::string::npos);
    BOOST_TEST(data.find("Auto-Submitted: auto-generated\r\n") != std::string::npos);
    BOOST_TEST(data.find("Content-Transfer-Encoding: base64\r\n") != std::string::npos);

    const auto body = data.substr(data.find("\r\n\r\n") + 4);
    std::string joined;
    for (std::size_t i = 0; i < body.size(); i += 2) {
        const auto end = body.find("\r\n", i);
        joined += body.substr(i, end - i);
        i = end;
    }
    BOOST_TEST(CryptoUtils::Base64Decode(joined) == "line one\r\nline two\r\n");
}

BOOST_AUTO_TEST_CASE(ALineStartingWithADotGetsASecondOne) {
    BOOST_TEST(DotStuff(".\r\nok\r\n..x\r\n") == "..\r\nok\r\n...x\r\n");
}

BOOST_AUTO_TEST_CASE(SecurityNamesParse) {
    BOOST_TEST((SmtpSecurityFromString("STARTTLS") == SmtpSecurity::STARTTLS));
    BOOST_TEST((SmtpSecurityFromString("tls") == SmtpSecurity::TLS));
    BOOST_TEST((SmtpSecurityFromString("none") == SmtpSecurity::NONE));
    BOOST_CHECK_THROW(SmtpSecurityFromString("maybe"), std::invalid_argument);
}

// ── Conversation ────────────────────────────────────────────────────────────

BOOST_AUTO_TEST_CASE(AMessageIsSentInTheOrderTheProtocolWantsIt) {
    FakeSmtpServer server(accepting({"PIPELINING", "SIZE 10240000"}));

    SendEmail(optionsFor(server), message());

    const auto commands = server.commands();
    const std::vector<std::string> expected{"EHLO client.test", "MAIL FROM:<euclid@example.com>", "RCPT TO:<ops@example.com>", "DATA", "QUIT"};
    BOOST_TEST(commands == expected, boost::test_tools::per_element());
    BOOST_TEST(server.data().find("Subject: Disk full\r\n") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(AServerThatDoesNotKnowEhloIsGreetedWithHelo) {
    FakeSmtpServer server([](const std::string &command) -> std::string {
        if (command.starts_with("EHLO")) return "502 what?";
        if (command.starts_with("HELO")) return "250 fake.test";
        if (command == "DATA") return "354 go ahead";
        return "250 ok";
    });

    SendEmail(optionsFor(server), message());

    BOOST_TEST(server.commands().at(1) == "HELO client.test");
}

BOOST_AUTO_TEST_CASE(ARejectedRecipientIsPermanent) {
    FakeSmtpServer server([](const std::string &command) -> std::string {
        if (command.starts_with("RCPT")) return "550 5.1.1 no such user";
        return accepting()(command);
    });

    const auto error = sendExpectingError(optionsFor(server), message());

    BOOST_TEST_REQUIRE(error.has_value());
    BOOST_TEST(error->permanent());
    BOOST_TEST(error->code() == 550);
    BOOST_TEST(std::string(error->what()).find("no such user") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(AGreylistedRecipientIsWorthTryingAgain) {
    FakeSmtpServer server([](const std::string &command) -> std::string {
        if (command.starts_with("RCPT")) return "451 4.7.1 greylisted, try later";
        return accepting()(command);
    });

    const auto error = sendExpectingError(optionsFor(server), message());

    BOOST_TEST_REQUIRE(error.has_value());
    BOOST_TEST(!error->permanent());
    BOOST_TEST(error->code() == 451);
}

BOOST_AUTO_TEST_CASE(AServerThatIsNotThereIsWorthTryingAgain) {
    std::string port;
    {
        // A port that was free a moment ago and has nobody listening now.
        net::io_context ioc;
        tcp::acceptor acceptor(ioc, tcp::endpoint(net::ip::address_v4::loopback(), 0));
        port = std::to_string(acceptor.local_endpoint().port());
    }
    SmtpOptions options;
    options.host = "127.0.0.1";
    options.port = port;
    options.timeout = std::chrono::seconds(5);

    const auto error = sendExpectingError(options, message());

    BOOST_TEST_REQUIRE(error.has_value());
    BOOST_TEST(!error->permanent());
    BOOST_TEST(error->code() == 0);
}

BOOST_AUTO_TEST_CASE(AServerThatNeverAnswersTimesOut) {
    FakeSmtpServer server(accepting(), "");
    auto options = optionsFor(server);
    options.timeout = std::chrono::seconds(1);

    const auto started = std::chrono::steady_clock::now();
    const auto error = sendExpectingError(options, message());

    BOOST_TEST_REQUIRE(error.has_value());
    BOOST_TEST(!error->permanent());
    BOOST_TEST(std::string(error->what()).find("timed out") != std::string::npos);
    BOOST_TEST((std::chrono::steady_clock::now() - started < std::chrono::seconds(4)));
}

BOOST_AUTO_TEST_CASE(RequiredStarttlsThatIsNotOfferedIsAnError) {
    FakeSmtpServer server(accepting());

    const auto error = sendExpectingError(optionsFor(server, SmtpSecurity::STARTTLS), message());

    BOOST_TEST_REQUIRE(error.has_value());
    BOOST_TEST(std::string(error->what()).find("does not offer STARTTLS") != std::string::npos);
    // Nothing of the message went over the unprotected connection.
    for (const auto &command: server.commands()) BOOST_TEST(!command.starts_with("MAIL"));
}

BOOST_AUTO_TEST_CASE(CredentialsAreNeverSentInPlainText) {
    FakeSmtpServer server(accepting({"AUTH PLAIN LOGIN"}));
    auto options = optionsFor(server);
    options.username = "user";
    options.password = "secret";

    const auto error = sendExpectingError(options, message());

    BOOST_TEST_REQUIRE(error.has_value());
    BOOST_TEST(std::string(error->what()).find("unencrypted") != std::string::npos);
    for (const auto &command: server.commands()) BOOST_TEST(!command.starts_with("AUTH"));
}

BOOST_AUTO_TEST_CASE(ADotLineInTheBodyCannotEndTheMessageEarly) {

    // A line holding only "." ends DATA. The body travels base64-encoded, so one in the text
    // reaches the server as part of the encoding and comes back out of it intact.
    FakeSmtpServer server(accepting());
    auto email = message();
    email.body = "before\n.\nafter\n";

    SendEmail(optionsFor(server), email);

    const auto data = server.data();
    const auto body = data.substr(data.find("\r\n\r\n") + 4);
    std::string joined;
    for (std::size_t i = 0; i < body.size(); i += 2) {
        const auto end = body.find("\r\n", i);
        joined += body.substr(i, end - i);
        i = end;
    }
    BOOST_TEST(CryptoUtils::Base64Decode(joined) == "before\r\n.\r\nafter\r\n");
}
