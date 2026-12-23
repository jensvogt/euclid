// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// C++ includes
#include <atomic>
#include <deque>
#include <mutex>
#include <stdexcept>

// Boost includes
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>

// Euclid includes
#include <euclid/cli/http/HttpClient.h>
#include <euclid/cli/http/WsClient.h>
#include <euclid/core/TlsTrust.h>

namespace Euclid::CLI {

    namespace asio = boost::asio;
    namespace beast = boost::beast;
    namespace http = beast::http;
    namespace ssl = asio::ssl;
    namespace websocket = beast::websocket;
    using tcp = asio::ip::tcp;

    struct WsClient::Impl {
        std::string endpoint;
        Credentials::Entry authentication;
        std::string caCertPath;

        // Declared before the streams that use them, so they are destroyed after.
        asio::io_context ioc;
        std::optional<ssl::context> sslContext;
        std::unique_ptr<websocket::stream<beast::tcp_stream> > plain;
        std::unique_ptr<websocket::stream<beast::ssl_stream<beast::tcp_stream> > > tls;

        beast::flat_buffer buffer;
        bool readPending = false;
        bool readDone = false;
        beast::error_code readError;

        // Touched only on the thread running ioc - see the class comment.
        std::deque<std::string> queue;
        bool writing = false;

        std::atomic<std::size_t> queuedBytes{0};
        std::atomic<bool> open{false};

        mutable std::mutex errorMutex;
        std::string lastError;

        template<class F>
        void withStream(F &&f) {
            if (plain) f(*plain);
            else if (tls) f(*tls);
        }

        void fail(const std::string &why) {
            open = false;
            std::lock_guard lock(errorMutex);
            if (lastError.empty()) lastError = why;
        }

        void closeSocket() {
            beast::error_code ignored;
            withStream([&ignored](auto &ws) { std::ignore = beast::get_lowest_layer(ws).socket().close(ignored); });
        }

        void doWrite() {
            writing = true;
            withStream([this](auto &ws) {
                ws.text(true);
                ws.async_write(asio::buffer(queue.front()), [this](const beast::error_code &ec, std::size_t) {
                    queuedBytes -= queue.front().size();
                    queue.pop_front();
                    writing = false;
                    if (ec) {
                        fail("write failed: " + ec.message());
                        closeSocket();
                        return;
                    }
                    if (!queue.empty()) doWrite();
                });
            });
        }

        // The upgrade request is decorated with everything HttpClient would sign a call with, so
        // the gateway's Authenticate() sees the same credential it sees on any request. Copied in
        // the decorator because Beast builds the upgrade request itself; it runs after Beast has
        // set its own fields, and the signed ones (host, x-euclid-*, the signature) win.
        template<class Ws>
        void handshake(Ws &ws, const std::string &host, const http::request<http::string_body> &signedRequest,
                       websocket::response_type &response, beast::error_code &result, const std::chrono::seconds timeout) {
            websocket::stream_base::timeout options{};
            options.handshake_timeout = timeout;
            options.idle_timeout = websocket::stream_base::none();
            options.keep_alive_pings = false;
            ws.set_option(options);
            ws.set_option(websocket::stream_base::decorator([signedRequest](websocket::request_type &req) {
                for (const auto &field: signedRequest) req.set(field.name_string(), field.value());
            }));
            ws.async_handshake(response, host, "/", [&result](const beast::error_code &ec) { result = ec; });
        }
    };

    WsClient::WsClient(std::string endpoint, Credentials::Entry authentication, std::string caCertPath)
        : _impl(std::make_unique<Impl>()) {
        _impl->endpoint = std::move(endpoint);
        _impl->authentication = std::move(authentication);
        _impl->caCertPath = std::move(caCertPath);
    }

    WsClient::~WsClient() {
        if (_impl) _impl->closeSocket();
    }

