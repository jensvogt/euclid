// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// C++ includes
#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <initializer_list>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

// Boost includes
#include <boost/asio/connect.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/host_name.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/read_until.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/asio/write.hpp>

// Euclid includes
#include <euclid/core/Configuration.h>
#include <euclid/core/CryptoUtils.h>
#include <euclid/core/LogStream.h>
#include <euclid/core/SmtpClient.h>
#include <euclid/core/UuidUtils.h>
#include <euclid/core/TlsTrust.h>

namespace Euclid::Core {

    namespace net = boost::asio;
    namespace ssl = net::ssl;
    using tcp = net::ip::tcp;

    namespace {

        // RFC 5321 4.5.3.1.5 puts a reply line at 512 bytes. Generous, because servers exceed it in
        // their banners, but bounded: a server that never sends CRLF must not be able to make this
        // process buffer without end.
        constexpr std::size_t kMaxReplyBytes = 64 * 1024;

        // Lines a single reply may have, for the same reason.
        constexpr std::size_t kMaxReplyLines = 1000;

        // Raw bytes per RFC 2047 encoded word: 45 bytes are 60 base64 characters, and with
        // "=?UTF-8?B?" and "?=" that stays inside the 75 an encoded word may be.
        constexpr std::size_t kEncodedWordBytes = 45;

        // An ASCII header value longer than this is encoded - and so folded - rather than sent as
        // one line, which must stay under 998 bytes with its name in front.
        constexpr std::size_t kMaxPlainHeaderBytes = 900;

