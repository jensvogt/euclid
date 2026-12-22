// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

// C++ includes
#include <string>

// Euclid includes
#include <euclid/core/JsonUtils.h>
#include <euclid/dto/DescribedJson.h>

namespace Euclid::Dto::EAM {

    using Json::tag_invoke;

    /**
     * @brief Asks for one namespace, by account ID and name or by ERN.
     *
     * @par
     * A namespace's name is unique only within its account, so the name alone names nothing: it is
     * the pair, or the ERN that carries both.
     */
    struct GetNamespaceRequest {

        /**
         * @brief Account the namespace belongs to, or empty when it is named by ERN instead.
         */
        std::string accountId{};

        /**
         * @brief Namespace name, or empty when it is named by ERN instead.
         */
        std::string name{};

        /**
         * @brief Namespace ERN, used when no account ID and name are given.
         */
        std::string ern{};

        /**
         * @brief Serializes this request to a JSON string
         */
        [[nodiscard]] std::string toJson() const {
            return boost::json::serialize(boost::json::value_from(*this));
        }
    };

    BOOST_DESCRIBE_STRUCT(GetNamespaceRequest, (), (accountId, name, ern))

}// namespace Euclid::Dto::EAM
