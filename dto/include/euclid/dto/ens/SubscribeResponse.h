// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//
// Created by vogje01 on 8/27/26.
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

    struct SubscribeResponse {

        /**
         * @brief ERN of the newly created subscription.
         */
        std::string ern;

        /**
         * @brief ERN of the topic messages are published to.
         */
        std::string sourceErn;

        /**
         * @brief Delivery protocol.
         */
        std::string type;

        /**
         * @brief ERN of the delivery target.
         */
        std::string targetErn;

        /**
         * @brief "ACTIVE" for a new subscription. Subscribing again leaves the status as it was, so
         * "INACTIVE" says that nothing is delivered until it is activated.
         */
        std::string status;

        /**
         * @brief Message attribute name to the regular expression its whole value has to match. Empty delivers everything.
         */
        std::map<std::string, std::string> filter;

        /**
         * @brief Serializes this request to a JSON string
         */
        [[nodiscard]] std::string toJson() const {
            return boost::json::serialize(boost::json::value_from(*this));
        }
    };

    BOOST_DESCRIBE_STRUCT(SubscribeResponse, (), (ern, sourceErn, type, targetErn, status, filter))
}
