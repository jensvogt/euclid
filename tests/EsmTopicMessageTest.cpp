// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#define BOOST_TEST_MODULE EsmTopicMessageTest
#include <boost/test/unit_test.hpp>

// C++ includes
#include <filesystem>
#include <random>
#include <string>

// Boost includes
#include <boost/asio/local/stream_protocol.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/json.hpp>

// Euclid includes
#include <EsmServer.h>
#include <euclid/core/Configuration.h>
#include <euclid/core/ErnUtils.h>
#include <euclid/core/JwtUtils.h>
#include <euclid/database/Database.h>
#include <euclid/database/EventBus.h>
#include <euclid/database/RepositoryFactory.h>

// The ESM half of a topic's bucket subscription: the event ENS publishes becomes an object, once,
// like any other object in the bucket. Driven by publishing that event on the bus.

namespace {

    namespace http = boost::beast::http;
    using Euclid::Database::EventBus;

    constexpr auto kJwtSecret = "test-jwt-secret-at-least-32-bytes-long-for-hs256";
    constexpr auto kAccount = "000000000000";
    constexpr auto kRegion = "eu-central-1";
    constexpr auto kNamespace = "development";
    constexpr auto kSubscriber = "invoice-service";
    constexpr auto kDeliveries = "notifications";
    constexpr auto kTopic = "ern:ens:eu-central-1:000000000000:development:topic:events";
    constexpr auto kKey = "events/2026/12/28/m-1.txt";

    std::filesystem::path scratch() {
        static const auto path = std::filesystem::temp_directory_path() / ("euclid-topic-message-test-" + std::to_string(std::random_device{}()));
        return path;
    }

    std::string bucketErn() { return Euclid::Core::createEsmBucketErn(kAccount, kNamespace, "incoming"); }

    Euclid::ESM::EsmServer &server() {
        static Euclid::ESM::EsmServer *instance = [] {
            std::filesystem::create_directories(scratch() / "esm");
            auto *created = new Euclid::ESM::EsmServer((scratch() / "esm.sock").string(), 2);
            created->start();
            return created;
        }();
        return *instance;
    }

    struct Fixture {
        Fixture() {
            auto &configuration = Euclid::Core::Configuration::instance();
            configuration.set<std::string>("euclid.modules.eam.jwt-secret", kJwtSecret);
            configuration.set<std::string>("euclid.modules.esm.data-dir", (scratch() / "esm").string());
            Euclid::Database::Database::instance().initializeMemory();
            std::ignore = server();

            const auto &factory = Euclid::Database::RepositoryFactory::instance();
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

            // The server is made once and the database for every case, which forgets who subscribed.
            EventBus::instance().SubscribeExternal(kDeliveries, "esm.subscription.publication", {}, "");

            Euclid::Database::Entity::ESM::Bucket bucket;
            bucket.name = "incoming";
            bucket.ern = bucketErn();
            bucket.accountId = kAccount;
            bucket.nameSpace = kNamespace;
            bucket.region = kRegion;
            std::ignore = factory.esmRepository()->upsertBucket(bucket);

            EventBus::instance().SubscribeExternal(kSubscriber, "esm.object.created", {}, kAccount);
        }
    };

    int call(const std::string &action, const std::string &body, const std::map<std::string, std::string> &headers = {}) {
        http::request<http::string_body> req(http::verb::post, "/", 11);
        req.set(http::field::authorization, "Bearer " + Euclid::Core::JwtUtils::CreateToken("admin", kJwtSecret));
        req.set("x-euclid-target", "esm");
        req.set("x-euclid-action", action);
        req.set("x-euclid-account-id", kAccount);
        req.set("x-euclid-namespace", kNamespace);
        for (const auto &[name, value]: headers) req.set(name, value);
        req.body() = body;
        req.prepare_payload();

        boost::asio::io_context ioc;
        boost::asio::local::stream_protocol::socket socket(ioc);
        socket.connect(boost::asio::local::stream_protocol::endpoint((scratch() / "esm.sock").string()));
        http::write(socket, req);
        boost::beast::flat_buffer buffer;
        http::response<http::string_body> res;
        http::read(socket, buffer, res);
        return static_cast<int>(res.result_int());
    }

    Euclid::Database::IEsmRepository &repository() { return *Euclid::Database::RepositoryFactory::instance().esmRepository(); }

