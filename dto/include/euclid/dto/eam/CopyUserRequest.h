// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

// C++ includes
#include <string>

// Boost includes
#include <boost/json/serialize.hpp>
#include <boost/json/value.hpp>

// Euclid includes
#include <euclid/core/JsonUtils.h>
#include <euclid/dto/DescribedJson.h>

namespace Euclid::Dto::EAM {

    using Json::tag_invoke;

    /**
     * @brief Makes a new user who stands where an existing one stands - see eam copy-user.
     */
    struct CopyUserRequest {

        /**
         * @brief The user to copy.
         */
        std::string userId;

        /**
         * @brief The new user's id.
         */
        std::string newUserId;

        /**
         * @brief The new user's password, in clear; hashed before it is stored.
         */
        std::string password;

        /**
         * @brief The new user's email. Required: an email is unique across users, so the original's
         * cannot be shared.
         */
        std::string email;

        [[nodiscard]] std::string toJson() const {
            return boost::json::serialize(boost::json::value_from(*this));
        }
    };

    BOOST_DESCRIBE_STRUCT(CopyUserRequest, (), (userId, newUserId, password, email))

}// namespace Euclid::Dto::EAM
