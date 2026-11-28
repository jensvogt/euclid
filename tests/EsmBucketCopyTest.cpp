// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#define BOOST_TEST_MODULE EsmBucketCopyTest
#include <boost/test/unit_test.hpp>

// C++ includes
#include <chrono>
#include <filesystem>
#include <map>
#include <random>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

// Boost includes
#include <boost/asio/io_context.hpp>
#include <boost/asio/local/stream_protocol.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/json.hpp>

// Euclid includes
#include <EsmServer.h>
#include <euclid/core/Configuration.h>
#include <euclid/core/DirUtils.h>
#include <euclid/core/ErnUtils.h>
#include <euclid/core/JwtUtils.h>
#include <euclid/database/Database.h>
#include <euclid/database/RepositoryFactory.h>
#include <euclid/database/entity/eap/InfrastructureApply.h>

// esm:copy-bucket and esm:rename-bucket, driven through ESM's socket against the in-memory store
// and a scratch data directory.
//
// A copy: the new bucket is configured like the source, every current object arrives sharing its
// file with the original through a hard link, the copy outlives the source's objects, archived
// objects are left out, and a copy whose worker stopped is carried on from its cursor by the sweep.
//
// A rename: besides what ESM holds, the applications, grants and upload routes that name the
// bucket follow it - an application without being restarted - and a bucket an application
// declares is refused.

namespace {

    namespace http = boost::beast::http;

    constexpr auto kJwtSecret = "test-jwt-secret-at-least-32-bytes-long-for-hs256";
    constexpr auto kAccount = "000000000000";
    constexpr auto kRegion = "eu-central-1";
    constexpr auto kNamespace = "development";

    std::filesystem::path scratch() {
        static const auto path = std::filesystem::temp_directory_path() / ("euclid-bucket-copy-test-" + std::to_string(std::random_device{}()));
        return path;
    }

    std::filesystem::path dataDir() { return scratch() / "esm"; }

    std::string bucketErn(const std::string &name) { return Euclid::Core::createEsmBucketErn(kAccount, kNamespace, name); }

    Euclid::ESM::EsmServer &server() {
        static Euclid::ESM::EsmServer *instance = [] {
            std::filesystem::create_directories(dataDir());
            // The sweep that resumes stopped copies, every second rather than every thirty.
            Euclid::Core::Configuration::instance().set<long>("euclid.modules.esm.purge-sweep-period", 1);
            Euclid::Core::Configuration::instance().set<long>("euclid.modules.esm.purge-claim-stale-seconds", 5);
            auto *created = new Euclid::ESM::EsmServer((scratch() / "esm.sock").string(), 2);
            created->start();
            return created;
        }();
        return *instance;
    }

    auto repo() { return Euclid::Database::RepositoryFactory::instance().esmRepository(); }

    void bucket(const std::string &name, const std::map<std::string, std::string> &tags = {}) {
        Euclid::Database::Entity::ESM::Bucket b;
        b.name = name;
        b.ern = bucketErn(name);
        b.accountId = kAccount;
        b.nameSpace = kNamespace;
        b.region = kRegion;
        b.tags = tags;
        std::ignore = repo()->upsertBucket(b);
    }

    struct Fixture {
        Fixture() {
            auto &configuration = Euclid::Core::Configuration::instance();
            configuration.set<std::string>("euclid.modules.eam.jwt-secret", kJwtSecret);
            configuration.set<std::string>("euclid.modules.esm.data-dir", dataDir().string());
            configuration.set<std::string>("euclid.modules.esm.archive-dir", (scratch() / "esm-archive").string());
            Euclid::Database::Database::instance().initializeMemory();
            std::ignore = server();

            Euclid::Database::Entity::EAM::User admin;
            admin.userId = "admin";
            admin.email = "admin@example.org";
            admin.accountId = kAccount;
            admin.region = kRegion;
            admin.ern = std::string("ern:eam:") + kRegion + ":" + kAccount + ":user:admin";
            std::ignore = Euclid::Database::RepositoryFactory::instance().eamRepository()->upsertUser(admin);
        }
    };

    http::response<http::string_body> send(const std::string &action, const std::string &body, const std::map<std::string, std::string> &headers = {}) {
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
        return res;
    }

