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
     * @brief Makes a new user group that is everything an existing one is - see eam copy-user-group.
     */
    struct CopyUserGroupRequest {

        /**
         * @brief The group to copy, by name or ERN.
         */
        std::string name;

        /**
         * @brief The new group's name.
         */
        std::string newName;

        [[nodiscard]] std::string toJson() const {
            return boost::json::serialize(boost::json::value_from(*this));
        }
    };

    BOOST_DESCRIBE_STRUCT(CopyUserGroupRequest, (), (name, newName))

}// namespace Euclid::Dto::EAM
