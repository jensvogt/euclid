// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#define BOOST_TEST_MODULE EnsSubscriptionDeliveryTest
#include <boost/test/unit_test.hpp>

// C++ includes
#include <chrono>
#include <filesystem>
#include <random>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

// MongoDB includes
#include <bsoncxx/builder/basic/document.hpp>
#include <bsoncxx/builder/basic/kvp.hpp>
#include <mongocxx/options/update.hpp>

// Boost includes
#include <boost/asio/local/stream_protocol.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/json.hpp>

// Euclid includes
#include <BucketDelivery.h>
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

    const std::string &bucketErn() {
        static const auto ern = Euclid::Core::createEsmBucketErn(kAccount, kNamespace, "archive");
        return ern;
    }

    // What ESM would have been handed, since the last fixture.
    std::vector<Euclid::Database::EventEnvelope> &toBucket() {
        static std::vector<Euclid::Database::EventEnvelope> events;
        return events;
    }

    // What EQS would have been handed, since the last fixture.
    std::vector<Euclid::Database::EventEnvelope> &toQueue() {
        static std::vector<Euclid::Database::EventEnvelope> events;
        return events;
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

    Answer call(const std::string &action, const object &body, const std::string &as = "admin") {
        http::request<http::string_body> req(http::verb::post, "/", 11);
        req.set(http::field::authorization, "Bearer " + Euclid::Core::JwtUtils::CreateToken(as, kJwtSecret));
        req.set("x-euclid-target", "ens");
        req.set("x-euclid-action", action);
        req.set("x-euclid-account-id", kAccount);
        req.set("x-euclid-namespace", kNamespace);
        req.set("x-euclid-user-id", as);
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
            Euclid::Core::Configuration::instance().set<long>("euclid.eventbus.subscription-cache-seconds", 0);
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
            Euclid::Database::EventBus::instance().Subscribe("eqs", "ens.message.published", [](const auto &event) {
                toQueue().push_back(event);
                return true;
            });
            toQueue().clear();
            // The server registered its handler once, on a database this fixture has since emptied.
            // Only the row is put back: subscribing here would replace the handler under test.
            using bsoncxx::builder::basic::kvp;
            using bsoncxx::builder::basic::make_document;
            const auto row = make_document(kvp("moduleType", "ens"), kvp("eventType", "esm.subscription.publication"));
            mongocxx::options::update upsert;
            upsert.upsert(true);
            Euclid::Database::Database::instance().collection("ees_subscriptions").update_one(row.view(), make_document(kvp("$setOnInsert", row.view())).view(), upsert);

            Euclid::Database::Entity::ESM::Bucket bucket;
            bucket.name = "archive";
            bucket.ern = bucketErn();
            bucket.accountId = kAccount;
            bucket.nameSpace = kNamespace;
            bucket.region = kRegion;
            std::ignore = factory.esmRepository()->upsertBucket(bucket);
            toBucket().clear();
            Euclid::Database::EventBus::instance().Subscribe("esm", "ens.bucket.delivery", [](const auto &event) {
                toBucket().push_back(event);
                return true;
            });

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

    // The one delivery on its way to the queue, as EQS would read it.
    object nextDelivery() {
        Euclid::Database::EventBus::instance().pollOnce("eqs");
        BOOST_REQUIRE_EQUAL(toQueue().size(), 1U);
        return toQueue().front().payload.as_object();
    }

    // An object written to a HIGH bucket that announces its objects to the topic, as ESM sends it.
    // Returns once ENS has handled it, whether this thread or the server's own poll got to it first.
    void announceObject(object systemAttributes = {{"priority", {{"type", "string"}, {"value", "LOW"}}},
                                                   {"correlationId", {{"type", "string"}, {"value", "c-1"}}}}) {
        auto &bus = Euclid::Database::EventBus::instance();
        const auto topicErn = Euclid::Core::createEnsTopicErn(kAccount, kNamespace, "events");
        const boost::json::value payload = object{{"body", "{}"}, {"attributes", object{}}, {"systemAttributes", std::move(systemAttributes)}, {"bucketPriority", "HIGH"}};
        bus.Publish("esm.subscription.publication", payload, "esm", {.targetErn = topicErn, .sourceErn = bucketErn(), .messageId = "n-1"});
        BOOST_REQUIRE_EQUAL(Euclid::Database::RepositoryFactory::instance().ensRepository()->findTopicByErn(topicErn).has_value(), true);
        for (int i = 0; i < 200 && bus.PendingDeliveries(topicErn) != 0; ++i) {
            bus.pollOnce("ens");
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        BOOST_REQUIRE_EQUAL(bus.PendingDeliveries(topicErn), 0);
    }

    // What announceObject() sent, with nothing that would outrank the object's own priority.
    void checkEnvelope(const object &payload) {
        BOOST_TEST(!payload.contains("priority"));
        BOOST_TEST_REQUIRE(payload.contains("bucketPriority"));
        BOOST_TEST(std::string(payload.at("bucketPriority").as_string()) == "HIGH");
        const auto &system = payload.at("systemAttributes").as_object();
        BOOST_TEST_REQUIRE(system.contains("priority"));
        BOOST_TEST_REQUIRE(system.contains("correlationId"));
        BOOST_TEST(std::string(system.at("priority").at("value").as_string()) == "LOW");
        BOOST_TEST(std::string(system.at("correlationId").at("value").as_string()) == "c-1");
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

// ── Object notifications ────────────────────────────────────────────────────

BOOST_FIXTURE_TEST_CASE(APublishersPriorityIsDelivered, Fixture) {
    std::ignore = ernOf(subscribe());
    BOOST_TEST(call("publish-message", {{"ern", "events"}, {"body", "x"}, {"priority", "HIGH"}}).status == 200);
    BOOST_TEST(std::string(nextDelivery().at("priority").as_string()) == "HIGH");
}

BOOST_FIXTURE_TEST_CASE(AnObjectNotificationDoesNotOutrankTheObjectsPriority, Fixture) {
    std::ignore = ernOf(subscribe());
    announceObject();
    checkEnvelope(nextDelivery());
}

BOOST_FIXTURE_TEST_CASE(AHeldObjectNotificationKeepsItsEnvelope, Fixture) {
    std::ignore = ernOf(subscribe());
    BOOST_TEST(call("stop-topic", {{"ern", "events"}}).status == 200);
    announceObject();
    BOOST_TEST(Euclid::Database::EventBus::instance().PendingDeliveries(queueErn()) == 0);

    BOOST_TEST(call("start-topic", {{"ern", "events"}}).status == 200);
    checkEnvelope(nextDelivery());
}

BOOST_FIXTURE_TEST_CASE(AResentObjectNotificationKeepsItsEnvelope, Fixture) {
    std::ignore = ernOf(subscribe());
    announceObject();
    std::ignore = nextDelivery();
    const auto messageId = toQueue().front().messageId;
    toQueue().clear();

    BOOST_TEST(call("resend-messages", {{"ern", "events"}, {"messageId", messageId}}).status == 200);
    checkEnvelope(nextDelivery());
}

BOOST_FIXTURE_TEST_CASE(AResentMessageIsStillNotStoredASecondTime, Fixture) {
    std::ignore = ernOf(subscribe());
    BOOST_TEST(call("subscribe", {{"sourceErn", "events"}, {"type", "ESM"}, {"targetErn", "archive"}}).status == 200);
    const auto topicErn = Euclid::Core::createEnsTopicErn(kAccount, kNamespace, "events");
    announceObject({{Euclid::ENS::kTopicsAttribute, {{"type", "string"}, {"value", topicErn}}}});
    std::ignore = nextDelivery();

    BOOST_TEST(call("resend-messages", {{"ern", "events"}, {"messageId", toQueue().front().messageId}}).status == 200);
    Euclid::Database::EventBus::instance().pollOnce("esm");
    BOOST_TEST(toBucket().empty());
}

// ── Buckets ─────────────────────────────────────────────────────────────────

BOOST_FIXTURE_TEST_CASE(ASubscribedBucketIsHandedTheMessageAndAKeyForIt, Fixture) {
    const auto subscribed = call("subscribe", {{"sourceErn", "events"}, {"type", "ESM"}, {"targetErn", "archive"}, {"filter", {{"source", "shop"}}}});
    BOOST_TEST(subscribed.status == 200);
    BOOST_TEST(std::string(subscribed.body.at("targetErn").as_string()) == bucketErn());

    std::ignore = deliveries("other");
    std::ignore = deliveries("shop");
    Euclid::Database::EventBus::instance().pollOnce("esm");

    BOOST_TEST_REQUIRE(toBucket().size() == 1U);
    const auto &event = toBucket().front();
    const auto &payload = event.payload.as_object();
    BOOST_TEST(event.targetErn == bucketErn());
    BOOST_TEST(std::string(payload.at("body").as_string()) == "x");
    BOOST_TEST(std::string(payload.at("owner").as_string()) == "admin");
    BOOST_TEST(payload.at("attributes").as_object().contains("source"));
    BOOST_TEST(payload.at("systemAttributes").as_object().contains(Euclid::ENS::kTopicsAttribute));
    const auto key = std::string(payload.at("key").as_string());
    BOOST_TEST(key.starts_with("events/20"));
    BOOST_TEST(key.ends_with(event.messageId + ".txt"));

    // A resend names the same object, so the bucket does not end up with two.
    BOOST_TEST(call("resend-messages", {{"ern", "events"}, {"messageId", event.messageId}}).status == 200);
    Euclid::Database::EventBus::instance().pollOnce("esm");
    BOOST_TEST_REQUIRE(toBucket().size() == 2U);
    BOOST_TEST(std::string(toBucket().back().payload.at("key").as_string()) == key);
}

BOOST_FIXTURE_TEST_CASE(OnlyWhoMayWriteToABucketMaySubscribeIt, Fixture) {
    auto &eam = *Euclid::Database::RepositoryFactory::instance().eamRepository();
    const auto account = [&eam](const std::string &userId, const std::string &role, const std::string &resource) {
        Euclid::Database::Entity::EAM::User user;
        user.userId = userId;
        user.email = userId + "@example.org";
        user.accountId = kAccount;
        user.region = kRegion;
        user.ern = std::string("ern:eam:") + kRegion + ":" + kAccount + ":user:" + userId;
        std::ignore = eam.upsertUser(user);
        Euclid::Database::Entity::EAM::Grant grant;
        grant.role = role;
        grant.principal = user.ern;
        grant.accountId = kAccount;
        grant.namespaces = {kNamespace};
        grant.resources = {resource};
        std::ignore = eam.addGrant(grant);
    };
    // All may subscribe. A consumer may put no objects, and the neighbour only into another bucket.
    account("reader", "consumer", "*");
    account("neighbour", "application", Euclid::Core::createEsmBucketErn(kAccount, kNamespace, "other"));
    account("writer", "application", bucketErn());
    const object request{{"sourceErn", "events"}, {"type", "ESM"}, {"targetErn", "archive"}};

    // Both refusals are a 403, so the reason is what says it was the bucket and not the subscribing.
    const auto refused = call("subscribe", request, "reader");
    BOOST_TEST(refused.status == 403);
    BOOST_TEST(boost::json::serialize(refused.body).find("esm:put-object") != std::string::npos, boost::json::serialize(refused.body));

    BOOST_TEST(call("subscribe", request, "neighbour").status == 403);

    const auto allowed = call("subscribe", request, "writer");
    BOOST_TEST(allowed.status == 200, boost::json::serialize(allowed.body));
}

BOOST_FIXTURE_TEST_CASE(ABucketThatDoesNotExistCannotBeSubscribed, Fixture) {
    BOOST_TEST(call("subscribe", {{"sourceErn", "events"}, {"type", "ESM"}, {"targetErn", "nowhere"}}).status == 404);
    BOOST_TEST(call("subscribe", {{"sourceErn", "events"}, {"type", "ESM"}, {"targetErn", queueErn()}}).status == 400);
}

BOOST_AUTO_TEST_CASE(AMessageIsNotStoredASecondTimeByTheSameTopic) {
    const auto once = Euclid::ENS::StampTopic("ern:topic:a", {{"priority", {{"type", "string"}, {"value", "HIGH"}}}});
    BOOST_TEST_REQUIRE(once.has_value());
    BOOST_TEST(once->contains("priority"));
    BOOST_TEST(!Euclid::ENS::StampTopic("ern:topic:a", *once).has_value());

    // By way of another topic as well, and a topic whose name begins like it is another one.
    const auto twice = Euclid::ENS::StampTopic("ern:topic:ab", *once);
    BOOST_TEST_REQUIRE(twice.has_value());
    BOOST_TEST(!Euclid::ENS::StampTopic("ern:topic:a", *twice).has_value());
    BOOST_TEST(!Euclid::ENS::StampTopic("ern:topic:ab", *twice).has_value());
}
