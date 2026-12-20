// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#define BOOST_TEST_MODULE SourceRangeTest
#include <boost/test/unit_test.hpp>

// C++ includes
#include <string>
#include <vector>

// Boost includes
#include <boost/asio/ip/address.hpp>

// Euclid includes
#include <euclid/database/entity/eag/SourceRange.h>

using namespace Euclid::Database::Entity::EAG;

namespace {
    boost::asio::ip::address ip(const std::string &text) { return boost::asio::ip::make_address(text); }

    std::string canonical(const std::string &text) {
        std::string error;
        const auto range = ParseSourceRange(text, error);
        return range.has_value() ? FormatSourceRange(*range) : "error: " + error;
    }

    bool refused(const std::string &text) {
        std::string error;
        return !ParseSourceRange(text, error).has_value() && !error.empty();
    }
}// namespace

BOOST_AUTO_TEST_SUITE(SourceRangeTests)

    BOOST_AUTO_TEST_CASE(AddressesAndRangesAreReadInCanonicalForm) {
        BOOST_TEST(canonical("10.0.0.0/8") == "10.0.0.0/8");
        BOOST_TEST(canonical(" 192.168.1.7 ") == "192.168.1.7/32");
        BOOST_TEST(canonical("0.0.0.0/0") == "0.0.0.0/0");
        BOOST_TEST(canonical("2001:DB8:0:0::/32") == "2001:db8::/32");
        BOOST_TEST(canonical("::1") == "::1/128");
    }

    BOOST_AUTO_TEST_CASE(NonsenseIsRefused) {
        BOOST_TEST(refused(""));
        BOOST_TEST(refused("example.com"));
        BOOST_TEST(refused("10.0.0.256"));
        BOOST_TEST(refused("10.0.0.0/33"));
        BOOST_TEST(refused("10.0.0.0/"));
        BOOST_TEST(refused("10.0.0.0/-1"));
        BOOST_TEST(refused("10.0.0.0/8x"));
        BOOST_TEST(refused("2001:db8::/129"));
    }

    // 10.0.0.1/8 is either a typo for 10.0.0.0/8 or for 10.0.0.1 - guessing either widens or
    // narrows the route silently, so it is refused.
    BOOST_AUTO_TEST_CASE(HostBitsPastThePrefixAreRefused) {
        BOOST_TEST(refused("10.0.0.1/8"));
        BOOST_TEST(refused("192.168.1.128/24"));
        BOOST_TEST(refused("2001:db8::1/64"));
        BOOST_TEST(!refused("192.168.1.128/25"));
    }

    BOOST_AUTO_TEST_CASE(AnAddressMatchesTheRangesItIsIn) {
        std::string error;
        const auto v4 = *ParseSourceRange("10.1.0.0/16", error);
        BOOST_TEST(InSourceRange(v4, ip("10.1.255.3")));
        BOOST_TEST(!InSourceRange(v4, ip("10.2.0.1")));
        BOOST_TEST(!InSourceRange(v4, ip("::1")));

        const auto odd = *ParseSourceRange("192.168.0.0/23", error);
        BOOST_TEST(InSourceRange(odd, ip("192.168.1.200")));
        BOOST_TEST(!InSourceRange(odd, ip("192.168.2.0")));

        const auto v6 = *ParseSourceRange("2001:db8::/32", error);
        BOOST_TEST(InSourceRange(v6, ip("2001:db8:ffff::1")));
        BOOST_TEST(!InSourceRange(v6, ip("2001:db9::1")));
        BOOST_TEST(!InSourceRange(v6, ip("10.1.0.1")));
    }

    // A dual-stack socket reports an IPv4 caller as ::ffff:a.b.c.d; it is still that IPv4 caller.
    BOOST_AUTO_TEST_CASE(AMappedAddressIsMatchedAsIPv4) {
        std::string error;
        const auto v4 = *ParseSourceRange("192.0.2.0/24", error);
        BOOST_TEST(InSourceRange(v4, ip("::ffff:192.0.2.9")));
        BOOST_TEST(!InSourceRange(v4, ip("::ffff:198.51.100.9")));
    }

    BOOST_AUTO_TEST_CASE(AnEmptyListAllowsEveryone) {
        BOOST_TEST(SourceAllowed({}, ip("203.0.113.5")));
        BOOST_TEST(SourceAllowed({}, ip("::1")));
    }

    BOOST_AUTO_TEST_CASE(AListAllowsOnlyWhatItNames) {
        const std::vector<std::string> list{"10.0.0.0/8", "192.168.1.7/32", "2001:db8::/32"};
        BOOST_TEST(SourceAllowed(list, ip("10.9.9.9")));
        BOOST_TEST(SourceAllowed(list, ip("192.168.1.7")));
        BOOST_TEST(!SourceAllowed(list, ip("192.168.1.8")));
        BOOST_TEST(SourceAllowed(list, ip("2001:db8::42")));
        BOOST_TEST(!SourceAllowed(list, ip("127.0.0.1")));
    }

    // A stored entry that no longer parses must not open the route: it matches nobody.
    BOOST_AUTO_TEST_CASE(AnUnreadableEntryFailsClosed) {
        BOOST_TEST(!SourceAllowed({"not-an-address"}, ip("10.0.0.1")));
        BOOST_TEST(SourceAllowed({"not-an-address", "10.0.0.0/8"}, ip("10.0.0.1")));
    }

    BOOST_AUTO_TEST_CASE(AListIsNormalisedAndDeduplicated) {
        std::string error;
        const auto list = NormaliseSourceRanges({"10.0.0.0/8", "192.168.1.7", "192.168.1.7/32", "2001:DB8::/32"}, error);
        BOOST_TEST_REQUIRE(list.has_value(), error);
        BOOST_TEST(*list == (std::vector<std::string>{"10.0.0.0/8", "192.168.1.7/32", "2001:db8::/32"}), boost::test_tools::per_element());

        BOOST_TEST(!NormaliseSourceRanges({"10.0.0.0/8", "10.0.0.1/8"}, error).has_value());
        BOOST_TEST(error.find("10.0.0.1/8") != std::string::npos, error);
    }

BOOST_AUTO_TEST_SUITE_END()
