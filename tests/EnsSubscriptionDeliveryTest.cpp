// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#define BOOST_TEST_MODULE EnsSubscriptionDeliveryTest
#include <boost/test/unit_test.hpp>

// C++ includes
#include <filesystem>
#include <random>
#include <string>
#include <tuple>

// Boost includes
#include <boost/asio/local/stream_protocol.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/json.hpp>

// Euclid includes
#include <EnsServer.h>
#include <euclid/core/Configuration.h>
#include <euclid/core/ErnUtils.h>
#include <euclid/core/JwtUtils.h>
#include <euclid/database/Database.h>
#include <euclid/database/EventBus.h>
#include <euclid/database/RepositoryFactory.h>

// Whether a publish reaches a subscribed queue, by the subscription's status and filter. Driven
// through the server's socket; a delivery is an event addressed to the queue, which is what an EQS
// instance turns into a message.

namespace {

    namespace http = boost::beast::http;
    using boost::json::object;

    constexpr auto kJwtSecret = "test-jwt-secret-at-least-32-bytes-long-for-hs256";
    constexpr auto kAccount = "000000000000";
    constexpr auto kRegion = "eu-central-1";
    constexpr auto kNamespace = "development";

    std::filesystem::path scratch() {
        static const auto path = std::filesystem::temp_directory_path() / ("euclid-ens-sub-test-" + std::to_string(std::random_device{}()));
        return path;
    }

    const std::string &queueErn() {
        static const auto ern = Euclid::Core::createEqsQueueErn(kAccount, kNamespace, "orders");
        return ern;
    }

    Euclid::ENS::EnsServer &server() {
        static Euclid::ENS::EnsServer *instance = [] {
            std::filesystem::create_directories(scratch());
            auto *created = new Euclid::ENS::EnsServer((scratch() / "ens.sock").string(), 2);
            created->start();
            return created;
        }();
        return *instance;
    }

    struct Answer {
        int status;
        object body;
    };

    Answer call(const std::string &action, const object &body) {
        http::request<http::string_body> req(http::verb::post, "/", 11);
        req.set(http::field::authorization, "Bearer " + Euclid::Core::JwtUtils::CreateToken("admin", kJwtSecret));
        req.set("x-euclid-target", "ens");
        req.set("x-euclid-action", action);
        req.set("x-euclid-account-id", kAccount);
        req.set("x-euclid-namespace", kNamespace);
        req.set("x-euclid-user-id", "admin");
        req.body() = boost::json::serialize(body);
        req.prepare_payload();

        boost::asio::io_context ioc;
        boost::asio::local::stream_protocol::socket socket(ioc);
        socket.connect(boost::asio::local::stream_protocol::endpoint((scratch() / "ens.sock").string()));
        http::write(socket, req);
        boost::beast::flat_buffer buffer;
        http::response<http::string_body> res;
        http::read(socket, buffer, res);

        boost::system::error_code ec;
        const auto parsed = boost::json::parse(res.body(), ec);
        return {static_cast<int>(res.result_int()), !ec && parsed.is_object() ? parsed.as_object() : object{}};
    }

    struct Fixture {
        Fixture() {
            auto &factory = Euclid::Database::RepositoryFactory::instance();
            Euclid::Core::Configuration::instance().set<std::string>("euclid.modules.eam.jwt-secret", kJwtSecret);
            // The test writes only through the server, but starts each case on an empty database.
            Euclid::Core::Configuration::instance().set<long>("euclid.modules.ens.subscription-cache-seconds", 0);
            Euclid::Database::Database::instance().initializeMemory();
            std::ignore = server();
            Euclid::Database::WireAuthorizationLookup();

            Euclid::Database::Entity::EAM::User admin;
            admin.userId = "admin";
            admin.email = "admin@example.org";
            admin.accountId = kAccount;
            admin.region = kRegion;
            admin.ern = std::string("ern:eam:") + kRegion + ":" + kAccount + ":user:admin";
            std::ignore = factory.eamRepository()->upsertUser(admin);
            Euclid::Database::Entity::EAM::UserGroup administrators;
            administrators.name = Euclid::Database::kEamAdministratorGroupName;
            administrators.accountId = kAccount;
            administrators.region = kRegion;
            administrators.userIds = {"admin"};
            std::ignore = factory.eamRepository()->upsertUserGroup(administrators);

            Euclid::Database::Entity::EQS::Queue queue;
            queue.name = "orders";
            queue.ern = queueErn();
            queue.accountId = kAccount;
            queue.nameSpace = kNamespace;
            queue.region = kRegion;
            std::ignore = factory.eqsRepository()->upsertQueue(queue);

            // Registers EQS as a subscriber, without which a published event goes nowhere. Never
            // started, so deliveries stay where they can be counted.
            Euclid::Database::EventBus::instance().Subscribe("eqs", "ens.message.published", [](const auto &) { return true; });

            BOOST_REQUIRE_EQUAL(call("create-topic", {{"name", "events"}}).status, 200);
        }
    };

