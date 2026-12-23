// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include <euclid/cli/http/HttpClient.h>

// Euclid includes
#include <euclid/core/Configuration.h>
#include <euclid/core/HttpSignature.h>
#include <euclid/core/SigV4.h>
#include <euclid/core/TlsTrust.h>

namespace Euclid::CLI {

    namespace asio = boost::asio;
    namespace beast = boost::beast;
    namespace http = beast::http;
    namespace ssl = asio::ssl;
    using tcp = asio::ip::tcp;

    namespace {

        // How long one exchange - connect, send, answer - may take before it is given up on. One
        // value for the whole process, set once from the global --timeout option before any
        // request: every action constructs its own HttpClient, and threading a value through all
        // of them would change hundreds of call sites to say the same thing.
        std::chrono::seconds g_timeout{HttpClient::kDefaultTimeout};

        http::verb ToVerb(const HttpMethod method) {
            switch (method) {
                case HttpMethod::GET:
                    return http::verb::get;
                case HttpMethod::POST:
                    return http::verb::post;
                case HttpMethod::PUT:
                    return http::verb::put;
                case HttpMethod::DEL:
                    return http::verb::delete_;
            }
            throw std::runtime_error("unknown HTTP method");
        }

        void SetCommonHeaders(http::request<http::string_body> &request, const std::string &host, const std::string &target, const std::string &action, const Credentials::Entry &authentication) {
            request.set(http::field::host, host);
            request.set(http::field::user_agent, "euclid-cli");
            request.set(http::field::accept, "application/json");
            request.set("x-euclid-target", target);
            request.set("x-euclid-action", action);
            request.set("x-euclid-region", authentication.region);
            request.set("x-euclid-account-id", authentication.accountId);
            request.set("x-euclid-user-id", authentication.userId);
            if (!authentication.nameSpace.empty()) {
                request.set("x-euclid-namespace", authentication.nameSpace);
            }
        }

        // Which signature scheme a signed request uses: RFC 9421 unless the caller asked for
        // SigV4 (--signature sigv4, or euclid.cli.signature in the config file). Both prove the
        // same thing with the same access key.
        bool UseHttpSignature() {
            // RFC 9421 by default. It is the open standard for the same job, it is what euclid's
            // own applications already sign with, and unlike SigV4 it binds the body through a
            // Content-Digest header that is meaningful on its own rather than through a hash
            // folded into a proprietary canonical string. SigV4 stays selectable - the server
            // accepts both, and a script pinned to it keeps working - but nothing chooses it now
            // unless it is asked for by name.
            const auto scheme = Core::Configuration::instance().getOr<std::string>("euclid.cli.signature", "rfc9421");
            return scheme != "sigv4";
        }

        // Service calls (everything but the access module itself) are signed when an access key
        // is configured, matching how real Euclid SDKs authenticate; access-module calls
        // (login/register/access-key management) always use the bearer token, since there's no
        // access key yet at login time and key management is euclid's own session auth, not an
        // euclid service call.
        void AuthenticateRequest(http::request<http::string_body> &request, const std::string &target, const Credentials::Entry &authentication) {
            if (target != "eam" && !authentication.accessKeyId.empty() && !authentication.secretAccessKey.empty()) {
                if (UseHttpSignature()) {
                    Core::HttpSignature::Sign(request, authentication.accessKeyId, authentication.secretAccessKey);
                } else {
                    Core::SigV4::Sign(request, authentication.accessKeyId, authentication.secretAccessKey, authentication.region, target);
                }
            } else if (!authentication.token.empty()) {
                request.set(http::field::authorization, "Bearer " + authentication.token);
            }
        }

        http::request<http::string_body> BuildRequest(const HttpMethod method, const std::string &host, const std::string &target, const std::string &action, const boost::json::value *body, const std::vector<std::pair<std::string, std::string> > &extraHeaders, const Credentials::Entry &authentication) {

            http::request<http::string_body> request(ToVerb(method), "/", 11);
            SetCommonHeaders(request, host, target, action, authentication);
            for (const auto &[name, value]: extraHeaders) {
                request.set(name, value);
            }
            if (body != nullptr) {
                request.set(http::field::content_type, "application/json");
                request.body() = boost::json::serialize(*body);
                request.prepare_payload();
            }
            AuthenticateRequest(request, target, authentication);
            return request;
        }

