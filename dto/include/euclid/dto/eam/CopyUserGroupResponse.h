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
#include <euclid/dto/eam/model/UserGroup.h>
#include <euclid/dto/DescribedJson.h>

namespace Euclid::Dto::EAM {

    using Json::tag_invoke;

    /**
     * @brief The group eam copy-user-group made, and how much of the original came with it.
     */
    struct CopyUserGroupResponse : BaseDto {

        /**
         * @brief The new group, as get-user-group would report it - members included.
         */
        UserGroup userGroup;

        /**
         * @brief The group it was copied from.
         */
        std::string copiedFrom;

        /**
         * @brief Members the new group has, the original's all.
         */
        long members{0};

        /**
         * @brief Grants copied to the new group.
         */
        long grants{0};

        static constexpr std::array<std::string_view, 4> kJsonRequired{"userGroup", "copiedFrom", "members", "grants"};

        [[nodiscard]] std::string toJson() const {
            return boost::json::serialize(boost::json::value_from(*this));
        }
    };

    BOOST_DESCRIBE_STRUCT(CopyUserGroupResponse, (BaseDto), (userGroup, copiedFrom, members, grants))

}// namespace Euclid::Dto::EAM
