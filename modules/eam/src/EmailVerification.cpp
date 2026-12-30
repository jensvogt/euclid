// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// C++ includes
#include <algorithm>
#include <chrono>
#include <string>

// Euclid includes
#include <EmailVerification.h>
#include <euclid/core/Configuration.h>
#include <euclid/core/CryptoUtils.h>
#include <euclid/core/LogStream.h>
#include <euclid/core/PasswordUtils.h>
#include <euclid/core/UuidUtils.h>
#include <euclid/database/RepositoryFactory.h>

namespace Euclid::EAM {

    namespace {

        // Somebody is waiting for the answer, and one of EAM's few threads is waiting with them -
        // so a mail server that does not answer is given up on sooner than ENS's outbox would.
        constexpr auto kLongestStep = std::chrono::seconds(10);

        std::string duration(const std::chrono::seconds ttl) {
            const auto count = ttl.count();
            if (count % 60 != 0) return std::to_string(count) + " seconds";
            return count == 60 ? "1 minute" : std::to_string(count / 60) + " minutes";
        }

    }// namespace

    EmailVerificationSettings LoadEmailVerificationSettings() {
        const auto &cfg = Core::Configuration::instance();
        const auto key = [](const char *name) { return std::string("euclid.modules.eam.email-verification.") + name; };

        EmailVerificationSettings settings;
        settings.enabled = cfg.getOr<bool>(key("enabled"), false);
        settings.codeTtl = std::chrono::seconds(std::clamp(cfg.getOr<long>(key("code-ttl"), 600), 60L, 86400L));
        settings.maxAttempts = std::clamp(cfg.getOr<long>(key("max-attempts"), 5), 1L, 20L);
        settings.resendInterval = std::chrono::seconds(std::clamp(cfg.getOr<long>(key("resend-interval"), 60), 0L, 3600L));
        return settings;
    }

    bool NeedsEmailVerification(const EmailVerificationSettings &settings, const std::string &email) {
        if (!settings.enabled) return false;
        if (!Core::IsValidEmailAddress(email)) return true;
        const auto domain = Core::EmailDomain(email);
        return domain != "invalid" && !domain.ends_with(".invalid");
    }

    SendCodeResult SendVerificationCode(const EmailVerificationSettings &settings, const std::string &userId, const std::string &email,
                                        const EmailSender &send) {

        const auto repo = Database::RepositoryFactory::instance().eamRepository();
        const auto now = std::chrono::system_clock::now();
        if (const auto last = repo->findEmailVerification(userId, email);
            last.has_value() && last->expiresAt > now && now - last->created < settings.resendInterval) {
            return SendCodeResult::TOO_SOON;
        }

        const auto code = Core::CryptoUtils::GenerateNumericCode(kVerificationCodeDigits);

        Database::Entity::EAM::EmailVerification verification;
        verification.userId = userId;
        verification.email = email;
        verification.codeHash = Core::PasswordUtils::Hash(code);
        verification.created = now;
        verification.expiresAt = now + settings.codeTtl;
        repo->saveEmailVerification(verification);

        Core::EmailMessage message;
        message.from = Core::LoadEmailSender();
        message.to = {email};
        message.subject = "[euclid] Your verification code";
        message.body = "The euclid user \"" + userId + "\" is registered with this email address.\n\n"
                       "Verification code: " + code + "\n\n"
                       "Enter it when you log in for the first time. It is valid for " + duration(settings.codeTtl) +
                       "; after that, logging in sends a new one.\n\n"
                       "If you were not expecting this, ignore this email: without the code nobody can log in as this user.\n";
        message.messageId = Core::UuidUtils::CreateRandomUuid() + "@" + Core::EmailDomain(message.from);

        auto smtp = Core::LoadSmtpOptions();
        smtp.timeout = std::min<std::chrono::seconds>(smtp.timeout, kLongestStep);
        try {
            send(smtp, message);
        } catch (const std::exception &) {
            repo->deleteEmailVerification(verification);
            throw;
        }
        return SendCodeResult::SENT;
    }

    CheckCodeResult CheckVerificationCode(const EmailVerificationSettings &settings, const std::string &userId, const std::string &email,
                                          const std::string &code) {

        const auto repo = Database::RepositoryFactory::instance().eamRepository();

        // Counted before it is compared, so that a guess costs an attempt whatever happens next.
        const auto verification = repo->attemptEmailVerification(userId, email, settings.maxAttempts);
        if (!verification.has_value()) return CheckCodeResult::NO_CODE;
        if (!Core::PasswordUtils::Verify(code, verification->codeHash)) {
            return verification->attempts >= settings.maxAttempts ? CheckCodeResult::NO_CODE : CheckCodeResult::WRONG;
        }
        return repo->deleteEmailVerification(*verification) ? CheckCodeResult::VERIFIED : CheckCodeResult::NO_CODE;
    }

}// namespace Euclid::EAM
