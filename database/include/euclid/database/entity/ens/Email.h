// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

// C++ includes
#include <chrono>
#include <optional>
#include <string>

// MongoDB includes
#include <bsoncxx/builder/basic/document.hpp>
#include <bsoncxx/document/value-fwd.hpp>

namespace Euclid::Database::Entity::ENS {

    using std::chrono::system_clock;

    /**
     * @brief Waiting to be sent, or being sent by the instance that claimed it.
     */
    constexpr auto kEmailPending = "PENDING";

    /**
     * @brief Claimed by an ENS instance. Its nextAttemptAt is the end of that claim: an instance
     * that dies while sending leaves it to be claimed again once that passes.
     */
    constexpr auto kEmailSending = "SENDING";

    /**
     * @brief Given up on - refused for good by the server, or out of attempts. Kept, until
     * expireAt, so that somebody can see what did not go out and why.
     */
    constexpr auto kEmailFailed = "FAILED";

    /**
     * @brief One topic message on its way to one EMAIL subscription.
     *
     * @par
     * The outbox an EMAIL subscription delivers into, rather than the EventBus an SQS one does.
     * The bus retries a failed delivery straight away and gives up after five tries, which suits
     * a handler that fails because of a bug and not a mail server that is down for ten minutes;
     * and it runs a batch of two hundred handlers in a row under one thirty-second claim, which an
     * SMTP conversation per handler would overrun - and every overrun would be the batch sent
     * again. Here each email is claimed on its own and retried on a backoff.
     *
     * @par
     * Sent emails are deleted. Nothing in an email is not also in the topic message it was made
     * from, which the topic keeps for its retention period.
     *
     * @author jensvogt47\@gmail.com
     */
    struct Email {

        std::string oid;

        /// Identifies the email; also its Message-ID.
        std::string emailId;

        std::string region;

        std::string accountId;

        std::string nameSpace;

        std::string topicErn;

        /// The topic message this email carries.
        std::string messageId;

        std::string subscriptionErn;

        std::string recipient;

        std::string subject;

        std::string body;

        /// kEmailPending, kEmailSending or kEmailFailed.
        std::string status = kEmailPending;

        /// Attempts started so far, the one in progress included.
        long attempts = 0;

        /// When a pending email may be sent, or when a sending one's claim runs out.
        system_clock::time_point nextAttemptAt;

        /// Why the last attempt did not go through.
        std::string lastError;

        /// When a failed email is removed; unset otherwise.
        std::optional<system_clock::time_point> expireAt;

        system_clock::time_point created;

        [[nodiscard]] bsoncxx::document::value toDocument() const;

        static Email fromDocument(const std::optional<bsoncxx::document::view> &document);
    };

}// namespace Euclid::Database::Entity::ENS