        std::string lower(std::string_view value) {
            std::string out(value);
            std::ranges::transform(out, out.begin(), [](const unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return out;
        }

        std::string upper(std::string_view value) {
            std::string out(value);
            std::ranges::transform(out, out.begin(), [](const unsigned char c) { return static_cast<char>(std::toupper(c)); });
            return out;
        }

        std::string base64(const std::string &data) {
            auto encoded = CryptoUtils::Base64Encode(data);
            std::erase_if(encoded, [](const char c) { return c == '\r' || c == '\n'; });
            return encoded;
        }

        bool isAtext(const unsigned char c) {
            if (std::isalnum(c)) return true;
            return std::string_view("!#$%&'*+-/=?^_`{|}~").find(static_cast<char>(c)) != std::string_view::npos;
        }

        bool isValidDomain(const std::string_view domain) {
            if (domain.empty() || domain.size() > 253) return false;
            std::size_t start = 0;
            while (start <= domain.size()) {
                const auto end = std::min(domain.find('.', start), domain.size());
                const auto label = domain.substr(start, end - start);
                if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-') return false;
                for (const char ch: label) {
                    const auto c = static_cast<unsigned char>(ch);
                    if (!std::isalnum(c) && c != '-') return false;
                }
                start = end + 1;
            }
            return true;
        }

        // Date: as RFC 5322 3.3 writes it, always in UTC. By hand rather than strftime, which wants
        // gmtime_r here and gmtime_s on Windows, and whose day and month names follow the locale.
        std::string rfc5322Date(const std::chrono::system_clock::time_point now) {
            using namespace std::chrono;
            static constexpr std::array<const char *, 7> kDays{"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
            static constexpr std::array<const char *, 12> kMonths{"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
            const auto secs = floor<seconds>(now);
            const auto day = floor<days>(secs);
            const year_month_day ymd{day};
            const weekday wd{day};
            const hh_mm_ss hms{secs - day};
            std::array<char, 64> buffer{};
            std::snprintf(buffer.data(), buffer.size(), "%s, %02u %s %d %02d:%02d:%02d +0000",
                          kDays[wd.c_encoding()], static_cast<unsigned>(ymd.day()), kMonths[static_cast<unsigned>(ymd.month()) - 1],
                          static_cast<int>(ymd.year()), static_cast<int>(hms.hours().count()), static_cast<int>(hms.minutes().count()),
                          static_cast<int>(hms.seconds().count()));
            return buffer.data();
        }

        // A lone LF becomes CRLF, so that the decoded body is in the canonical form RFC 2046
        // asks text to be in - most of what is published here was written with "\n".
        std::string canonicalLineEnds(const std::string_view text) {
            std::string out;
            out.reserve(text.size() + text.size() / 32);
            for (std::size_t i = 0; i < text.size(); ++i) {
                if (text[i] == '\n' && (i == 0 || text[i - 1] != '\r')) out += '\r';
                out += text[i];
            }
            return out;
        }

        struct Reply {
            int code = 0;
            std::vector<std::string> lines;

            [[nodiscard]] std::string text() const {
                std::string joined;
                for (const auto &line: lines) {
                    if (!joined.empty()) joined += ' ';
                    joined += line;
                }
                return std::to_string(code) + " " + joined;
            }
        };

        struct Capabilities {
            bool startTls = false;
            std::vector<std::string> auth;
        };

        // One conversation with one server. Every step is started asynchronously and then run on
        // this session's own io_context for at most the timeout: that is how a blocking call gets a
        // deadline, since a synchronous read on a socket has none.
        class Session {

        public:

            explicit Session(const SmtpOptions &options) : _options(options), _context(ssl::context::tls_client), _resolver(_ioc), _socket(_ioc) {

                _context.set_options(ssl::context::default_workarounds | ssl::context::no_sslv2 | ssl::context::no_sslv3 |
                                     ssl::context::no_tlsv1 | ssl::context::no_tlsv1_1);
                if (verifying()) {
                    _context.set_verify_mode(ssl::verify_peer);
                    Tls::UseSystemTrustStore(_context.native_handle());
                    if (!_options.caCertFile.empty()) {
                        boost::system::error_code ec;
                        _context.load_verify_file(_options.caCertFile, ec);
                        if (ec) throw SmtpError("Could not load CA certificate " + _options.caCertFile + ": " + ec.message(), false);
                    }
                } else {
                    _context.set_verify_mode(ssl::verify_none);
                }
            }

            ~Session() {
                boost::system::error_code ignored;
                _socket.close(ignored);
            }

            Session(const Session &) = delete;

            Session &operator=(const Session &) = delete;

            void connect() {
                tcp::resolver::results_type endpoints;
                run("resolve", [&](auto handler) {
                    _resolver.async_resolve(_options.host, _options.port, [&endpoints, handler](const boost::system::error_code &ec, tcp::resolver::results_type results) mutable {
                        endpoints = std::move(results);
                        handler(ec);
                    });
                });
                run("connect", [&](auto handler) { net::async_connect(_socket, endpoints, handler); });
                if (_options.security == SmtpSecurity::TLS) handshake();
            }

            // STARTTLS has been answered with 220: the next bytes on the wire are TLS.
            void startTls() {
                // Anything the server sent after its 220 arrived in plain text and would be read as
                // if it had come over TLS - a man in the middle's way of answering the commands that
                // follow (CVE-2011-0411 and its many relatives).
                if (!_in.empty()) throw SmtpError("Server sent data after its STARTTLS reply, server: " + _options.host, false);
                handshake();
            }

            [[nodiscard]] bool encrypted() const { return _tls != nullptr; }

            Reply read() {
                Reply reply;
                for (;;) {
                    const auto end = _in.find("\r\n");
                    if (end == std::string::npos) {
                        run("read reply", [&](auto handler) {
                            if (_tls) net::async_read_until(*_tls, net::dynamic_buffer(_in, kMaxReplyBytes), "\r\n", handler);
                            else net::async_read_until(_socket, net::dynamic_buffer(_in, kMaxReplyBytes), "\r\n", handler);
                        });
                        continue;
                    }
                    const std::string line = _in.substr(0, end);
                    _in.erase(0, end + 2);

                    const bool digits = line.size() >= 3 && std::isdigit(static_cast<unsigned char>(line[0])) &&
                                        std::isdigit(static_cast<unsigned char>(line[1])) && std::isdigit(static_cast<unsigned char>(line[2]));
                    const bool separator = line.size() == 3 || line[3] == ' ' || line[3] == '-';
                    if (!digits || !separator) throw SmtpError("Malformed reply from " + _options.host + ": " + line.substr(0, 200), false);

                    const int code = std::stoi(line.substr(0, 3));
                    if (reply.lines.empty()) reply.code = code;
                    else if (code != reply.code) throw SmtpError("Malformed multi-line reply from " + _options.host, false);
                    reply.lines.push_back(line.size() > 4 ? line.substr(4) : std::string());

                    if (line.size() == 3 || line[3] == ' ') return reply;
                    if (reply.lines.size() > kMaxReplyLines) throw SmtpError("Reply from " + _options.host + " has too many lines", false);
                }
            }

            void write(const std::string &data) {
                run("write", [&](auto handler) {
                    if (_tls) net::async_write(*_tls, net::buffer(data), handler);
                    else net::async_write(_socket, net::buffer(data), handler);
                });
            }

            Reply command(const std::string &line) {
                write(line + "\r\n");
                return read();
            }

            Capabilities hello() {
                const auto name = heloName();
                auto reply = command("EHLO " + name);
                Capabilities capabilities;
                if (reply.code == 250) {
                    // The first line is the server's name; each one after is an extension.
                    for (std::size_t i = 1; i < reply.lines.size(); ++i) {
                        const auto line = upper(reply.lines[i]);
                        if (line == "STARTTLS") capabilities.startTls = true;
                        else if (line.starts_with("AUTH ") || line.starts_with("AUTH=")) {
                            std::size_t start = 5;
                            while (start < line.size()) {
                                const auto end = std::min(line.find(' ', start), line.size());
                                if (end > start) capabilities.auth.push_back(line.substr(start, end - start));
                                start = end + 1;
                            }
                        }
                    }
                    return capabilities;
                }
                // A server old enough not to know EHLO knows HELO, and offers no extensions at all.
                if (reply.code >= 500) {
                    reply = command("HELO " + name);
                    if (reply.code == 250) return capabilities;
                }
                throw SmtpError("Server refused EHLO: " + reply.text(), false, reply.code);
            }

            void authenticate(const Capabilities &capabilities) {
                // A password is never sent where it can be read off the wire. OPPORTUNISTIC against
                // a server that offers no STARTTLS ends up here, and failing is the point.
                if (!encrypted()) throw SmtpError("Refusing to send SMTP credentials over an unencrypted connection, server: " + _options.host, false);

                const auto offers = [&](const std::string_view mechanism) { return std::ranges::find(capabilities.auth, mechanism) != capabilities.auth.end(); };
                if (offers("PLAIN")) {
                    std::string credentials;
                    credentials += '\0';
                    credentials += _options.username;
                    credentials += '\0';
                    credentials += _options.password;
                    expectAuth(command("AUTH PLAIN " + base64(credentials)), 235);
                } else if (offers("LOGIN")) {
                    expectAuth(command("AUTH LOGIN"), 334);
                    expectAuth(command(base64(_options.username)), 334);
                    expectAuth(command(base64(_options.password)), 235);
                } else {
                    throw SmtpError("Server offers no supported AUTH mechanism (PLAIN, LOGIN), server: " + _options.host, false);
                }
            }

            void quit() {
                try {
                    command("QUIT");
                } catch (const std::exception &) {
                    // The message was accepted before QUIT; how the server says goodbye changes nothing.
                }
            }

        private:

            [[nodiscard]] bool verifying() const {
                return _options.verifyCertificate && (_options.security == SmtpSecurity::STARTTLS || _options.security == SmtpSecurity::TLS);
            }

            [[nodiscard]] std::string heloName() const {
                if (!_options.heloName.empty()) return _options.heloName;
                boost::system::error_code ec;
                const auto name = net::ip::host_name(ec);
                return ec || !isValidDomain(name) ? std::string("localhost") : name;
            }

            void expectAuth(const Reply &reply, const int code) const {
                if (reply.code != code) throw SmtpError("SMTP authentication failed: " + reply.text(), false, reply.code);
            }

            void handshake() {
                _tls = std::make_unique<ssl::stream<tcp::socket &> >(_socket, _context);
                // Without SNI a server behind a shared TLS terminator presents the wrong
                // certificate, and verification then fails for a reason that has nothing to do
                // with what is wrong.
                if (!SSL_set_tlsext_host_name(_tls->native_handle(), _options.host.c_str())) {
                    throw SmtpError("Could not set TLS server name for " + _options.host, false);
                }
                if (verifying()) _tls->set_verify_callback(ssl::host_name_verification(_options.host));
                run("TLS handshake", [&](auto handler) { _tls->async_handshake(ssl::stream_base::client, handler); });
            }

            template<typename Initiate>
            void run(const std::string &what, Initiate &&initiate) {
                bool done = false;
                boost::system::error_code result;
                initiate([&done, &result](const boost::system::error_code &ec, auto &&...) {
                    done = true;
                    result = ec;
                });
                _ioc.restart();
                _ioc.run_for(_options.timeout);
                if (!done) {
                    // Closing cancels what is still outstanding; its handler has to run before the
                    // locals it writes to go out of scope, so the context is run dry here.
                    boost::system::error_code ignored;
                    _resolver.cancel();
                    _socket.close(ignored);
                    _ioc.restart();
                    _ioc.run();
                    throw SmtpError("SMTP " + what + " timed out after " + std::to_string(_options.timeout.count()) + " s, server: " + _options.host, false);
                }
                if (result) throw SmtpError("SMTP " + what + " failed, server: " + _options.host + ": " + result.message(), false);
            }

            const SmtpOptions &_options;
            net::io_context _ioc;
            ssl::context _context;
            tcp::resolver _resolver;
            tcp::socket _socket;
            std::unique_ptr<ssl::stream<tcp::socket &> > _tls;
            std::string _in;
        };

        // A refusal of the envelope or the message is the server's verdict on this message and
        // will not change; anything outside 5xx is the server asking to be asked again.
        void expectEnvelope(const Reply &reply, const std::initializer_list<int> accepted, const std::string &what) {
            if (std::ranges::find(accepted, reply.code) != accepted.end()) return;
            throw SmtpError("Server refused " + what + ": " + reply.text(), reply.code >= 500 && reply.code < 600, reply.code);
        }

    }// namespace

    SmtpSecurity SmtpSecurityFromString(const std::string_view value) {
        const auto name = lower(value);
        if (name == "none") return SmtpSecurity::NONE;
        if (name == "opportunistic") return SmtpSecurity::OPPORTUNISTIC;
        if (name == "starttls") return SmtpSecurity::STARTTLS;
        if (name == "tls" || name == "ssl") return SmtpSecurity::TLS;
        throw std::invalid_argument("Unknown SMTP security '" + std::string(value) + "', expected none, opportunistic, starttls or tls");
    }

    bool IsValidEmailAddress(const std::string_view address) {
        if (address.size() < 3 || address.size() > 254) return false;
        const auto at = address.rfind('@');
        if (at == std::string_view::npos || at == 0 || at > 64) return false;

        const auto local = address.substr(0, at);
        if (local.front() == '.' || local.back() == '.' || local.find("..") != std::string_view::npos) return false;
        for (const char ch: local) {
            if (const auto c = static_cast<unsigned char>(ch); c != '.' && !isAtext(c)) return false;
        }
        return isValidDomain(address.substr(at + 1));
    }

    std::string EmailDomain(const std::string_view address) {
        const auto at = address.rfind('@');
        return at == std::string_view::npos ? std::string() : lower(address.substr(at + 1));
    }

    std::string EncodeHeaderValue(const std::string_view value) {
        std::string clean(value);
        std::ranges::replace_if(clean, [](const char c) { return c == '\r' || c == '\n'; }, ' ');

        const bool plain = std::ranges::all_of(clean, [](const unsigned char c) { return c >= 0x20 && c <= 0x7e; });
        if (plain && clean.size() <= kMaxPlainHeaderBytes) return clean;

        std::string encoded;
        std::size_t start = 0;
        while (start < clean.size()) {
            auto end = std::min(start + kEncodedWordBytes, clean.size());
            // Never in the middle of a UTF-8 sequence: each encoded word has to decode on its own.
            while (end < clean.size() && end > start + 1 && (static_cast<unsigned char>(clean[end]) & 0xC0) == 0x80) --end;
            if (!encoded.empty()) encoded += "\r\n ";
            encoded += "=?UTF-8?B?" + base64(clean.substr(start, end - start)) + "?=";
            start = end;
        }
        return encoded;
    }

    std::string BuildEmailMessage(const EmailMessage &message, const std::chrono::system_clock::time_point now) {
        std::string to;
        for (const auto &recipient: message.to) {
            if (!to.empty()) to += ", ";
            to += recipient;
        }
        const auto messageId = message.messageId.empty() ? UuidUtils::CreateRandomUuid() + "@" + EmailDomain(message.from) : message.messageId;

        std::string data;
        data += "Date: " + rfc5322Date(now) + "\r\n";
        data += "From: " + message.from + "\r\n";
        data += "To: " + to + "\r\n";
        data += "Subject: " + EncodeHeaderValue(message.subject) + "\r\n";
        data += "Message-ID: <" + EncodeHeaderValue(messageId) + ">\r\n";
        // RFC 3834: an out-of-office reply to a notification is noise at best and a mail loop at worst.
        data += "Auto-Submitted: auto-generated\r\n";
        data += "MIME-Version: 1.0\r\n";
        data += "Content-Type: text/plain; charset=utf-8\r\n";
        data += "Content-Transfer-Encoding: base64\r\n";
        data += "\r\n";

        const auto body = base64(canonicalLineEnds(message.body));
        for (std::size_t i = 0; i < body.size(); i += 76) {
            data += body.substr(i, 76);
            data += "\r\n";
        }
        return data;
    }

    std::string DotStuff(const std::string_view data) {
        std::string out;
        out.reserve(data.size() + 16);
        bool lineStart = true;
        for (const char c: data) {
            if (lineStart && c == '.') out += '.';
            out += c;
            lineStart = c == '\n';
        }
        return out;
    }

    void SendEmail(const SmtpOptions &options, const EmailMessage &message) {

        if (!IsValidEmailAddress(message.from)) throw SmtpError("Invalid sender address: " + message.from, true);
        if (message.to.empty()) throw SmtpError("Message has no recipient", true);
        for (const auto &recipient: message.to) {
            if (!IsValidEmailAddress(recipient)) throw SmtpError("Invalid recipient address: " + recipient, true);
        }

        auto data = DotStuff(BuildEmailMessage(message, std::chrono::system_clock::now()));
        if (!data.ends_with("\r\n")) data += "\r\n";
        data += ".\r\n";

        Session session(options);
        session.connect();

        if (const auto greeting = session.read(); greeting.code != 220) {
            throw SmtpError("Server did not greet: " + greeting.text(), false, greeting.code);
        }
        auto capabilities = session.hello();

        if (!session.encrypted() && options.security != SmtpSecurity::NONE) {
            if (capabilities.startTls) {
                if (const auto reply = session.command("STARTTLS"); reply.code != 220) {
                    throw SmtpError("Server refused STARTTLS: " + reply.text(), false, reply.code);
                }
                session.startTls();
                // RFC 3207 4.2: whatever was learnt before the handshake is forgotten.
                capabilities = session.hello();
            } else if (options.security == SmtpSecurity::STARTTLS) {
                throw SmtpError("Server does not offer STARTTLS, server: " + options.host, false);
            }
        }

        if (!options.username.empty()) session.authenticate(capabilities);

        expectEnvelope(session.command("MAIL FROM:<" + message.from + ">"), {250}, "sender " + message.from);
        for (const auto &recipient: message.to) {
            expectEnvelope(session.command("RCPT TO:<" + recipient + ">"), {250, 251}, "recipient " + recipient);
        }
        expectEnvelope(session.command("DATA"), {354}, "DATA");
        session.write(data);
        expectEnvelope(session.read(), {250}, "message");

        session.quit();
    }

    SmtpOptions LoadSmtpOptions() {
        const auto &cfg = Configuration::instance();
        const auto key = [](const char *name) { return std::string("euclid.modules.ens.smtp.") + name; };

        SmtpOptions options;
        options.host = cfg.getOr<std::string>(key("host"), "localhost");
        options.port = std::to_string(cfg.getOr<long>(key("port"), 25));
        try {
            options.security = SmtpSecurityFromString(cfg.getOr<std::string>(key("security"), "opportunistic"));
        } catch (const std::invalid_argument &e) {
            // Sent as plain text would be the wrong way to fail: the setting asked for something.
            log_error << "SMTP " << e.what() << ", using starttls";
            options.security = SmtpSecurity::STARTTLS;
        }
        options.verifyCertificate = cfg.getOr<bool>(key("verify-certificate"), true);
        options.caCertFile = cfg.getOr<std::string>(key("ca-file"), "");
        options.username = cfg.getOr<std::string>(key("username"), "");
        options.password = cfg.getOr<std::string>(key("password"), "");
        options.heloName = cfg.getOr<std::string>(key("helo-name"), "");
        options.timeout = std::chrono::seconds(std::clamp(cfg.getOr<long>(key("timeout"), 30), 1L, 600L));
        return options;
    }

    std::string LoadEmailSender() {
        if (const auto from = Configuration::instance().getOr<std::string>("euclid.modules.ens.smtp.from", ""); !from.empty()) return from;

        boost::system::error_code ec;
        const auto host = boost::asio::ip::host_name(ec);
        const auto address = "euclid@" + (ec ? std::string("localhost") : host);
        return IsValidEmailAddress(address) ? address : "euclid@localhost";
    }

}// namespace Euclid::Core