        // Bodies here are opaque bytes rather than a boost::json::value - request-specific
        // metadata that would normally be a JSON field (e.g. upload ID, part number) travels in
        // extraHeaders instead, alongside the same x-euclid-* headers every other request sends.
        http::request<http::string_body> BuildBinaryRequest(const std::string &host, const std::string &target, const std::string &action, const std::vector<std::pair<std::string, std::string> > &extraHeaders, const std::string &data, const Credentials::Entry &authentication) {

            http::request<http::string_body> request(http::verb::post, "/", 11);
            SetCommonHeaders(request, host, target, action, authentication);
            for (const auto &[name, value]: extraHeaders) {
                request.set(name, value);
            }
            request.set(http::field::content_type, "application/octet-stream");
            request.body() = data;
            request.prepare_payload();
            AuthenticateRequest(request, target, authentication);
            return request;
        }

        using EndpointParts = HttpClient::EndpointParts;

        EndpointParts ParseEndpoint(const std::string &endpoint) {
            const boost::system::result<boost::urls::url_view> parsed = boost::urls::parse_uri(endpoint);
            if (!parsed) {
                throw std::runtime_error("invalid endpoint '" + endpoint + "': " + parsed.error().message());
            }

            const boost::urls::url_view &url = *parsed;
            const auto scheme = url.scheme().empty() ? "http" : std::string(url.scheme());
            const auto host = std::string(url.host());
            const auto port = url.has_port() ? std::string(url.port()) : (scheme == "https" ? "443" : "80");
            return {scheme, host, port};
        }

        HttpResponse ToHttpResponse(const http::response<http::string_body> &response) {
            HttpResponse result;
            result.statusCode = static_cast<int>(response.result_int());
            if (!response.body().empty()) {
                boost::system::error_code ec;
                result.body = boost::json::parse(response.body(), ec);
                if (ec) {
                    result.body = boost::json::value(response.body());
                }
            }
            return result;
        }

        // Boost.Beast's tcp_stream/ssl_stream timeout support (armed below via expires_after)
        // only takes effect for ASYNCHRONOUS operations - the synchronous connect/write/read
        // overloads silently ignore it and can block forever. That's what let a single orphaned
        // connection (e.g. from the gateway's autoscaler killing an instance mid-request) hang an
        // entire multi-part upload with no error and no retry. Running the whole exchange as one
        // chained async pipeline, driven by a single ioc.run(), makes the configured timeout real:
        // if any step stalls past the timeout, the stream's internal timer cancels it and the pending
        // handler gets an error instead of hanging.

        http::response<http::string_body> SendPlain(asio::io_context &ioc, const tcp::resolver::results_type &endpoints, const http::request<http::string_body> &request) {
            beast::tcp_stream stream(ioc);
            stream.expires_after(g_timeout);

            beast::error_code opEc;
            beast::flat_buffer buffer;
            http::response<http::string_body> response;

            stream.async_connect(endpoints, [&](const beast::error_code &ec, const tcp::endpoint &) {
                if (ec) {
                    opEc = ec;
                    return;
                }
                http::async_write(stream, request, [&](const beast::error_code &writeEc, std::size_t) {
                    if (writeEc) {
                        opEc = writeEc;
                        return;
                    }
                    http::async_read(stream, buffer, response, [&](const beast::error_code &readEc, std::size_t) {
                        opEc = readEc;
                    });
                });
            });

            ioc.run();

            beast::error_code ec;
            std::ignore = stream.socket().shutdown(tcp::socket::shutdown_both, ec);

            if (opEc) throw boost::system::system_error(opEc);
            return response;
        }

