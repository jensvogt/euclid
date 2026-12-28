// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#define BOOST_TEST_MODULE EnsSubscriptionFilterTest
#include <boost/test/unit_test.hpp>

#include <map>
#include <string>

#include <boost/json.hpp>

#include <SubscriptionFilter.h>

#include <euclid/dto/com/Variant.h>

using namespace Euclid;
using Dto::COM::Variant;

namespace {

    // As a publish hands them over: written to JSON by the Variant itself.
    boost::json::object attributes(const std::map<std::string, Variant> &values) {
        boost::json::object object;
        for (const auto &[name, value]: values) object[name] = boost::json::value_from(value);
        return object;
    }

    bool matches(const std::string &pattern, const Variant &value) {
        return ENS::MatchesFilter({{"a", pattern}}, attributes({{"a", value}}));
    }

    Variant text(const std::string &value) { return Variant(value); }

}// namespace

BOOST_AUTO_TEST_CASE(AnEmptyFilterPassesEverything) {
    BOOST_TEST(ENS::MatchesFilter({}, {}));
    BOOST_TEST(ENS::MatchesFilter({}, attributes({{"a", text("x")}})));
}

BOOST_AUTO_TEST_CASE(TheWholeValueHasToMatch) {
    BOOST_TEST(matches("shop", text("shop")));
    BOOST_TEST(!matches("shop", text("workshop")));
    BOOST_TEST(matches(".*shop", text("workshop")));
    BOOST_TEST(matches("shop|web", text("web")));
    BOOST_TEST(!matches("shop|web", text("webshop")));
    BOOST_TEST(matches("eu-(central|west)-[0-9]+", text("eu-west-12")));
}

BOOST_AUTO_TEST_CASE(CaseMattersUnlessThePatternSaysOtherwise) {
    BOOST_TEST(!matches("shop", text("Shop")));
    BOOST_TEST(matches("(?i)shop", text("Shop")));
}

BOOST_AUTO_TEST_CASE(EveryAttributeNamedHasToMatch) {
    const std::map<std::string, std::string> filter{{"source", "shop"}, {"region", "eu-.*"}};

    BOOST_TEST(ENS::MatchesFilter(filter, attributes({{"source", text("shop")}, {"region", text("eu-1")}, {"other", text("x")}})));
    BOOST_TEST(!ENS::MatchesFilter(filter, attributes({{"source", text("shop")}, {"region", text("us-1")}})));
    BOOST_TEST(!ENS::MatchesFilter(filter, attributes({{"source", text("shop")}})));
}

BOOST_AUTO_TEST_CASE(AMissingAttributeDoesNotMatchEvenAPatternThatMatchesNothing) {
    BOOST_TEST(!ENS::MatchesFilter({{"a", ".*"}}, {}));
    BOOST_TEST(matches(".*", text("")));
}

BOOST_AUTO_TEST_CASE(NumbersAndBooleansAreMatchedAsText) {
    BOOST_TEST(matches("4[0-9]", Variant(42)));
    BOOST_TEST(matches("-7", Variant(-7L)));
    BOOST_TEST(matches("1\\.5", Variant(1.5)));
    BOOST_TEST(matches("0\\.1", Variant(0.1f)));
    BOOST_TEST(matches("true", Variant(true)));
    BOOST_TEST(!matches("true", Variant(false)));
}

BOOST_AUTO_TEST_CASE(ABinaryAttributeNeverMatches) {
    BOOST_TEST(!matches(".*", Variant(Dto::COM::Binary{1, 2, 3})));
}

BOOST_AUTO_TEST_CASE(AFilterThatIsNoRegularExpressionIsRefused) {
    BOOST_TEST(!ENS::CheckSubscriptionFilter({}).has_value());
    BOOST_TEST(!ENS::CheckSubscriptionFilter({{"a", "shop|web"}}).has_value());
    BOOST_TEST(ENS::CheckSubscriptionFilter({{"a", "(shop"}}).has_value());
    BOOST_TEST(ENS::CheckSubscriptionFilter({{"", "shop"}}).has_value());
    BOOST_TEST(ENS::CheckSubscriptionFilter({{"a", std::string(1025, 'x')}}).has_value());

    // One that got into the database some other way: nothing delivered, nothing thrown.
    BOOST_TEST(!matches("(shop", text("shop")));
}

// What std::regex crashes on, and what would otherwise hold a request thread for good.
BOOST_AUTO_TEST_CASE(LongValuesAndRunawayPatternsAreSurvived) {
    BOOST_TEST(matches(".*", text(std::string(1'000'000, 'a'))));

    // Too much for Boost as well, which gives up on it - no match, and no crash.
    BOOST_TEST(!matches("(a|b)*", text(std::string(1'000'000, 'a'))));
    BOOST_TEST(!matches("(a+)+", text(std::string(60, 'a') + "!")));
}

BOOST_AUTO_TEST_CASE(ASubscriptionWantsAMessageWhenActiveAndMatching) {
    Database::Entity::ENS::Subscription subscription;
    subscription.filter = {{"source", "shop"}};
    const auto matching = attributes({{"source", text("shop")}});

    BOOST_TEST(ENS::WantsMessage(subscription, matching));
    BOOST_TEST(!ENS::WantsMessage(subscription, {}));

    subscription.status = Database::Entity::ENS::kSubscriptionInactive;
    BOOST_TEST(!ENS::WantsMessage(subscription, matching));
}
