// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// C++ includes
#include <chrono>
#include <format>
#include <string_view>

// Euclid includes
#include <BucketDelivery.h>

namespace Euclid::ENS {

    std::string BucketObjectKey(const std::string &topicErn, const Database::Entity::ENS::Message &message) {
        const auto marker = topicErn.rfind(":topic:");
        const auto topic = marker == std::string::npos ? topicErn : topicErn.substr(marker + 7);

        const auto *extension = message.contentType.find("json") != std::string::npos  ? "json"
                                : message.contentType.find("xml") != std::string::npos ? "xml"
                                                                                       : "txt";
        return std::format("{}/{:%Y/%m/%d}/{}.{}", topic, std::chrono::floor<std::chrono::days>(message.created), message.messageId, extension);
    }

    std::optional<boost::json::object> StampTopic(const std::string &topicErn, const boost::json::object &systemAttributes) {
        std::string topics;
        if (const auto *attribute = systemAttributes.if_contains(kTopicsAttribute); attribute != nullptr && attribute->is_object()) {
            if (const auto *value = attribute->as_object().if_contains("value"); value != nullptr && value->is_string()) {
                topics = std::string(value->as_string());
            }
        }

        // Whole names only: one topic's ERN can be the beginning of another's.
        if (("," + topics + ",").contains("," + topicErn + ",")) return std::nullopt;

        auto stamped = systemAttributes;
        stamped[kTopicsAttribute] = {{"type", "string"}, {"value", topics.empty() ? topicErn : topics + "," + topicErn}};
        return stamped;
    }

}// namespace Euclid::ENS
