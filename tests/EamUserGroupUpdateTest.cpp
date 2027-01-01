// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#define BOOST_TEST_MODULE EamUserGroupUpdateTest
#include <boost/test/unit_test.hpp>

// C++ includes
#include <chrono>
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
#include <EamServer.h>
#include <euclid/core/Configuration.h>
#include <euclid/core/JwtUtils.h>
#include <euclid/database/Database.h>
#include <euclid/database/RepositoryFactory.h>

// update-user-group changes what a group is described as and nothing else about it: who is in it and
// what it is called decide what people may do. Asked through EAM's socket.

namespace {

    namespace http = boost::beast::http;
    namespace net = boost::asio;
    using namespace Euclid;
    using boost::json::object;

    constexpr auto kJwtSecret = "test-jwt-secret-at-least-32-bytes-long-for-hs256";
    constexpr auto kAccount = "000000000000";

    std::filesystem::path socketPath() {
        static const auto dir = std::filesystem::temp_directory_path() / ("euclid-eam-group-test-" + std::to_string(std::random_device{}()));
        std::filesystem::create_directories(dir);
        return dir / "eam.sock";
    }

    struct Answer {
        unsigned status;
        object body;
    };

    Answer call(const std::string &action, const object &body, const std::string &as = "admin") {
        http::request<http::string_body> req(http::verb::post, "/", 11);
        if (!as.empty()) {
            req.set(http::field::authorization, "Bearer " + Core::JwtUtils::CreateToken(as, kJwtSecret));
            req.set("x-euclid-user-id", as);
        }
        req.set("x-euclid-target", "eam");
        req.set("x-euclid-action", action);
        req.set("x-euclid-account-id", kAccount);
        req.body() = boost::json::serialize(body);
        req.prepare_payload();

        net::io_context ioc;
        net::local::stream_protocol::socket socket(ioc);
        socket.connect(net::local::stream_protocol::endpoint(socketPath().string()));
        http::write(socket, req);
        boost::beast::flat_buffer buffer;
        http::response<http::string_body> res;
        http::read(socket, buffer, res);

        boost::system::error_code ec;
        const auto parsed = boost::json::parse(res.body(), ec);
        return {res.result_int(), !ec && parsed.is_object() ? parsed.as_object() : object{}};
    }

    Database::Entity::EAM::UserGroup stored(const std::string &name = "developers") {
        const auto group = Database::RepositoryFactory::instance().eamRepository()->findUserGroupByName(name);
        BOOST_REQUIRE(group.has_value());
        return *group;
    }

    // A running EAM with an administrator, somebody who is not one, and a group the latter is in.
    struct Server {
        Server() {
            Core::Configuration::instance().set("euclid.modules.eam.jwt-secret", std::string(kJwtSecret));
            Database::Database::instance().initializeMemory();
            static auto *server = [] {
                auto *created = new EAM::EamServer(socketPath().string(), 2);
                created->start();
                return created;
            }();
            std::ignore = server;
            Database::WireAuthorizationLookup();
            registerUser("admin", "");
            registerUser("jane", "admin");

            Database::Entity::EAM::UserGroup group;
            group.name = "developers";
            group.ern = "ern:eam:eu-central-1:000000000000:usergroup:developers";
            group.accountId = kAccount;
            group.region = "eu-central-1";
            group.description = "before";
            group.userIds = {"jane"};
            group.created = group.modified = std::chrono::system_clock::now() - std::chrono::hours(1);
            std::ignore = Database::RepositoryFactory::instance().eamRepository()->upsertUserGroup(group);
        }

        static void registerUser(const std::string &userId, const std::string &as) {
            BOOST_REQUIRE_EQUAL(call("register", {{"userId", userId}, {"password", "a-password"}, {"email", userId + "@example.com"}, {"accountId", kAccount}, {"region", "eu-central-1"}}, as).status, 201U);
        }
    };

}// namespace

BOOST_FIXTURE_TEST_CASE(OnlyTheDescriptionAndTheModifiedDateChange, Server) {
    const auto before = stored();
    const auto answer = call("update-user-group", {{"name", "developers"}, {"description", "after"}});
    BOOST_TEST_REQUIRE(answer.status == 200U);
    BOOST_TEST(answer.body.at("userGroup").at("description").as_string() == "after");
    BOOST_TEST(answer.body.at("userGroup").at("name").as_string() == "developers");

    const auto after = stored();
    BOOST_TEST(after.description == "after");
    BOOST_TEST((after.modified > before.modified));
    BOOST_TEST((after.created == before.created));
    BOOST_TEST(after.userIds == before.userIds);
    BOOST_TEST(after.ern == before.ern);
    BOOST_TEST(after.accountId == before.accountId);
    BOOST_TEST(after.region == before.region);
}

BOOST_FIXTURE_TEST_CASE(AGroupIsFoundByItsErnToo, Server) {
    BOOST_TEST(call("update-user-group", {{"name", stored().ern}, {"description", "by ern"}}).status == 200U);
    BOOST_TEST(stored().description == "by ern");
}

BOOST_FIXTURE_TEST_CASE(AnEmptyDescriptionClearsItAndAMissingOneDoesNot, Server) {
    BOOST_TEST(call("update-user-group", {{"name", "developers"}}).status == 400U);
    BOOST_TEST(call("update-user-group", {{"name", "developers"}, {"description", nullptr}}).status == 400U);
    BOOST_TEST(call("update-user-group", {{"name", "developers"}, {"description", 5}}).status == 400U);
    BOOST_TEST(call("update-user-group", {{"name", ""}, {"description", "x"}}).status == 400U);
    BOOST_TEST(stored().description == "before");

    BOOST_TEST(call("update-user-group", {{"name", "developers"}, {"description", ""}}).status == 200U);
    BOOST_TEST(stored().description.empty());
}

BOOST_FIXTURE_TEST_CASE(AGroupThatIsNotThereIsNotCreated, Server) {
    BOOST_TEST(call("update-user-group", {{"name", "nobody"}, {"description", "x"}}).status == 404U);
    const auto repo = Database::RepositoryFactory::instance().eamRepository();
    BOOST_TEST(!repo->updateUserGroupDescription("nobody", "x").has_value());
    BOOST_TEST(!repo->userGroupExists("nobody"));
}

BOOST_FIXTURE_TEST_CASE(OnlyAnAdministratorMayChangeAGroup, Server) {
    BOOST_TEST(call("update-user-group", {{"name", "developers"}, {"description", "x"}}, "jane").status == 403U);
    BOOST_TEST(call("update-user-group", {{"name", "developers"}, {"description", "x"}}, "").status == 401U);
    BOOST_TEST(stored().description == "before");
}