    // What ENS publishes for one message, and ESM working through it.
    void deliver(const std::string &body = "hello", const std::string &key = kKey, const std::string &target = bucketErn()) {
        EventBus::instance().Publish("ens.bucket.delivery",
                                     boost::json::object{{"body", body}, {"key", key}, {"owner", "admin"}, {"subscriptionErn", "sub-1"},
                                                         {"attributes", {{"source", {{"type", "string"}, {"value", "shop"}}}}},
                                                         {"systemAttributes", {{"euclid.topics", {{"type", "string"}, {"value", kTopic}}}}}},
                                     "ens", {.targetErn = target, .sourceErn = kTopic, .messageId = "m-1"});
        EventBus::instance().pollOnce("esm");
    }

    long announced() { return static_cast<long>(EventBus::instance().ClaimEvents(kSubscriber, 10, std::chrono::seconds(30)).size()); }

}// namespace

BOOST_FIXTURE_TEST_SUITE(EsmTopicMessageTest, Fixture)

    BOOST_AUTO_TEST_CASE(AMessageBecomesAnObject) {
        deliver();

        const auto object = repository().findObjectByBucketAndKey(bucketErn(), kKey);
        BOOST_TEST_REQUIRE(object.has_value());
        BOOST_TEST(object->size == 5L);
        BOOST_TEST(object->owner == "admin");
        BOOST_TEST(object->accountId == kAccount);
        BOOST_TEST(object->nameSpace == kNamespace);
        BOOST_TEST(object->attributes.at("source").get<std::string>() == "shop");
        BOOST_TEST(repository().findBucketByErn(bucketErn())->objects == 1);
        BOOST_TEST(announced() == 1L);
        BOOST_TEST(EventBus::instance().PendingDeliveries(bucketErn()) == 0L);
        BOOST_TEST(call("get-object", "", {{"x-euclid-bucket-ern", bucketErn()}, {"x-euclid-key", kKey}, {"x-euclid-part-size", "1048576"}}) == 200);
    }

    BOOST_AUTO_TEST_CASE(AMessageDeliveredTwiceIsStoredOnce) {
        deliver();
        const auto first = repository().findObjectByBucketAndKey(bucketErn(), kKey);
        std::ignore = announced();

        deliver();

        BOOST_TEST(repository().findObjectByBucketAndKey(bucketErn(), kKey)->internalName == first->internalName);
        BOOST_TEST(repository().findBucketByErn(bucketErn())->objects == 1);
        BOOST_TEST(announced() == 0L);
    }

    // What ends the loop of a bucket and a topic subscribed to each other: the topic finds its own
    // name in what comes back to it.
    BOOST_AUTO_TEST_CASE(TheTopicsAMessageCameThroughTravelWithTheNotification) {
        Euclid::Database::Entity::ESM::Subscription back;
        back.ern = "back";
        back.sourceErn = bucketErn();
        back.type = "SNS";
        back.targetErn = kTopic;
        std::ignore = repository().upsertSubscription(back);

        deliver();

        const auto events = EventBus::instance().ClaimEvents(kDeliveries, 10, std::chrono::seconds(30));
        BOOST_TEST_REQUIRE(events.size() == 1U);
        BOOST_TEST(std::string(events[0].payload.at("systemAttributes").at("euclid.topics").at("value").as_string()) == kTopic);
    }

    BOOST_AUTO_TEST_CASE(ARenamedBucketKeepsReceiving) {
        Euclid::Database::Entity::ENS::Subscription subscription;
        subscription.ern = "sub-1";
        subscription.sourceErn = kTopic;
        subscription.type = "ESM";
        subscription.targetErn = bucketErn();
        const auto ens = Euclid::Database::RepositoryFactory::instance().ensRepository();
        std::ignore = ens->upsertSubscription(subscription);

        BOOST_TEST_REQUIRE(call("rename-bucket", boost::json::serialize(boost::json::object{{"ern", bucketErn()}, {"newName", "renamed"}})) == 200);

        const auto renamed = Euclid::Core::createEsmBucketErn(kAccount, kNamespace, "renamed");
        BOOST_TEST_REQUIRE(ens->listSubscriptionsBySourceErn(kTopic).size() == 1U);
        BOOST_TEST(ens->listSubscriptionsBySourceErn(kTopic).front().targetErn == renamed);

        // One that was already on its way to the old name.
        deliver();
        BOOST_TEST(repository().findObjectByBucketAndKey(renamed, kKey).has_value());
    }

    BOOST_AUTO_TEST_CASE(AMessageForABucketThatIsGoneIsDropped) {
        const auto gone = Euclid::Core::createEsmBucketErn(kAccount, kNamespace, "gone");
        deliver("hello", kKey, gone);
        BOOST_TEST(EventBus::instance().PendingDeliveries(gone) == 0L);
    }

BOOST_AUTO_TEST_SUITE_END()
