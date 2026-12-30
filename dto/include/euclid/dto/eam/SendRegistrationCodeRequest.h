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
     * @brief Emails a verification code to a user about to be registered - see eam
     * send-registration-code.
     */
    struct SendRegistrationCodeRequest {

        /**
         * @brief The user ID that will be registered.
         */
        std::string userId;

        /**
         * @brief The address to verify, exactly as register will be given it.
         */
        std::string email;

        [[nodiscard]] std::string toJson() const {
            return boost::json::serialize(boost::json::value_from(*this));
        }
    };

    BOOST_DESCRIBE_STRUCT(SendRegistrationCodeRequest, (), (userId, email))

}// namespace Euclid::Dto::EAM