    void WsClient::Connect(const std::chrono::seconds timeout) {

        auto &impl = *_impl;
        const auto [scheme, host, port] = HttpClient::ParseEndpointParts(impl.endpoint);
        // x-euclid-target/-action are part of what a signature covers, so they are set; the
        // gateway does not route an upgrade by them.
        const auto signedRequest = HttpClient::BuildSignedRequest(impl.endpoint, "gateway", "websocket", impl.authentication);

        tcp::resolver resolver(impl.ioc);
        const auto endpoints = resolver.resolve(host, port);

        beast::error_code result;
        websocket::response_type response;

        if (scheme == "https") {
            impl.sslContext.emplace(ssl::context::tlsv12_client);
            Core::Tls::UseSystemTrustStore(impl.sslContext->native_handle());
            if (!impl.caCertPath.empty()) impl.sslContext->load_verify_file(impl.caCertPath);
            impl.tls = std::make_unique<websocket::stream<beast::ssl_stream<beast::tcp_stream> > >(impl.ioc, *impl.sslContext);
            auto &ws = *impl.tls;
            if (!SSL_set_tlsext_host_name(ws.next_layer().native_handle(), host.c_str())) {
                throw std::runtime_error("failed to set TLS server name for " + host);
            }
            ws.next_layer().set_verify_mode(ssl::verify_peer);
            // The same host check HttpClient applies - see SendTls() there for why.
            const auto verifyHost = host.size() > 2 && host.front() == '[' && host.back() == ']' ? host.substr(1, host.size() - 2) : host;
            X509_VERIFY_PARAM *verifyParam = SSL_get0_param(ws.next_layer().native_handle());
            X509_VERIFY_PARAM_set_hostflags(verifyParam, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
            if (X509_VERIFY_PARAM_set1_ip_asc(verifyParam, verifyHost.c_str()) != 1
                && X509_VERIFY_PARAM_set1_host(verifyParam, verifyHost.c_str(), 0) != 1) {
                throw std::runtime_error("failed to set the TLS host to verify for " + host);
            }

            beast::get_lowest_layer(ws).expires_after(timeout);
            beast::get_lowest_layer(ws).async_connect(endpoints, [&](const beast::error_code &ec, const tcp::endpoint &) {
                if (ec) {
                    result = ec;
                    return;
                }
                ws.next_layer().async_handshake(ssl::stream_base::client, [&](const beast::error_code &tlsEc) {
                    if (tlsEc) {
                        result = tlsEc;
                        return;
                    }
                    // The websocket keeps its own timers from here on, and the two must not race.
                    beast::get_lowest_layer(ws).expires_never();
                    impl.handshake(ws, host, signedRequest, response, result, timeout);
                });
            });
        } else {
            impl.plain = std::make_unique<websocket::stream<beast::tcp_stream> >(impl.ioc);
            auto &ws = *impl.plain;
            beast::get_lowest_layer(ws).expires_after(timeout);
            beast::get_lowest_layer(ws).async_connect(endpoints, [&](const beast::error_code &ec, const tcp::endpoint &) {
                if (ec) {
                    result = ec;
                    return;
                }
                beast::get_lowest_layer(ws).expires_never();
                impl.handshake(ws, host, signedRequest, response, result, timeout);
            });
        }

        impl.ioc.run();
        impl.ioc.restart();

        if (result) {
            impl.closeSocket();
            // A refused upgrade is an HTTP answer, and its body is the gateway's explanation.
            if (result == websocket::error::upgrade_declined && response.result_int() != 0) {
                throw std::runtime_error("the gateway at " + impl.endpoint + " refused the websocket: HTTP " + std::to_string(response.result_int())
                                         + (response.body().empty() ? std::string{} : " " + response.body()));
            }
            throw std::runtime_error("failed to open a websocket to " + impl.endpoint + ": " + result.message());
        }

        // Once open, nothing on this side times the connection out: the server pings it and Beast
        // answers, and a dead peer shows as a failed read or write.
        impl.withStream([](auto &ws) {
            auto options = websocket::stream_base::timeout::suggested(beast::role_type::client);
            options.keep_alive_pings = true;
            options.idle_timeout = std::chrono::seconds(120);
            ws.set_option(options);
            ws.read_message_max(64 * 1024 * 1024);
        });
        impl.open = true;
    }

    std::optional<std::string> WsClient::Read(const std::optional<std::chrono::milliseconds> timeout, bool *timedOut) {

        auto &impl = *_impl;
        if (timedOut != nullptr) *timedOut = false;
        if (!impl.open && !impl.readPending) return std::nullopt;

        if (!impl.readPending) {
            impl.readPending = true;
            impl.readDone = false;
            impl.buffer.consume(impl.buffer.size());
            impl.withStream([&impl](auto &ws) {
                ws.async_read(impl.buffer, [&impl](const beast::error_code &ec, std::size_t) {
                    impl.readDone = true;
                    impl.readPending = false;
                    impl.readError = ec;
                });
            });
        }

        if (impl.ioc.stopped()) impl.ioc.restart();
        const auto deadline = timeout ? std::chrono::steady_clock::now() + *timeout : std::chrono::steady_clock::time_point::max();
        while (!impl.readDone) {
            const auto ran = timeout ? impl.ioc.run_one_until(deadline) : impl.ioc.run_one();
            if (ran == 0) {
                if (timeout && std::chrono::steady_clock::now() >= deadline) {
                    if (timedOut != nullptr) *timedOut = true;
                    return std::nullopt;
                }
                // Out of work with no read completed - nothing left to wait for.
                impl.fail("connection ended");
                return std::nullopt;
            }
        }

        if (impl.readError) {
            impl.fail(impl.readError == websocket::error::closed ? "closed by the gateway" : impl.readError.message());
            impl.closeSocket();
            return std::nullopt;
        }
        auto text = beast::buffers_to_string(impl.buffer.data());
        impl.buffer.consume(impl.buffer.size());
        return text;
    }

    bool WsClient::Send(std::string text, const bool droppable) {
        auto &impl = *_impl;
        if (!impl.open) return false;
        if (droppable && impl.queuedBytes.load() > kMaxQueuedBytes) return false;
        impl.queuedBytes += text.size();
        asio::post(impl.ioc, [&impl, text = std::move(text)]() mutable {
            if (!impl.open) {
                impl.queuedBytes -= text.size();
                return;
            }
            impl.queue.push_back(std::move(text));
            if (!impl.writing) impl.doWrite();
        });
        return true;
    }

    void WsClient::Close() {
        auto &impl = *_impl;
        impl.fail("closed");
        // Posted: the stream belongs to whichever thread runs ioc, which is the one in Read().
        asio::post(impl.ioc, [&impl] { impl.closeSocket(); });
    }

    bool WsClient::IsOpen() const {
        return _impl->open;
    }

    std::string WsClient::LastError() const {
        std::lock_guard lock(_impl->errorMutex);
        return _impl->lastError;
    }

}// namespace Euclid::CLI