        http::response<http::string_body> SendTls(asio::io_context &ioc, const tcp::resolver::results_type &endpoints, const std::string &host, const http::request<http::string_body> &request, const std::string &caCertPath) {
            ssl::context ctx(ssl::context::tlsv12_client);
            Core::Tls::UseSystemTrustStore(ctx.native_handle());
            if (!caCertPath.empty()) {
                ctx.load_verify_file(caCertPath);
            }

            beast::ssl_stream<beast::tcp_stream> stream(ioc, ctx);
            if (!SSL_set_tlsext_host_name(stream.native_handle(), host.c_str())) {
                throw std::runtime_error("failed to set TLS server name for " + host);
            }
            stream.set_verify_mode(ssl::verify_peer);

            // And issued for the host this connects to, not merely signed by something trusted.
            // Without it any certificate the CA file vouches for was accepted for any address -
            // which is also how a gateway certificate naming nothing at all went unnoticed here
            // while every Java application on a worker refused it. An IP-literal endpoint is
            // matched against the certificate's IP alternative names, without the brackets an
            // IPv6 URL host carries.
            //
            // OpenSSL's own check rather than asio's host_name_verification callback, because a
            // mismatch then shows in SSL_get_verify_result and can be said as such below, instead
            // of as the bare "certificate verify failed" every other trust failure also produces.
            const auto verifyHost = host.size() > 2 && host.front() == '[' && host.back() == ']' ? host.substr(1, host.size() - 2) : host;
            X509_VERIFY_PARAM *verifyParam = SSL_get0_param(stream.native_handle());
            X509_VERIFY_PARAM_set_hostflags(verifyParam, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
            if (X509_VERIFY_PARAM_set1_ip_asc(verifyParam, verifyHost.c_str()) != 1
                && X509_VERIFY_PARAM_set1_host(verifyParam, verifyHost.c_str(), 0) != 1) {
                throw std::runtime_error("failed to set the TLS host to verify for " + host);
            }

            beast::get_lowest_layer(stream).expires_after(g_timeout);

            beast::error_code opEc;
            beast::flat_buffer buffer;
            http::response<http::string_body> response;

            beast::get_lowest_layer(stream).async_connect(endpoints, [&](const beast::error_code &ec, const tcp::endpoint &) {
                if (ec) {
                    opEc = ec;
                    return;
                }
                stream.async_handshake(ssl::stream_base::client, [&](const beast::error_code &handshakeEc) {
                    if (handshakeEc) {
                        opEc = handshakeEc;
                        return;
                    }
                    http::async_write(stream, request, [&](const beast::error_code &writeEc, std::size_t) {
                        if (writeEc) {
                            opEc = writeEc;
                            return;
                        }
                        http::async_read(stream, buffer, response, [&](const beast::error_code &readEc, std::size_t) {
                            opEc = readEc;
                        });
                    });
                });
            });

            ioc.run();

            // Read before the socket goes, while the SSL object still holds the handshake's result.
            const auto verifyResult = SSL_get_verify_result(stream.native_handle());

            // Deliberately does NOT call stream.shutdown() here (the SSL "close_notify"
            // handshake): unlike every other operation on this stream, that overload is
            // *synchronous* and, per this function's opening comment, is NOT covered by
            // expires_after() - it blocks waiting for the peer to send its own close_notify back,
            // and hangs forever if that never arrives (e.g. a backend that resets the connection
            // right after responding instead of performing a clean mutual TLS shutdown, which is
            // common enough in practice to matter: this connection is discarded either way, so a
            // graceful close buys nothing worth risking a permanent hang for). Closing the
            // underlying TCP socket directly tears the connection down immediately regardless of
            // what the peer does.
            beast::get_lowest_layer(stream).close();

            if (opEc && (verifyResult == X509_V_ERR_HOSTNAME_MISMATCH || verifyResult == X509_V_ERR_IP_ADDRESS_MISMATCH)) {
                throw std::runtime_error("the server's TLS certificate is not issued for " + verifyHost
                                         + " - reissue it with " + verifyHost + " among its subject alternative names");
            }
            if (opEc) throw boost::system::system_error(opEc);
            return response;
        }

    }

    HttpClient::EndpointParts HttpClient::ParseEndpointParts(const std::string &endpoint) {
        return ParseEndpoint(endpoint);
    }

    http::request<http::string_body> HttpClient::BuildSignedRequest(const std::string &endpoint, const std::string &target, const std::string &action,
                                                                    const Credentials::Entry &authentication) {
        const auto parts = ParseEndpoint(endpoint);
        return BuildRequest(HttpMethod::GET, parts.host, target, action, nullptr, {}, authentication);
    }

    bool HttpResponse::IsSuccess() const {
        return statusCode >= 200 && statusCode < 300;
    }

    bool BinaryHttpResponse::IsSuccess() const {
        return statusCode >= 200 && statusCode < 300;
    }

    void HttpClient::SetTimeout(const std::chrono::seconds timeout) {
        g_timeout = timeout;
    }

    std::chrono::seconds HttpClient::Timeout() {
        return g_timeout;
    }

    HttpClient::HttpClient(std::string endpoint, Credentials::Entry authentication, std::string caCertPath) : _endpoint(std::move(endpoint)), _authentication(std::move(authentication)), _caCertPath(std::move(caCertPath)) {}

