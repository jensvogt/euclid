// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

// C++ includes
#include <array>
#include <string>
#include <string_view>

// Euclid includes
#include <euclid/core/JsonUtils.h>
#include <euclid/dto/DescribedJson.h>

namespace Euclid::Dto::EAM {

    using Json::tag_invoke;

    /**
     * @brief Changes what a user group is described as - see eam update-user-group.
     */
    struct UpdateUserGroupRequest {

        /**
         * @brief The group, by name or by ERN. Neither can be changed: every grant to the group
         * refers to the ERN, which is built from the name.
         */
        std::string name;

        /**
         * @brief The new description. Empty clears it.
         */
        std::string description;

        /**
         * @brief The members that must be in the JSON: missing or null, reading throws. The
         * description is one, so that leaving it out is not taken for clearing it.
         */
        static constexpr std::array<std::string_view, 2> kJsonRequired{"name", "description"};

        /**
         * @brief Serializes this request to a JSON string
         */
        [[nodiscard]] std::string toJson() const {
            return boost::json::serialize(boost::json::value_from(*this));
        }
    };

    BOOST_DESCRIBE_STRUCT(UpdateUserGroupRequest, (), (name, description))

}// namespace Euclid::Dto::EAM
