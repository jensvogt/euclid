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
#include <euclid/dto/eam/model/User.h>
#include <euclid/dto/DescribedJson.h>

namespace Euclid::Dto::EAM {

    using Json::tag_invoke;

    /**
     * @brief The user eam copy-user made, and how much of the original's standing came with them.
     */
    struct CopyUserResponse : BaseDto {

        /**
         * @brief The new user, as get-user would report them.
         */
        User user;

        /**
         * @brief The user they were copied from.
         */
        std::string copiedFrom;

        /**
         * @brief Grants copied to the new user.
         */
        long grants{0};

        /**
         * @brief User groups the new user was added to.
         */
        long groups{0};

        static constexpr std::array<std::string_view, 4> kJsonRequired{"user", "copiedFrom", "grants", "groups"};

        [[nodiscard]] std::string toJson() const {
            return boost::json::serialize(boost::json::value_from(*this));
        }
    };

    BOOST_DESCRIBE_STRUCT(CopyUserResponse, (BaseDto), (user, copiedFrom, grants, groups))

}// namespace Euclid::Dto::EAM
