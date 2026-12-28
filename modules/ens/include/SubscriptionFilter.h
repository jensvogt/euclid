// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

// C++ includes
#include <map>
#include <optional>
#include <string>

// Boost includes
#include <boost/json.hpp>

// Euclid includes
#include <euclid/database/entity/ens/Subscription.h>

namespace Euclid::ENS {

    /**
     * @brief Why a filter cannot be stored, or nothing when it can: an empty attribute name, a
     * pattern that is not a regular expression, or more of either than is sensible.
     */
    std::optional<std::string> CheckSubscriptionFilter(const std::map<std::string, std::string> &filter);

    /**
     * @brief Whether a message with these attributes passes a filter.
     *
     * @par
     * Every attribute the filter names has to be there, and its whole value has to match the
     * pattern: "shop" does not match "workshop", ".*shop" does. Numbers and booleans are matched as
     * text (42, 1.5, true); a binary attribute never matches. An empty filter passes everything.
     *
     * @param filter attribute name to regular expression (Perl syntax).
     * @param attributes the message's attributes, as Dto::COM::Variant writes them to JSON.
     */
    bool MatchesFilter(const std::map<std::string, std::string> &filter, const boost::json::object &attributes);

    /**
     * @brief Whether a message is delivered to a subscription: it is active and its filter matches.
     */
    bool WantsMessage(const Database::Entity::ENS::Subscription &subscription, const boost::json::object &attributes);

}// namespace Euclid::ENS