    std::pair<int, boost::json::object> ask(const std::string &action, const boost::json::object &body) {
        const auto res = send(action, boost::json::serialize(body));
        boost::system::error_code ec;
        const auto parsed = boost::json::parse(res.body(), ec);
        return {static_cast<int>(res.result_int()), !ec && parsed.is_object() ? parsed.as_object() : boost::json::object{}};
    }

    void put(const std::string &bucketName, const std::string &key, const std::string &data) {
        const auto res = send("put-object", data, {{"x-euclid-bucket-ern", bucketErn(bucketName)}, {"x-euclid-key", key}});
        BOOST_TEST_REQUIRE(res.result_int() == 200u);
    }

    // An object's content as get-object serves it; fails the test when it cannot be read.
    std::string content(const std::string &bucketName, const std::string &key) {
        const auto res = send("get-object", "", {{"x-euclid-bucket-ern", bucketErn(bucketName)}, {"x-euclid-key", key}, {"x-euclid-part-size", "1048576"}});
        BOOST_TEST_REQUIRE(res.result_int() == 200u);
        return res.body();
    }

    Euclid::Database::Entity::ESM::Object stored(const std::string &bucketName, const std::string &key) {
        const auto object = repo()->findObjectByBucketAndKey(bucketErn(bucketName), key);
        BOOST_TEST_REQUIRE(object.has_value());
        return *object;
    }

    std::filesystem::path fileOf(const Euclid::Database::Entity::ESM::Object &object) {
        const auto root = object.internalDir.empty() ? dataDir() : dataDir() / object.internalDir;
        return Euclid::Core::DirUtils::FindFilePath(root, object.internalName);
    }

    // Polls get-copy-job until the copy is no longer running.
    boost::json::object waitForCopy(const std::string &jobId) {
        for (int i = 0; i < 200; ++i) {
            const auto [status, job] = ask("get-copy-job", {{"jobId", jobId}});
            BOOST_TEST_REQUIRE(status == 200);
            if (job.at("state").as_string() != "RUNNING") return job;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        BOOST_FAIL("copy did not finish within 10 seconds, jobId: " + jobId);
        return {};
    }

    std::vector<std::string> keysOf(const std::string &bucketName) {
        std::vector<std::string> keys;
        for (const auto &object: repo()->listObjectsAfter(bucketErn(bucketName), "", 1000)) keys.push_back(object.key);
        return keys;
    }

}// namespace

BOOST_FIXTURE_TEST_SUITE(EsmBucketCopy, Fixture)

    // ── copy-bucket ──────────────────────────────────────────────────────────

    BOOST_AUTO_TEST_CASE(TheCopyIsConfiguredLikeTheSourceAndHoldsItsObjects) {
        bucket("source-a", {{"team", "pim"}, {Euclid::Database::Entity::EAP::Infrastructure::kOwnerTag, "orders"}});
        BOOST_TEST_REQUIRE(ask("set-bucket-versioning", {{"ern", bucketErn("source-a")}, {"enabled", true}}).first == 200);
        put("source-a", "a.txt", "first");
        put("source-a", "dir/b.txt", "second");
        put("source-a", "dir/c.txt", "third");

        const auto [status, answer] = ask("copy-bucket", {{"ern", "source-a"}, {"newName", "copy-a"}});
        BOOST_TEST_REQUIRE(status == 202);
        BOOST_TEST(answer.at("ern").as_string() == bucketErn("copy-a"));
        const auto job = waitForCopy(std::string(answer.at("jobId").as_string()));
        BOOST_TEST(job.at("state").as_string() == "FINISHED");
        BOOST_TEST(job.at("copiedObjects").as_int64() == 3);

        const auto copy = repo()->findBucketByErn(bucketErn("copy-a"));
        BOOST_TEST_REQUIRE(copy.has_value());
        BOOST_TEST(copy->versioning);
        BOOST_TEST(copy->tags.at("team") == "pim");
        // Not declared by the source's application.
        BOOST_TEST(!copy->tags.contains(Euclid::Database::Entity::EAP::Infrastructure::kOwnerTag));
        BOOST_TEST(copy->objects == 3);
        BOOST_TEST(copy->size == 16);

        BOOST_TEST(keysOf("copy-a") == (std::vector<std::string>{"a.txt", "dir/b.txt", "dir/c.txt"}));
        BOOST_TEST(content("copy-a", "dir/b.txt") == "second");
        // Its own object, with its own version, under its own ERN.
        BOOST_TEST(stored("copy-a", "a.txt").ern != stored("source-a", "a.txt").ern);
        BOOST_TEST(!stored("copy-a", "a.txt").versionId.empty());
    }

