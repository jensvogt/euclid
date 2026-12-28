// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

// C++ includes
#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <vector>

// Boost includes
#include <boost/json.hpp>

// Euclid includes
#include <euclid/core/SmtpClient.h>
#include <euclid/database/entity/ens/Subscription.h>

namespace Euclid::ENS {

    /**
     * @brief The subscription type that delivers a topic's messages as email.
     */
    constexpr auto kEmailSubscriptionType = "EMAIL";

    /**
     * @brief How EMAIL subscriptions send, from euclid.modules.ens.smtp.
     *
     * @par
     * Read when it is needed rather than once at start-up, as the rest of ENS's settings are, so
     * that an operator who corrects the mail server does not have to restart the module for the
     * emails already waiting to go out.
     */
    struct EmailSettings {

        /// Off unless configured: an installation that never meant to send email must not start to.
        bool enabled = false;

        Core::SmtpOptions smtp;

        /// Envelope and header sender.
        std::string from;

        /// Recipient domains a subscription may name, lower case; empty allows any.
        std::vector<std::string> allowedDomains;

        /// Prefixed to every subject.
        std::string subjectPrefix = "[euclid]";

        /// Attempts before an email that keeps failing for a reason that may pass is given up on.
        long maxAttempts = 10;

        /// How long a failed email is kept to be looked at.
        std::chrono::seconds failedRetention{std::chrono::hours(24 * 14)};

        /// How often each instance looks for emails to send.
        std::chrono::seconds pollInterval{5};

        /// Emails one look sends at most, so that a backlog does not keep one thread busy forever.
        long batchSize = 50;
    };

    /**
     * @brief The settings as configured now.
     */
    EmailSettings LoadEmailSettings();

    /**
     * @brief Why an address cannot be subscribed, or nothing when it can.
     */
    std::optional<std::string> CheckEmailRecipient(const EmailSettings &settings, const std::string &address);

    /**
     * @brief The subject an email about a topic message gets: the message's "subject" attribute
     * when it has a string one, the topic's name otherwise, with the configured prefix.
     *
     * @param topicErn the topic the message was published to.
     * @param attributes the message's attributes, as Dto::COM::Variant writes them to JSON.
     */
    std::string EmailSubject(const EmailSettings &settings, const std::string &topicErn, const boost::json::object &attributes);

    /**
     * @brief How long to wait before attempt number attempts + 1: thirty seconds, growing fourfold
     * up to an hour.
     *
     * @param attempts the attempts made so far, at least one.
     */
    std::chrono::seconds EmailBackoff(long attempts);

    /**
     * @brief Queues one email per EMAIL subscription in the list that wants the message - see
     * WantsMessage(); subscriptions of other types are not looked at.
     *
     * @return how many were queued.
     */
    long QueueEmails(const std::vector<Database::Entity::ENS::Subscription> &subscriptions, const std::string &topicErn,
                     const std::string &messageId, const std::string &body, const boost::json::object &attributes);

    /**
     * @brief What sends one email; Core::SendEmail outside a test.
     */
    using EmailSender = std::function<void(const Core::SmtpOptions &, const Core::EmailMessage &)>;

    /**
     * @brief Sends what is due, up to settings.batchSize emails, and says how many went out.
     *
     * @par
     * Each email is claimed before it is sent, so any number of ENS instances can run this at
     * once. One the server accepted is deleted; one it refused for good, or that ran out of
     * attempts, is marked failed; any other is tried again after EmailBackoff().
     */
    long SendDueEmails(const EmailSettings &settings, const EmailSender &send = Core::SendEmail);

}// namespace Euclid::ENS