    http::response<http::string_body> HttpClient::Transmit(const std::string &target, const std::string &action, const http::request<http::string_body> &request) const {
        const auto [scheme, host, port] = ParseEndpoint(_endpoint);

        try {
            asio::io_context ioc;
            tcp::resolver resolver(ioc);
            const tcp::resolver::results_type endpoints = resolver.resolve(host, port);

            if (scheme == "https") {
                return SendTls(ioc, endpoints, host, request, _caCertPath);
            }
            return SendPlain(ioc, endpoints, request);
        } catch (const boost::system::system_error &ex) {
            // Said with the limit and the way to raise it: "closed due to a timeout" alone reads as
            // the server being down, when it is usually a request that needs longer than allowed.
            std::string message = "failed to reach " + _endpoint + " (target=" + target + ", action=" + action + "): " + ex.code().message();
            if (ex.code() == beast::error::timeout) {
                message += " after " + std::to_string(g_timeout.count()) + " s; give it longer with euclid-cli --timeout <seconds>";
            }
            throw std::runtime_error(message);
        }
    }

    HttpResponse HttpClient::Send(const HttpMethod method, const std::string &target, const std::string &action, const boost::json::value *body, const std::vector<std::pair<std::string, std::string> > &extraHeaders) const {
        const auto [scheme, host, port] = ParseEndpoint(_endpoint);
        const http::request<http::string_body> request = BuildRequest(method, host, target, action, body, extraHeaders, _authentication);
        return ToHttpResponse(Transmit(target, action, request));
    }

    HttpResponse HttpClient::Get(const std::string &target, const std::string &action) const {
        return Send(HttpMethod::GET, target, action, nullptr);
    }

    HttpResponse HttpClient::Post(const std::string &target, const std::string &action, const boost::json::value &body, const std::vector<std::pair<std::string, std::string> > &extraHeaders) const {
        return Send(HttpMethod::POST, target, action, &body, extraHeaders);
    }

    HttpResponse HttpClient::Put(const std::string &target, const std::string &action, const boost::json::value &body) const {
        return Send(HttpMethod::PUT, target, action, &body);
    }

    HttpResponse HttpClient::Delete(const std::string &target, const std::string &action) const {
        return Send(HttpMethod::DEL, target, action, nullptr);
    }

    HttpResponse HttpClient::PostBinary(const std::string &target, const std::string &action, const std::vector<std::pair<std::string, std::string> > &extraHeaders, const std::string &data) const {
        const auto [scheme, host, port] = ParseEndpoint(_endpoint);
        const http::request<http::string_body> request = BuildBinaryRequest(host, target, action, extraHeaders, data, _authentication);
        return ToHttpResponse(Transmit(target, action, request));
    }

    BinaryHttpResponse HttpClient::PostForBinary(const std::string &target, const std::string &action, const std::vector<std::pair<std::string, std::string> > &extraHeaders) const {
        const auto [scheme, host, port] = ParseEndpoint(_endpoint);
        const http::request<http::string_body> request = BuildRequest(HttpMethod::POST, host, target, action, nullptr, extraHeaders, _authentication);
        const auto raw = Transmit(target, action, request);

        BinaryHttpResponse result;
        result.statusCode = static_cast<int>(raw.result_int());
        if (result.IsSuccess()) {
            result.data = raw.body();
        } else if (!raw.body().empty()) {
            boost::system::error_code ec;
            result.errorBody = boost::json::parse(raw.body(), ec);
            if (ec) result.errorBody = boost::json::value(raw.body());
        }
        return result;
    }

    BinaryHttpResponse HttpClient::PostBinaryForBinary(const std::string &target, const std::string &action, const std::vector<std::pair<std::string, std::string> > &extraHeaders, const std::string &data) const {
        const auto [scheme, host, port] = ParseEndpoint(_endpoint);
        const http::request<http::string_body> request = BuildBinaryRequest(host, target, action, extraHeaders, data, _authentication);
        const auto raw = Transmit(target, action, request);

        BinaryHttpResponse result;
        result.statusCode = static_cast<int>(raw.result_int());
        if (result.IsSuccess()) {
            result.data = raw.body();
        } else if (!raw.body().empty()) {
            boost::system::error_code ec;
            result.errorBody = boost::json::parse(raw.body(), ec);
            if (ec) result.errorBody = boost::json::value(raw.body());
        }
        return result;
    }

}