    BOOST_AUTO_TEST_CASE(ObjectsShareTheirFileAndOutliveTheSource) {
        bucket("source-b");
        put("source-b", "report.csv", "a,b,c");

        const auto [status, answer] = ask("copy-bucket", {{"ern", "source-b"}, {"newName", "copy-b"}});
        BOOST_TEST_REQUIRE(status == 202);
        const auto job = waitForCopy(std::string(answer.at("jobId").as_string()));
        BOOST_TEST(job.at("linkedObjects").as_int64() == 1);

        const auto original = fileOf(stored("source-b", "report.csv"));
        const auto copied = fileOf(stored("copy-b", "report.csv"));
        BOOST_TEST(original != copied);
        BOOST_TEST(std::filesystem::equivalent(original, copied));
        BOOST_TEST(std::filesystem::hard_link_count(copied) == 2u);

        // Deleting the original removes its name, not the bytes the copy still names.
        BOOST_TEST_REQUIRE(ask("delete-object", {{"ern", stored("source-b", "report.csv").ern}}).first == 200);
        BOOST_TEST(!std::filesystem::exists(original));
        BOOST_TEST(std::filesystem::hard_link_count(copied) == 1u);
        BOOST_TEST(content("copy-b", "report.csv") == "a,b,c");
    }

    BOOST_AUTO_TEST_CASE(ArchivedObjectsAreLeftOut) {
        bucket("source-c");
        put("source-c", "keep.txt", "keep");
        put("source-c", "old.txt", "old");
        const auto [archived, why] = ask("archive-object", {{"bucketErn", bucketErn("source-c")}, {"key", "old.txt"}});
        BOOST_TEST_REQUIRE(archived == 200, boost::json::serialize(why));

        const auto [status, answer] = ask("copy-bucket", {{"ern", "source-c"}, {"newName", "copy-c"}});
        BOOST_TEST_REQUIRE(status == 202);
        const auto job = waitForCopy(std::string(answer.at("jobId").as_string()));
        BOOST_TEST(job.at("copiedObjects").as_int64() == 1);
        BOOST_TEST(job.at("skippedObjects").as_int64() == 1);
        BOOST_TEST(keysOf("copy-c") == (std::vector<std::string>{"keep.txt"}));
    }

    BOOST_AUTO_TEST_CASE(ATakenNameOrAMissingSourceIsRefused) {
        bucket("source-d");
        bucket("taken-d");
        BOOST_TEST(ask("copy-bucket", {{"ern", "source-d"}, {"newName", "taken-d"}}).first == 409);
        BOOST_TEST(ask("copy-bucket", {{"ern", "no-such-bucket"}, {"newName", "x-d"}}).first == 404);
        BOOST_TEST(ask("copy-bucket", {{"ern", "source-d"}}).first == 400);
        BOOST_TEST(ask("get-copy-job", {{"jobId", "no-such-job"}}).first == 404);
    }

    BOOST_AUTO_TEST_CASE(AStoppedCopyIsResumedFromItsCursor) {
        bucket("source-e");
        for (const auto *key: {"a", "b", "c", "d"}) put("source-e", key, key);
        bucket("copy-e");

        // A job as a worker stopped after its first page would leave it: cursor at "b", nobody
        // holding it. The sweep claims it and carries on after the cursor.
        Euclid::Database::Entity::ESM::CopyJob job;
        job.jobId = "resume-test";
        job.sourceErn = bucketErn("source-e");
        job.targetErn = bucketErn("copy-e");
        job.userId = "admin";
        job.lastKey = "b";
        job.copiedObjects = 2;
        std::ignore = repo()->upsertCopyJob(job);

        const auto finished = waitForCopy("resume-test");
        BOOST_TEST(finished.at("state").as_string() == "FINISHED");
        BOOST_TEST(finished.at("copiedObjects").as_int64() == 4);
        // Only what came after the cursor: the first page was the stopped worker's.
        BOOST_TEST(keysOf("copy-e") == (std::vector<std::string>{"c", "d"}));
    }

    // ── rename-bucket ────────────────────────────────────────────────────────

