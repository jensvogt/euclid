// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//
// Created by vogje01 on 8/27/26.
//

#pragma once

// C++ includes
#include <chrono>
#include <map>
#include <optional>
#include <string>

// MongoDB includes
#include <bsoncxx/array/value.hpp>
#include <bsoncxx/builder/basic/document.hpp>
#include <bsoncxx/document/value-fwd.hpp>

// Euclid includes
#include <euclid/database/entity/BaseEntity.h>

namespace Euclid::Database::Entity::ENS {

    using std::chrono::system_clock;

    /// Messages published to the topic are delivered to the target.
    constexpr auto kSubscriptionActive = "ACTIVE";

    /// Nothing is delivered. What is published meanwhile passes this subscription by; it is not held.
    constexpr auto kSubscriptionInactive = "INACTIVE";

    /**
     * @brief A subscription fans out messages published to an ENS topic (sourceErn) to a target
     * (targetErn) of the given protocol type: "SQS", with an EQS queue ERN as targetErn, "ESM",
     * with an ESM bucket ERN, or "EMAIL", with an email address - see ENS::QueueEmails and Entity::ENS::Email.
     *
     * @author jensvogt47\@gmail.com
     */
    struct Subscription final : BaseEntity {

        /**
         * @brief Owner
         */
        std::string owner;

        /**
         * @brief ID
         */
        std::string oid;

        /**
         * @brief Subscription ERN
         */
        std::string ern;

        /**
         * @brief ERN of the topic messages are published to.
         */
        std::string sourceErn;

        /**
         * @brief Delivery protocol: "SQS", "ESM" or "EMAIL".
         */
        std::string type;

        /**
         * @brief The delivery target. For type "SQS", an EQS queue ERN; for type "ESM", an ESM bucket ERN;
         * for type "EMAIL", an email address.
         */
        std::string targetErn;

        /**
         * @brief kSubscriptionActive or kSubscriptionInactive. A document written before this
         * existed has none, and is active.
         */
        std::string status = kSubscriptionActive;

        /**
         * @brief Message attribute name to the regular expression its value has to match for a
         * message to be delivered; all of them have to. Empty delivers everything.
         */
        std::map<std::string, std::string> filter;

        /**
         * @brief The filter as it is stored: an array of name and pattern, because an attribute name
         * may contain a dot or start with a dollar, which a MongoDB field name should not.
         */
        [[nodiscard]]
        bsoncxx::array::value filterToArray() const;

        /**
         * @brief Creation date
         */
        system_clock::time_point created = system_clock::now();

        /**
         * @brief Last modification date
         */
        system_clock::time_point modified = system_clock::now();

        /**
         * @brief Whether messages are delivered to the target.
         */
        [[nodiscard]]
        bool isActive() const { return status != kSubscriptionInactive; }

        /**
         * @brief Converts the entity to a MongoDB document
         *
         * @par
         * Without the status and the filter: this is what every subscribe writes, and applications
         * subscribe again on every start, which must not switch an inactive subscription back on or
         * drop its filter. Both are written once on creation, and by setSubscriptionStatus() and
         * setSubscriptionFilter() after that.
         *
         * @return entity as a MongoDB document.
         */
        [[nodiscard]]
        bsoncxx::document::value toDocument() const;

        /**
         * @brief Converts the MongoDB document to an entity
         *
         * @param document MongoDB document.
         */
        static Subscription fromDocument(const std::optional<bsoncxx::document::view> &document);
    };

}// namespace Euclid::Database::Entity::ENS
