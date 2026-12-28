// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// C++ includes
#include <algorithm>
#include <cctype>
#include <chrono>
#include <optional>
#include <string>
#include <vector>

// Boost includes
#include <boost/asio/ip/host_name.hpp>

// Euclid includes
#include <EnsEmail.h>
#include <SubscriptionFilter.h>

#include <euclid/core/Configuration.h>
#include <euclid/core/LogStream.h>
#include <euclid/core/UuidUtils.h>
#include <euclid/core/monitoring/MonitoringTimer.h>
#include <euclid/database/RepositoryFactory.h>
#include <euclid/database/entity/ens/Email.h>

namespace Euclid::ENS {

    namespace {

        constexpr auto kPrefix = "euclid.modules.ens.smtp.";

        // Emails per topic: what went out, and what was given up on.
        constexpr auto kTopicLabel = "topic";
        constexpr auto kEmailsSent = "ens-emails-sent";
        constexpr auto kEmailsFailed = "ens-emails-failed";

        // Longest a subject is let be, before the prefix. A subject attribute is the publisher's
        // and could be the size of the message.
        constexpr std::size_t kMaxSubjectBytes = 200;

        std::string key(const char *name) { return std::string(kPrefix) + name; }

        std::string lower(std::string value) {
            std::ranges::transform(value, value.begin(), [](const unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return value;
        }

        // Cut at a byte limit without leaving half a UTF-8 sequence at the end.
        std::string truncateUtf8(const std::string &value, const std::size_t limit) {
            if (value.size() <= limit) return value;
            auto end = limit;
            while (end > 0 && (static_cast<unsigned char>(value[end]) & 0xC0) == 0x80) --end;
            return value.substr(0, end) + "...";
        }

        std::string defaultFrom() {
            boost::system::error_code ec;
            const auto host = boost::asio::ip::host_name(ec);
            const auto address = "euclid@" + (ec ? std::string("localhost") : host);
            return Core::IsValidEmailAddress(address) ? address : "euclid@localhost";
        }

        // A claim has to outlast the slowest send the timeout allows - each step of the
        // conversation may take that long - or a second instance claims the email while the
        // first is still sending it.
        std::chrono::seconds leaseFor(const EmailSettings &settings) {
            return std::max<std::chrono::seconds>(std::chrono::minutes(5), settings.smtp.timeout * 20);
        }

        void count(const char *metric, const std::string &topicErn) {
            Core::Monitoring::MetricEventBus::instance().sigMetricCounter(metric, kTopicLabel, topicErn, 1.0);
        }

    }// namespace

    EmailSettings LoadEmailSettings() {
        const auto &cfg = Core::Configuration::instance();

        EmailSettings settings;
        settings.enabled = cfg.getOr<bool>(key("enabled"), false);
        settings.smtp.host = cfg.getOr<std::string>(key("host"), "localhost");
        settings.smtp.port = std::to_string(cfg.getOr<long>(key("port"), 25));
        try {
            settings.smtp.security = Core::SmtpSecurityFromString(cfg.getOr<std::string>(key("security"), "opportunistic"));
        } catch (const std::invalid_argument &e) {
            // Sent as plain text would be the wrong way to fail: the setting asked for something.
            log_error << "ENS " << e.what() << ", using starttls";
            settings.smtp.security = Core::SmtpSecurity::STARTTLS;
        }
        settings.smtp.verifyCertificate = cfg.getOr<bool>(key("verify-certificate"), true);
        settings.smtp.caCertFile = cfg.getOr<std::string>(key("ca-file"), "");
        settings.smtp.username = cfg.getOr<std::string>(key("username"), "");
        settings.smtp.password = cfg.getOr<std::string>(key("password"), "");
        settings.smtp.heloName = cfg.getOr<std::string>(key("helo-name"), "");
        settings.smtp.timeout = std::chrono::seconds(std::clamp(cfg.getOr<long>(key("timeout"), 30), 1L, 600L));

        settings.from = cfg.getOr<std::string>(key("from"), "");
        if (settings.from.empty()) settings.from = defaultFrom();

        // has() first: getArray() throws on a missing key.
        if (cfg.has(key("allowed-domains"))) {
            try {
                for (const auto &domain: cfg.getArray<std::string>(key("allowed-domains"))) {
                    if (!domain.empty()) settings.allowedDomains.push_back(lower(domain));
                }
            } catch (const std::exception &e) {
                // Allowing everything because the list could not be read would be the opposite
                // of what writing a list meant, so nothing is allowed instead.
                log_error << "ENS could not read " << key("allowed-domains") << ", no recipient allowed: " << e.what();
                settings.allowedDomains = {"."};
            }
        }

        settings.subjectPrefix = cfg.getOr<std::string>(key("subject-prefix"), "[euclid]");
        settings.maxAttempts = std::max(1L, cfg.getOr<long>(key("max-attempts"), 10));
        settings.failedRetention = std::chrono::seconds(std::max(60L, cfg.getOr<long>(key("failed-retention"), 14L * 24 * 3600)));
        settings.pollInterval = std::chrono::seconds(std::clamp(cfg.getOr<long>(key("poll-interval"), 5), 1L, 3600L));
        settings.batchSize = std::clamp(cfg.getOr<long>(key("batch-size"), 50), 1L, 10000L);
        return settings;
    }

    std::optional<std::string> CheckEmailRecipient(const EmailSettings &settings, const std::string &address) {
        if (!settings.enabled) {
            return "Email delivery is not enabled on this installation - see euclid.modules.ens.smtp.enabled";
        }
        if (!Core::IsValidEmailAddress(address)) {
            return "targetErn is not an email address: " + address;
        }
        if (!settings.allowedDomains.empty()) {
            const auto domain = Core::EmailDomain(address);
            if (std::ranges::find(settings.allowedDomains, domain) == settings.allowedDomains.end()) {
                return "Email to domain " + domain + " is not allowed on this installation - see euclid.modules.ens.smtp.allowed-domains";
            }
        }
        return std::nullopt;
    }

    std::string EmailSubject(const EmailSettings &settings, const std::string &topicErn, const boost::json::object &attributes) {
        std::string subject;
        if (const auto *attribute = attributes.if_contains("subject"); attribute != nullptr && attribute->is_object()) {
            if (const auto *value = attribute->as_object().if_contains("value"); value != nullptr && value->is_string()) {
                subject = std::string(value->as_string());
            }
        }
        if (subject.empty()) {
            const auto marker = topicErn.rfind(":topic:");
            subject = marker == std::string::npos ? topicErn : topicErn.substr(marker + 7);
        }
        subject = truncateUtf8(subject, kMaxSubjectBytes);
        return settings.subjectPrefix.empty() ? subject : settings.subjectPrefix + " " + subject;
    }

    std::chrono::seconds EmailBackoff(const long attempts) {
        constexpr auto kFirst = std::chrono::seconds(30);
        constexpr auto kMost = std::chrono::seconds(3600);
        auto wait = kFirst;
        for (long i = 1; i < attempts && wait < kMost; ++i) wait *= 4;
        return std::min(wait, kMost);
    }

    long QueueEmails(const std::vector<Database::Entity::ENS::Subscription> &subscriptions, const std::string &topicErn,
                     const std::string &messageId, const std::string &body, const boost::json::object &attributes) {

        std::vector<Database::Entity::ENS::Email> emails;
        std::optional<EmailSettings> settings;
        const auto now = std::chrono::system_clock::now();

        for (const auto &subscription: subscriptions) {
            if (subscription.type != kEmailSubscriptionType || !WantsMessage(subscription, attributes)) continue;
            if (!settings.has_value()) settings = LoadEmailSettings();

            Database::Entity::ENS::Email email;
            email.emailId = Core::UuidUtils::CreateRandomUuid();
            email.region = subscription.region;
            email.accountId = subscription.accountId;
            email.nameSpace = subscription.nameSpace;
            email.topicErn = topicErn;
            email.messageId = messageId;
            email.subscriptionErn = subscription.ern;
            email.recipient = subscription.targetErn;
            email.subject = EmailSubject(*settings, topicErn, attributes);
            email.body = body;
            email.status = Database::Entity::ENS::kEmailPending;
            email.nextAttemptAt = now;
            email.created = now;
            emails.push_back(std::move(email));
        }
        if (emails.empty()) return 0;

        Database::RepositoryFactory::instance().ensRepository()->insertEmails(emails);
        log_debug << "ENS emails queued, topicErn: " << topicErn << ", messageId: " << messageId << ", count: " << emails.size();
        return static_cast<long>(emails.size());
    }

    long SendDueEmails(const EmailSettings &settings, const EmailSender &send) {

        // Disabled after emails were queued: they wait, rather than being failed for a setting
        // somebody may only have switched off for a moment.
        if (!settings.enabled) return 0;

        const auto repo = Database::RepositoryFactory::instance().ensRepository();
        const auto lease = leaseFor(settings);

        long sent = 0;
        for (long i = 0; i < settings.batchSize; ++i) {

            const auto email = repo->claimNextEmail(lease);
            if (!email.has_value()) break;

            Core::EmailMessage message;
            message.from = settings.from;
            message.to = {email->recipient};
            message.subject = email->subject;
            message.body = email->body;
            message.messageId = email->emailId + "@" + Core::EmailDomain(settings.from);

            bool permanent = false;
            bool unreachable = false;
            std::string error;
            try {
                send(settings.smtp, message);
            } catch (const Core::SmtpError &e) {
                permanent = e.permanent();
                // No reply at all: the server could not be reached, or stopped answering.
                unreachable = !permanent && e.code() == 0;
                error = e.what();
            } catch (const std::exception &e) {
                error = e.what();
            }

            if (error.empty()) {
                repo->deleteEmail(email->emailId);
                count(kEmailsSent, email->topicErn);
                log_info << "ENS email sent, topicErn: " << email->topicErn << ", messageId: " << email->messageId
                         << ", recipient: " << email->recipient << ", attempt: " << email->attempts;
                ++sent;
            } else if (permanent || email->attempts >= settings.maxAttempts) {
                repo->failEmail(email->emailId, error, std::chrono::system_clock::now() + settings.failedRetention);
                count(kEmailsFailed, email->topicErn);
                log_error << "ENS email failed, topicErn: " << email->topicErn << ", messageId: " << email->messageId
                          << ", recipient: " << email->recipient << ", attempts: " << email->attempts << ", error: " << error;
            } else {
                const auto wait = EmailBackoff(email->attempts);
                repo->rescheduleEmail(email->emailId, std::chrono::system_clock::now() + wait, error);
                log_warning << "ENS email deferred, topicErn: " << email->topicErn << ", messageId: " << email->messageId
                            << ", recipient: " << email->recipient << ", attempt: " << email->attempts << ", retry in: " << wait.count()
                            << " s, error: " << error;
                // The next email would go to the same server and wait out the same timeout, once
                // per email in the batch. The next look tries again.
                if (unreachable) break;
            }
        }
        return sent;
    }

}// namespace Euclid::ENS
