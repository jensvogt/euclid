// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//
// Created by vogje01 on 12/27/26.
//

#pragma once

// C++ includes
#include <map>
#include <string>

// Euclid includes
#include <euclid/core/JsonUtils.h>
#include <euclid/dto/DescribedJson.h>

namespace Euclid::Dto::ENS {

    using Json::tag_invoke;

    struct SetSubscriptionFilterRequest {

        /**
         * @brief ERN of the subscription whose filter is replaced.
         */
        std::string ern;

        /**
         * @brief Message attribute name to the regular expression its whole value has to match. Empty
         * removes the filter.
         */
        std::map<std::string, std::string> filter;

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
        static SetSubscriptionFilterRequest fromJson(const std::string &json) {
            return boost::json::value_to<SetSubscriptionFilterRequest>(Core::ParseJsonString(json));
        }
    };

    BOOST_DESCRIBE_STRUCT(SetSubscriptionFilterRequest, (), (ern, filter))
}
