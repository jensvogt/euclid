// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

// C++ includes
#include <array>
#include <string>
#include <string_view>

// Euclid includes
#include <euclid/dto/BaseDto.h>
#include <euclid/dto/DescribedJson.h>

namespace Euclid::Dto::EAM {

    using Json::tag_invoke;

    /**
     * @brief That a code was sent, and how long it is good for. Never the code: having received
     * the email is what it proves.
     */
    struct SendRegistrationCodeResponse : BaseDto {

        std::string userId;

        std::string email;

        /**
         * @brief Seconds until the code expires.
         */
        long expiresIn{0};

        static constexpr std::array<std::string_view, 3> kJsonRequired{"userId", "email", "expiresIn"};

        [[nodiscard]] std::string toJson() const {
            return boost::json::serialize(boost::json::value_from(*this));
        }
    };

    BOOST_DESCRIBE_STRUCT(SendRegistrationCodeResponse, (BaseDto), (userId, email, expiresIn))

}// namespace Euclid::Dto::EAM