    Answer subscribe(object extra = {}) {
        extra["sourceErn"] = "events";
        extra["type"] = "SQS";
        extra["targetErn"] = "orders";
        return call("subscribe", extra);
    }

    // Publishes one message and says how many deliveries it put on the way to the queue.
    long deliveries(const std::string &source) {
        const auto before = Euclid::Database::EventBus::instance().PendingDeliveries(queueErn());
        const auto answer = call("publish-message", {{"ern", "events"}, {"body", "x"}, {"priority", "MEDIUM"},
                                                     {"attributes", {{"source", {{"type", "string"}, {"value", source}}}}}});
        BOOST_REQUIRE_EQUAL(answer.status, 200);
        return Euclid::Database::EventBus::instance().PendingDeliveries(queueErn()) - before;
    }

    std::string ernOf(const Answer &answer) {
        BOOST_REQUIRE_EQUAL(answer.status, 200);
        return std::string(answer.body.at("ern").as_string());
    }

}// namespace

BOOST_FIXTURE_TEST_CASE(WithoutAFilterEveryMessageIsDelivered, Fixture) {
    std::ignore = ernOf(subscribe());
    BOOST_TEST(deliveries("shop") == 1);
    BOOST_TEST(deliveries("other") == 1);
}

BOOST_FIXTURE_TEST_CASE(AFilterGivenOnSubscribeDeliversOnlyWhatMatches, Fixture) {
    std::ignore = ernOf(subscribe({{"filter", {{"source", "shop|web.*"}}}}));
    BOOST_TEST(deliveries("shop") == 1);
    BOOST_TEST(deliveries("web-2") == 1);
    BOOST_TEST(deliveries("workshop") == 0);
}

BOOST_FIXTURE_TEST_CASE(AFilterCanBeReplacedAndRemoved, Fixture) {
    const auto ern = ernOf(subscribe({{"filter", {{"source", "shop"}}}}));

    BOOST_TEST(call("set-subscription-filter", {{"ern", ern}, {"filter", {{"source", "web"}}}}).status == 200);
    BOOST_TEST(deliveries("shop") == 0);
    BOOST_TEST(deliveries("web") == 1);

    BOOST_TEST(call("set-subscription-filter", {{"ern", ern}, {"filter", object{}}}).status == 200);
    BOOST_TEST(deliveries("shop") == 1);
}

BOOST_FIXTURE_TEST_CASE(SubscribingAgainKeepsTheFilterUnlessAnotherIsGiven, Fixture) {
    std::ignore = ernOf(subscribe({{"filter", {{"source", "shop"}}}}));

    std::ignore = ernOf(subscribe());
    BOOST_TEST(deliveries("web") == 0);

    std::ignore = ernOf(subscribe({{"filter", {{"source", "web"}}}}));
    BOOST_TEST(deliveries("web") == 1);
    BOOST_TEST(deliveries("shop") == 0);
}

BOOST_FIXTURE_TEST_CASE(AFilterThatCannotBeAppliedIsRefused, Fixture) {
    const auto ern = ernOf(subscribe());

    BOOST_TEST(subscribe({{"filter", {{"source", "(shop"}}}}).status == 400);
    BOOST_TEST(subscribe({{"filter", {{"source", 1}}}}).status == 400);
    BOOST_TEST(subscribe({{"filter", "source"}}).status == 400);
    BOOST_TEST(call("set-subscription-filter", {{"ern", ern}, {"filter", {{"source", "(shop"}}}}).status == 400);
    BOOST_TEST(call("set-subscription-filter", {{"ern", ern}}).status == 400);
    BOOST_TEST(call("set-subscription-filter", {{"ern", ern + "x"}, {"filter", object{}}}).status == 404);
}

BOOST_FIXTURE_TEST_CASE(AnInactiveSubscriptionGetsNothingUntilItIsActiveAgain, Fixture) {
    const auto ern = ernOf(subscribe());

    BOOST_TEST(call("set-subscription-status", {{"ern", ern}, {"status", "inactive"}}).status == 200);
    BOOST_TEST(deliveries("shop") == 0);
    BOOST_TEST(std::string(subscribe().body.at("status").as_string()) == "INACTIVE");

    BOOST_TEST(call("set-subscription-status", {{"ern", ern}, {"status", "ACTIVE"}}).status == 200);
    BOOST_TEST(deliveries("shop") == 1);

    BOOST_TEST(call("set-subscription-status", {{"ern", ern}, {"status", "PAUSED"}}).status == 400);
    BOOST_TEST(call("set-subscription-status", {{"ern", ern + "x"}, {"status", "ACTIVE"}}).status == 404);
}
