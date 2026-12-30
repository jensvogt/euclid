// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//
// Created by vogje01 on 8/16/26.
//

#pragma once

// C++ includes
#include <array>
#include <string>
#include <string_view>
#include <vector>

// Euclid includes
#include <euclid/core/JsonUtils.h>
#include <euclid/dto/DescribedJson.h>

namespace Euclid::Dto {

    using Json::tag_invoke;

    struct User {
        /**
         * @brief User ID
         */
        std::string userId;

        /**
         * @brief Euclid resource name
         */
        std::string ern;

        /**
         * @brief User password
         */
        std::string password;

        /**
         * @brief User email
         */
        std::string email;

        /**
         * @brief Whether this user has shown that they can read the address above.
         *
         * @par
         * False only between registering on an installation that verifies addresses and the first
         * login, which takes the emailed code - so it is what says that a user cannot log in yet and
         * why. True for everybody else, and for a user stored before the field existed, which is how
         * switching verification on locks nobody out.
         *
         * @par
         * Reported so a client can show who is waiting on a code: until this was sent, a user
         * registered against an address that was mistyped looked exactly like one who simply had not
         * logged in yet, and nothing short of reading the collection told them apart.
         */
        bool emailVerified{true};

        /**
         * @brief Account the user belongs to
         */
        std::string accountId;

        /**
         * @brief Region the user was registered in
         */
        std::string region;


        /**
         * @brief Created timestamp
         */
        std::chrono::system_clock::time_point created;

        /**
         * @brief Created timestamp
         */
        std::chrono::system_clock::time_point modified;

        /**
         * @brief The member that keeps its initial value when the JSON leaves it out, rather than
         * becoming zero, as the other members do.
         *
         * @par
         * Which matters here more than anywhere: a user read from a server too old to send this field
         * would otherwise come back as unverified, and every user of such an installation would be
         * reported as waiting on a code that nothing is going to ask them for. True is what an absent
         * field means, exactly as it does on the entity.
         */
        static constexpr std::array<std::string_view, 1> kJsonDefaults{"emailVerified"};
    };

    BOOST_DESCRIBE_STRUCT(User, (), (userId, ern, password, email, emailVerified, accountId, region, created, modified))
}