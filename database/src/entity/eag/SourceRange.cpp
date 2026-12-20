// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// C++ includes
#include <algorithm>
#include <charconv>
#include <cstddef>

// Boost includes
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/address_v6.hpp>
#include <boost/system/error_code.hpp>

// Euclid includes
#include <euclid/database/entity/eag/SourceRange.h>

namespace Euclid::Database::Entity::EAG {

    namespace {

        // Whether every bit past `prefix` is zero, which is what makes the bytes a network address
        // rather than a host inside one.
        bool hostBitsClear(const std::array<std::uint8_t, 16> &bytes, const std::size_t length, const unsigned prefix) {
            for (std::size_t i = 0; i < length; ++i) {
                const auto bitsBefore = static_cast<unsigned>(i * 8);
                if (bitsBefore + 8 <= prefix) continue;
                const auto keep = prefix > bitsBefore ? prefix - bitsBefore : 0U;
                const auto mask = static_cast<std::uint8_t>(keep == 0 ? 0x00 : (0xFF << (8 - keep)) & 0xFF);
                if ((bytes[i] & static_cast<std::uint8_t>(~mask)) != 0) return false;
            }
            return true;
        }

        // Whether the first `prefix` bits of the two agree.
        bool samePrefix(const std::array<std::uint8_t, 16> &a, const std::array<std::uint8_t, 16> &b, const unsigned prefix) {
            const auto whole = prefix / 8;
            for (unsigned i = 0; i < whole; ++i) {
                if (a[i] != b[i]) return false;
            }
            if (const auto rest = prefix % 8; rest != 0) {
                const auto mask = static_cast<std::uint8_t>((0xFF << (8 - rest)) & 0xFF);
                if ((a[whole] & mask) != (b[whole] & mask)) return false;
            }
            return true;
        }

    }// namespace

    std::optional<SourceRange> ParseSourceRange(const std::string &given, std::string &error) {

        // Surrounding blanks are a list written by hand ("10.0.0.0/8, 192.168.1.7"), not a mistake.
        const auto first = given.find_first_not_of(" \t");
        const auto text = first == std::string::npos ? std::string() : given.substr(first, given.find_last_not_of(" \t") - first + 1);

        const auto slash = text.find('/');
        const auto host = text.substr(0, slash);

        boost::system::error_code ec;
        const auto address = boost::asio::ip::make_address(host, ec);
        if (ec || host.empty()) {
            error = "not an IP address or network: \"" + text + "\"";
            return std::nullopt;
        }

        SourceRange range;
        range.v6 = address.is_v6();
        const unsigned width = range.v6 ? 128 : 32;
        if (range.v6) {
            const auto b = address.to_v6().to_bytes();
            std::ranges::copy(b, range.bytes.begin());
        } else {
            const auto b = address.to_v4().to_bytes();
            std::ranges::copy(b, range.bytes.begin());
        }

        range.prefix = width;
        if (slash != std::string::npos) {
            const auto digits = text.substr(slash + 1);
            unsigned prefix = 0;
            const auto [end, parsed] = std::from_chars(digits.data(), digits.data() + digits.size(), prefix);
            if (digits.empty() || parsed != std::errc{} || end != digits.data() + digits.size() || prefix > width) {
                error = "prefix length has to be 0 to " + std::to_string(width) + ": \"" + text + "\"";
                return std::nullopt;
            }
            range.prefix = prefix;
        }

        if (!hostBitsClear(range.bytes, range.v6 ? 16 : 4, range.prefix)) {
            error = "\"" + text + "\" has bits set past its prefix; write the network address, or the single host as /"
                    + std::to_string(width);
            return std::nullopt;
        }
        return range;
    }

    std::string FormatSourceRange(const SourceRange &range) {
        if (range.v6) {
            boost::asio::ip::address_v6::bytes_type b{};
            std::copy_n(range.bytes.begin(), 16, b.begin());
            return boost::asio::ip::address_v6(b).to_string() + "/" + std::to_string(range.prefix);
        }
        boost::asio::ip::address_v4::bytes_type b{};
        std::copy_n(range.bytes.begin(), 4, b.begin());
        return boost::asio::ip::address_v4(b).to_string() + "/" + std::to_string(range.prefix);
    }

    bool InSourceRange(const SourceRange &range, const boost::asio::ip::address &address) {

        // A dual-stack socket reports an IPv4 caller as ::ffff:a.b.c.d. Compared as IPv6 it would
        // match no IPv4 range at all, and every IPv4 allow-list would lock out every caller.
        auto caller = address;
        if (caller.is_v6() && caller.to_v6().is_v4_mapped()) {
            caller = boost::asio::ip::make_address_v4(boost::asio::ip::v4_mapped, caller.to_v6());
        }
        if (caller.is_v6() != range.v6) return false;

        std::array<std::uint8_t, 16> bytes{};
        if (caller.is_v6()) {
            const auto b = caller.to_v6().to_bytes();
            std::ranges::copy(b, bytes.begin());
        } else {
            const auto b = caller.to_v4().to_bytes();
            std::ranges::copy(b, bytes.begin());
        }
        return samePrefix(range.bytes, bytes, range.prefix);
    }

    bool SourceAllowed(const std::vector<std::string> &ranges, const boost::asio::ip::address &address) {
        if (ranges.empty()) return true;
        for (const auto &text: ranges) {
            std::string ignored;
            if (const auto range = ParseSourceRange(text, ignored); range.has_value() && InSourceRange(*range, address)) return true;
        }
        return false;
    }

    std::optional<std::vector<std::string> > NormaliseSourceRanges(const std::vector<std::string> &ranges, std::string &error) {
        std::vector<std::string> canonical;
        for (const auto &text: ranges) {
            const auto range = ParseSourceRange(text, error);
            if (!range.has_value()) return std::nullopt;
            if (auto formatted = FormatSourceRange(*range); !std::ranges::contains(canonical, formatted)) {
                canonical.push_back(std::move(formatted));
            }
        }
        return canonical;
    }

}// namespace Euclid::Database::Entity::EAG
