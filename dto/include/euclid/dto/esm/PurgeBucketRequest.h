// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//
// Created by vogje01 on 8/24/26.
//

#pragma once

// Euclid includes
#include <euclid/core/JsonUtils.h>
#include <euclid/dto/DescribedJson.h>

namespace Euclid::Dto::ESM {

    using Json::tag_invoke;

    struct PurgeBucketRequest {

        /**
         * @brief ERN of the bucket
         */
        std::string ern;

        /**
         * @brief Object key prefix
         */
        std::string prefix;

        /**
         * @brief How prefix is matched: empty or "prefix" for a key prefix, "regex" for a regular
         * expression over the key - the same as list-objects.
         */
        std::string matchType;

        /**
         * @brief Serializes this request to a JSON string
         */
        [[nodiscard]]
        std::string toJson() const {
            return boost::json::serialize(boost::json::value_from(*this));
        }

        /**
         * @brief Deserializes this request from a JSON string
         */
        [[nodiscard]]
        static PurgeBucketRequest fromJson(const std::string &json) {
            return boost::json::value_to<PurgeBucketRequest>(Core::ParseJsonString(json));
        }
    };

    BOOST_DESCRIBE_STRUCT(PurgeBucketRequest, (), (ern, prefix, matchType))
}// namespace Euclid::Dto::ESM