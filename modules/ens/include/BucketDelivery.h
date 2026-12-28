// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

// C++ includes
#include <optional>
#include <string>

// Boost includes
#include <boost/json.hpp>

// Euclid includes
#include <euclid/database/entity/ens/Message.h>

namespace Euclid::ENS {

    /// The type of a subscription that stores messages as objects in an ESM bucket.
    constexpr auto kBucketSubscriptionType = "ESM";

    /// System attribute naming the topics a message has come through, separated by commas.
    constexpr auto kTopicsAttribute = "euclid.topics";

    /**
     * @brief The key a message is stored under: <topic>/<yyyy>/<mm>/<dd>/<messageId>.<extension>,
     * by the UTC date it was published.
     *
     * @par
     * Made from nothing but the message, so delivering it again names the same object.
     */
    std::string BucketObjectKey(const std::string &topicErn, const Database::Entity::ENS::Message &message);

    /**
     * @brief The system attributes to store with an object, or nothing when the message must not be
     * stored because it has been through this topic before.
     *
     * @par
     * A bucket can announce its objects to a topic, and that topic can store its messages in the
     * bucket - directly, or by way of other topics and buckets. Every stored message would then
     * announce another one, forever. System attributes travel with an object into the notification
     * about it, so each topic adds itself to them here, and stops at finding itself.
     */
    std::optional<boost::json::object> StampTopic(const std::string &topicErn, const boost::json::object &systemAttributes);

}// namespace Euclid::ENS
