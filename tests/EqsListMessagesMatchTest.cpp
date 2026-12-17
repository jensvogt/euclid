// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#define BOOST_TEST_MODULE EqsListMessagesMatchTest
#include <boost/test/unit_test.hpp>

// C++ includes
#include <set>
#include <string>

// Euclid includes
#include <euclid/database/Database.h>
#include <euclid/database/MatchType.h>
#include <euclid/database/repository/eqs/MongoEqsRepository.h>

using Euclid::Database::MatchType;
using Euclid::Database::MongoEqsRepository;
using Euclid::Database::Entity::EQS::MessageStatus;

// list-messages narrowed by body - what "euclid-cli eqs list-messages --regex" asks for. The page
// and its total come from two queries, and the point of building their filter in one place is that
// they cannot disagree: a total that counted the whole queue while the page held only matches would
// page a client into empty pages.

namespace {

    constexpr auto kOrders = "ern:eqs:eu-central-1:000000000000:development:queue:orders";
    constexpr auto kInvoices = "ern:eqs:eu-central-1:000000000000:development:queue:invoices";

    void addMessage(MongoEqsRepository &repo, const std::string &queueErn, const std::string &messageId, const std::string &body) {
        Euclid::Database::Entity::EQS::Message message;
        message.messageId = messageId;
        message.ern = "ern:eqs:eu-central-1:000000000000:message:" + messageId;
        message.queueErn = queueErn;
        message.body = body;
        message.status = MessageStatus::AVAILABLE;
        repo.upsertMessage(message);
    }

    std::set<std::string> idsOf(const std::vector<Euclid::Database::Entity::EQS::Message> &messages) {
        std::set<std::string> ids;
        for (const auto &message: messages) ids.insert(message.messageId);
        return ids;
    }

    // Before the repository exists, which is why it is a base: members are built before a
    // constructor's body runs.
    struct MemoryStore {
        MemoryStore() { Euclid::Database::Database::instance().initializeMemory(); }
    };

    // A fresh in-memory store per test, so no test sees another's messages.
    struct Populated : MemoryStore {
        Populated() {
            addMessage(repo, kOrders, "m1", R"({"supplier":"USER123","status":"OK"})");
            addMessage(repo, kOrders, "m2", R"({"supplier":"USER456","status":"FAILED"})");
            addMessage(repo, kOrders, "m3", R"({"supplier":"USER123","status":"FAILED"})");
            // The same text in another queue, which a filter on body must not reach into.
            addMessage(repo, kInvoices, "m4", R"({"supplier":"USER123","status":"FAILED"})");
        }

        MongoEqsRepository repo;
    };

}// namespace

BOOST_FIXTURE_TEST_SUITE(ListMessagesMatch, Populated)

    BOOST_AUTO_TEST_CASE(NoFilterListsTheWholeQueue) {
        BOOST_TEST(repo.listMessages(kOrders, 0, 0, "created", "asc").size() == 3U);
        BOOST_TEST(repo.countMessages(kOrders) == 3);
    }

    BOOST_AUTO_TEST_CASE(ARegexMatchesAnywhereInTheBody) {
        const auto page = repo.listMessages(kOrders, 0, 0, "created", "asc", "USER123", MatchType::Regex);
        BOOST_TEST((idsOf(page) == std::set<std::string>{"m1", "m3"}));
        BOOST_TEST(repo.countMessages(kOrders, "USER123", MatchType::Regex) == 2);
    }

    BOOST_AUTO_TEST_CASE(AlternationIsARealExpression) {
        const auto page = repo.listMessages(kOrders, 0, 0, "created", "asc", "USER456|\"OK\"", MatchType::Regex);
        BOOST_TEST((idsOf(page) == std::set<std::string>{"m1", "m2"}));
    }

    BOOST_AUTO_TEST_CASE(TheFilterStaysInsideTheQueue) {
        BOOST_TEST(repo.countMessages(kOrders, "FAILED", MatchType::Regex) == 2);
        BOOST_TEST(repo.countMessages(kInvoices, "FAILED", MatchType::Regex) == 1);
    }

    BOOST_AUTO_TEST_CASE(NothingMatchingIsAnEmptyPageAndAZeroTotal) {
        BOOST_TEST(repo.listMessages(kOrders, 0, 0, "created", "asc", "USER999", MatchType::Regex).empty());
        BOOST_TEST(repo.countMessages(kOrders, "USER999", MatchType::Regex) == 0);
    }

BOOST_AUTO_TEST_SUITE_END()