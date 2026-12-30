// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

// C++ includes
#include <chrono>
#include <functional>
#include <string>

// Euclid includes
#include <euclid/core/SmtpClient.h>

namespace Euclid::EAM {

    /// Digits in a code.
    constexpr std::size_t kVerificationCodeDigits = 8;

    /**
     * @brief How a new user's email address is verified, from
     * euclid.modules.eam.email-verification. The mail server is the one ENS sends through.
     */
    struct EmailVerificationSettings {

        /// Off unless configured: without a mail server nobody could be registered.
        bool enabled = false;

        /// How long a code is accepted.
        std::chrono::seconds codeTtl{600};

        /// Codes that may be tried before a new one has to be sent.
        long maxAttempts = 5;

        /// How long after one code before another is sent to the same address.
        std::chrono::seconds resendInterval{60};
    };

    EmailVerificationSettings LoadEmailVerificationSettings();

    /**
     * @brief Whether registering this address takes a code.
     *
     * @par
     * Not one under ".invalid", which is reserved for addresses that do not exist (RFC 2606): it
     * is what a worker node's principal is registered with, and no code could reach it.
     */
    bool NeedsEmailVerification(const EmailVerificationSettings &settings, const std::string &email);

    /**
     * @brief What sends one email; Core::SendEmail outside a test.
     */
    using EmailSender = std::function<void(const Core::SmtpOptions &, const Core::EmailMessage &)>;

    enum class SendCodeResult {
        SENT,

        /// The last one went out less than resendInterval ago, and still stands.
        TOO_SOON
    };

    /**
     * @brief Emails a new code to an address, which replaces any sent there for this user before.
     *
     * @par
     * Sent while the caller waits rather than queued, so that whoever is registering learns at
     * once that the mail server would not take it.
     *
     * @throws std::exception when it could not be stored or sent; no code is left behind then, so
     * it can be tried again at once.
     */
    SendCodeResult SendVerificationCode(const EmailVerificationSettings &settings, const std::string &userId, const std::string &email,
                                        const EmailSender &send = Core::SendEmail);

    enum class CheckCodeResult {
        VERIFIED,

        /// Not the code that was sent. Another try is allowed.
        WRONG,

        /// Nothing to compare with: never sent, expired, used, or tried too often.
        NO_CODE
    };

    /**
     * @brief Checks a code and, when it is right, uses it up.
     */
    CheckCodeResult CheckVerificationCode(const EmailVerificationSettings &settings, const std::string &userId, const std::string &email,
                                          const std::string &code);

}// namespace Euclid::EAM
