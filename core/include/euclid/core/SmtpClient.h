// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

// C++ includes
#include <chrono>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace Euclid::Core {

    /**
     * @brief How a connection to the mail server is protected.
     */
    enum class SmtpSecurity {

        /// Plain text throughout, even when the server offers STARTTLS.
        NONE,

        /**
         * Upgrade with STARTTLS when the server offers it, without verifying its certificate,
         * and carry on in plain text when it does not. What a local Postfix on port 25 wants: it
         * offers STARTTLS with a self-signed certificate, and a verified upgrade would fail on
         * nothing but that.
         */
        OPPORTUNISTIC,

        /// STARTTLS is required and the certificate verified - the submission port, 587.
        STARTTLS,

        /// TLS from the first byte and the certificate verified - port 465.
        TLS
    };

    /**
     * @brief Parses "none", "opportunistic", "starttls" or "tls", any case.
     *
     * @throws std::invalid_argument for anything else.
     */
    SmtpSecurity SmtpSecurityFromString(std::string_view value);

    /**
     * @brief Where and how to send.
     */
    struct SmtpOptions {

        std::string host = "localhost";

        std::string port = "25";

        SmtpSecurity security = SmtpSecurity::OPPORTUNISTIC;

        /// Verify the server's certificate and name. Ignored by OPPORTUNISTIC, which never does.
        bool verifyCertificate = true;

        /// Extra CA bundle to trust besides the system's, or empty.
        std::string caCertFile;

        /// AUTH user, or empty to send without authenticating.
        std::string username;

        std::string password;

        /// Name given in EHLO; empty uses this machine's host name.
        std::string heloName;

        /// Limit on each single step - connect, handshake, one command and its reply.
        std::chrono::seconds timeout{30};
    };

    /**
     * @brief The installation's mail server, from euclid.modules.ens.smtp.
     *
     * @par
     * Configured under ENS because that is what sent email first; every module that sends any
     * uses the same server.
     */
    SmtpOptions LoadSmtpOptions();

    /**
     * @brief The installation's sender address: euclid.modules.ens.smtp.from, or euclid@<host>.
     */
    std::string LoadEmailSender();

    /**
     * @brief One plain-text email.
     */
    struct EmailMessage {

        /// Envelope and header sender, a bare address.
        std::string from;

        /// Envelope and header recipients, bare addresses.
        std::vector<std::string> to;

        /// Any UTF-8; encoded as RFC 2047 when it is not plain ASCII.
        std::string subject;

        /// Any UTF-8; sent base64-encoded, so neither long lines nor a lone "." can break it.
        std::string body;

        /// The Message-ID header without angle brackets, or empty to make one up.
        std::string messageId;
    };

    /**
     * @brief A message the server did not take.
     *
     * @par
     * permanent() tells the two cases a sender must treat differently apart. A 5xx reply to the
     * envelope or the data - no such mailbox, message refused - will be answered the same way
     * every time, so trying again only repeats it. Everything else - a 4xx, a connection that
     * failed or timed out, a server that would not authenticate - may well go through later.
     */
    class SmtpError final : public std::runtime_error {

    public:

        SmtpError(const std::string &message, const bool permanent, const int code = 0) : std::runtime_error(message), _permanent(permanent), _code(code) {}

        [[nodiscard]] bool permanent() const { return _permanent; }

        /// The server's reply code, or 0 when there was no reply.
        [[nodiscard]] int code() const { return _code; }

    private:

        bool _permanent;
        int _code;
    };

    /**
     * @brief An address a message can be sent to and from: local@domain, nothing around it.
     *
     * @par
     * Deliberately narrower than RFC 5321. No display name, no quoted local part, no comments,
     * and above all no CR, LF or angle bracket - the address goes into an SMTP command and a
     * header, and anything that can end either would let a subscriber write their own.
     */
    bool IsValidEmailAddress(std::string_view address);

    /**
     * @brief The domain of a valid address, lower-cased.
     */
    std::string EmailDomain(std::string_view address);

    /**
     * @brief A header value as it may be sent: unchanged when it is printable ASCII, otherwise
     * RFC 2047 encoded words. CR and LF are dropped either way.
     */
    std::string EncodeHeaderValue(std::string_view value);

    /**
     * @brief The message as the DATA command carries it: headers, a blank line, the body, all
     * with CRLF line ends - but neither dot-stuffed nor terminated.
     *
     * @param message what to send; from and every recipient must be valid addresses.
     * @param now the Date header's time.
     */
    std::string BuildEmailMessage(const EmailMessage &message, std::chrono::system_clock::time_point now);

    /**
     * @brief Doubles a "." at the start of every line, as DATA requires (RFC 5321 4.5.2).
     */
    std::string DotStuff(std::string_view data);

    /**
     * @brief Sends one message.
     *
     * @par
     * Blocking: it returns once the server has accepted the message, which is when it is the
     * server's to deliver. Each step - resolve, connect, TLS handshake, each command - is bounded
     * by options.timeout, so a server that stops answering costs at most that and never hangs
     * the caller.
     *
     * @throws SmtpError when the message was not accepted.
     */
    void SendEmail(const SmtpOptions &options, const EmailMessage &message);

}// namespace Euclid::Core