    BOOST_AUTO_TEST_CASE(ARenameRepointsApplicationsGrantsAndRoutes) {
        bucket("apps-old");
        const auto oldErn = bucketErn("apps-old");
        const auto newErn = bucketErn("apps-new");
        const auto oldObjects = Euclid::Core::createEsmObjectErn(kAccount, kNamespace, "apps-old/reports/*");
        const auto newObjects = Euclid::Core::createEsmObjectErn(kAccount, kNamespace, "apps-new/reports/*");
        const auto unrelated = bucketErn("apps-older");

        const auto &factory = Euclid::Database::RepositoryFactory::instance();
        Euclid::Database::Entity::EAP::Application application;
        application.applicationId = "orders";
        application.runtimeName = "orders";
        application.accountId = kAccount;
        application.nameSpace = kNamespace;
        application.region = kRegion;
        application.bucketErn = oldErn;
        application.resources = {oldErn, oldObjects, unrelated};
        const auto before = factory.eapRepository()->upsertApplication(application);

        Euclid::Database::Entity::EAM::Grant grant;
        grant.role = "reader";
        grant.principal = "ern:eam:" + std::string(kRegion) + ":" + kAccount + ":user:orders";
        grant.accountId = kAccount;
        grant.namespaces = {kNamespace};
        grant.resources = {oldErn, oldObjects, unrelated};
        std::ignore = factory.eamRepository()->addGrant(grant);

        Euclid::Database::Entity::EAG::Route route;
        route.routeId = "upload-reports";
        route.accountId = kAccount;
        route.nameSpace = kNamespace;
        route.path = "/upload/reports";
        route.type = Euclid::Database::Entity::EAG::RouteType::UPLOAD;
        route.upload.bucket = oldErn;
        route.ern = "ern:eag:" + std::string(kRegion) + ":" + kAccount + ":" + kNamespace + ":route:upload-reports";
        std::ignore = factory.eagRepository()->upsertRoute(route);

        const auto [status, answer] = ask("rename-bucket", {{"ern", oldErn}, {"newName", "apps-new"}});
        BOOST_TEST_REQUIRE(status == 200);
        BOOST_TEST(answer.at("applications").as_int64() == 1);
        BOOST_TEST(answer.at("grants").as_int64() == 1);
        BOOST_TEST(answer.at("routes").as_int64() == 1);

        const auto after = factory.eapRepository()->findApplicationByApplicationId(kAccount, kNamespace, "orders");
        BOOST_TEST_REQUIRE(after.has_value());
        BOOST_TEST(after->bucketErn == newErn);
        BOOST_TEST(after->resources == (std::vector<std::string>{newErn, newObjects, unrelated}));
        // Not restarted: a moved modification date is what tells the manager to restart a pool.
        BOOST_TEST((after->modified == before.modified));

        const auto grants = factory.eamRepository()->findGrantsByPrincipals({grant.principal});
        BOOST_TEST_REQUIRE(grants.size() == 1u);
        BOOST_TEST(grants.front().resources == (std::vector<std::string>{newErn, newObjects, unrelated}));

        const auto routeAfter = factory.eagRepository()->findRouteByRouteId(kAccount, kNamespace, "upload-reports");
        BOOST_TEST_REQUIRE(routeAfter.has_value());
        BOOST_TEST(routeAfter->upload.bucket == newErn);
    }

    BOOST_AUTO_TEST_CASE(ABucketAnApplicationDeclaresIsRenamedThereNotHere) {
        bucket("declared");
        Euclid::Database::Entity::EAP::Application application;
        application.applicationId = "billing";
        application.runtimeName = "billing";
        application.accountId = kAccount;
        application.nameSpace = kNamespace;
        application.region = kRegion;
        application.infrastructure = {bucketErn("declared")};
        std::ignore = Euclid::Database::RepositoryFactory::instance().eapRepository()->upsertApplication(application);

        const auto [status, answer] = ask("rename-bucket", {{"ern", bucketErn("declared")}, {"newName", "declared-2"}});
        BOOST_TEST(status == 409);
        BOOST_TEST(std::string(answer.at("error").as_string()).find("billing") != std::string::npos);
        BOOST_TEST(repo()->findBucketByErn(bucketErn("declared")).has_value());
    }

BOOST_AUTO_TEST_SUITE_END()
