// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

// C++ includes
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// Boost includes
#include <boost/asio/ip/address.hpp>

namespace Euclid::Database::Entity::EAG {

    /**
     * @brief One entry of a route's source allow-list: an IPv4 or IPv6 network in CIDR notation.
     *
     * @par
     * Held as the network's bytes and a prefix length rather than as Boost's network types, so one
     * comparison covers both families. A plain address is a network of one - /32 or /128.
     */
    struct SourceRange {

        /**
         * @brief Whether this is an IPv6 network.
         */
        bool v6 = false;

        /**
         * @brief The network address, in network byte order; only the first four bytes for IPv4.
         */
        std::array<std::uint8_t, 16> bytes{};

        /**
         * @brief Leading bits that have to match: 0-32 for IPv4, 0-128 for IPv6.
         */
        unsigned prefix = 0;
    };

    /**
     * @brief Parses "10.0.0.0/8", "192.168.1.7", "2001:db8::/32" or "::1".
     *
     * @par
     * Refuses a network with bits set past its prefix - "10.1.2.3/8" - rather than quietly
     * widening it to 10.0.0.0/8: somebody who wrote that meant either the host or the network, and
     * an allow-list is not the place to guess which.
     *
     * @param text the range as written.
     * @param error receives why it was refused.
     * @return the range, or nothing if it is not one.
     */
    [[nodiscard]]
    std::optional<SourceRange> ParseSourceRange(const std::string &given, std::string &error);

    /**
     * @brief The canonical text of a range: always with its prefix, IPv6 compressed.
     */
    [[nodiscard]]
    std::string FormatSourceRange(const SourceRange &range);

    /**
     * @brief Whether an address falls inside a range.
     *
     * @par
     * An IPv4 address that arrives as IPv6 - ::ffff:10.1.2.3, which is how a dual-stack listener
     * sees an IPv4 caller - is compared as the IPv4 address it is, so "10.0.0.0/8" still admits it.
     */
    [[nodiscard]]
    bool InSourceRange(const SourceRange &range, const boost::asio::ip::address &address);

    /**
     * @brief Whether a route with this allow-list admits a caller from this address.
     *
     * @par
     * An empty list admits everybody, which is what every route written before the list existed
     * means. An entry that does not parse admits nobody: the list is stored already checked, so
     * one that fails here has been damaged, and a damaged allow-list must not become an open one.
     *
     * @param ranges the route's allowedSources.
     * @param address the caller, as the connection reports it.
     * @return true if the request may go on.
     */
    [[nodiscard]]
    bool SourceAllowed(const std::vector<std::string> &ranges, const boost::asio::ip::address &address);

    /**
     * @brief Checks and canonicalises a whole allow-list, for storing.
     *
     * @param ranges the entries as given.
     * @param error receives the first entry that is not a range, and why.
     * @return the list in canonical form with duplicates removed, or nothing.
     */
    [[nodiscard]]
    std::optional<std::vector<std::string> > NormaliseSourceRanges(const std::vector<std::string> &ranges, std::string &error);

}// namespace Euclid::Database::Entity::EAG
