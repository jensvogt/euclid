// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#define BOOST_TEST_MODULE EagRouteTest
#include <boost/test/unit_test.hpp>

// C++ includes
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <random>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

// Boost includes
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/local/stream_protocol.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http.hpp>
#include <boost/json.hpp>

// Euclid includes
#include <EagServer.h>
#include <euclid/core/Configuration.h>
#include <euclid/core/JwtUtils.h>
#include <euclid/database/Database.h>
#include <euclid/database/RepositoryFactory.h>

// eag:copy-route and eag:rename-route, driven through the module's socket against the in-memory store: the copy carries
// everything the source has and only what is named changes, the source is left alone, and the copy
// is held to the rules an update is - its path and methods may not collide, its application has to
// exist in its namespace, and it cannot be the source again under the same name. update-route,
// whose field handling copy-route now shares, is checked to still work. A rename keeps everything
// but the name and the ERN, refuses a taken name, and refuses a route an application declares.

namespace {

    namespace http = boost::beast::http;

    constexpr auto kJwtSecret = "test-jwt-secret-at-least-32-bytes-long-for-hs256";
    constexpr auto kAccount = "000000000000";
    constexpr auto kRegion = "eu-central-1";
    constexpr auto kDevelopment = "development";
    constexpr auto kIntegration = "integration";
    constexpr auto kAdmin = "route-admin";

    std::filesystem::path scratch() {
        static const auto path = std::filesystem::temp_directory_path() / ("euclid-eag-copy-test-" + std::to_string(std::random_device{}()));
        return path;
    }

    unsigned short freePort() {
        boost::asio::io_context context;
        boost::asio::ip::tcp::acceptor probe(context, boost::asio::ip::tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"), 0));
        return probe.local_endpoint().port();
    }

    Euclid::EAG::EagServer &server() {
        static Euclid::EAG::EagServer *instance = [] {
            std::filesystem::create_directories(scratch());
            // The proxy port is not what is tested; a free one keeps it from colliding with a real
            // gateway on this host.
            Euclid::Core::Configuration::instance().set<long>("euclid.modules.eag.port", freePort());
            auto *created = new Euclid::EAG::EagServer((scratch() / "eag.sock").string(), 2);
            created->start();
            return created;
        }();
        return *instance;
    }

    void application(const std::string &applicationId, const std::string &nameSpace) {
        Euclid::Database::Entity::EAP::Application app;
        app.applicationId = applicationId;
        app.runtimeName = applicationId + "-" + nameSpace;
        app.accountId = kAccount;
        app.region = kRegion;
        app.nameSpace = nameSpace;
        app.ern = "ern:eap:" + std::string(kRegion) + ":" + kAccount + ":" + nameSpace + ":application:" + applicationId;
        std::ignore = Euclid::Database::RepositoryFactory::instance().eapRepository()->upsertApplication(app);
    }

    struct Fixture {
        Fixture() {
            Euclid::Core::Configuration::instance().set<std::string>("euclid.modules.eam.jwt-secret", kJwtSecret);
            Euclid::Database::Database::instance().initializeMemory();
            std::ignore = server();

            const auto eam = Euclid::Database::RepositoryFactory::instance().eamRepository();
            Euclid::Database::Entity::EAM::User user;
            user.userId = kAdmin;
            user.email = std::string(kAdmin) + "@example.org";
            user.accountId = kAccount;
            user.region = kRegion;
            user.ern = std::string("ern:eam:") + kRegion + ":" + kAccount + ":user:" + kAdmin;
            std::ignore = eam->upsertUser(user);

            // Every route action is administrator work.
            Euclid::Database::Entity::EAM::UserGroup administrators;
            administrators.name = Euclid::Database::kEamAdministratorGroupName;
            administrators.accountId = kAccount;
            administrators.region = kRegion;
            administrators.userIds = {kAdmin};
            std::ignore = eam->upsertUserGroup(administrators);

            application("orders", kDevelopment);
            application("orders", kIntegration);
            application("billing", kDevelopment);
        }
    };

    std::pair<int, boost::json::value> call(const std::string &action, const boost::json::object &body,
                                            const std::string &nameSpace = kDevelopment) {
        http::request<http::string_body> req(http::verb::post, "/", 11);
        req.set(http::field::authorization, "Bearer " + Euclid::Core::JwtUtils::CreateToken(kAdmin, kJwtSecret));
        req.set("x-euclid-target", "eag");
        req.set("x-euclid-action", action);
        req.set("x-euclid-account-id", kAccount);
        req.set("x-euclid-namespace", nameSpace);
        req.set("x-euclid-user-id", kAdmin);
        req.body() = boost::json::serialize(body);
        req.prepare_payload();

        boost::asio::io_context ioc;
        boost::asio::local::stream_protocol::socket socket(ioc);
        socket.connect(boost::asio::local::stream_protocol::endpoint((scratch() / "eag.sock").string()));
        http::write(socket, req);
        boost::beast::flat_buffer buffer;
        http::response<http::string_body> res;
        http::read(socket, buffer, res);

        boost::system::error_code ec;
        auto parsed = boost::json::parse(res.body(), ec);
        return {static_cast<int>(res.result_int()), ec ? boost::json::value{} : std::move(parsed)};
    }

    // A source route of its own per test, so the cases do not depend on the order they run in.
    std::string source(const std::string &routeId, const std::string &path) {
        const auto [status, body] = call("create-route", {{"routeId", routeId},
                                                          {"path", path},
                                                          {"applicationId", "orders"},
                                                          {"methods", boost::json::array{"GET"}},
                                                          {"authentication", "EUCLID"},
                                                          {"timeout", 120}});
        BOOST_TEST_REQUIRE(status == 200);
        return routeId;
    }

    boost::json::value get(const std::string &routeId, const std::string &nameSpace = kDevelopment) {
        const auto [status, body] = call("get-route", {{"routeId", routeId}}, nameSpace);
        BOOST_TEST_REQUIRE(status == 200);
        return body;
    }

}// namespace

BOOST_FIXTURE_TEST_SUITE(EagRoute, Fixture)

    BOOST_AUTO_TEST_CASE(IntoAnotherNamespaceUnderTheSameName) {
        const auto id = source("orders-api", "/api/orders");

        const auto [status, copy] = call("copy-route", {{"routeId", id}, {"namespace", kIntegration}});
        BOOST_TEST_REQUIRE(status == 200);
        BOOST_TEST(copy.at("routeId").as_string() == id);
        BOOST_TEST(copy.at("namespace").as_string() == kIntegration);
        BOOST_TEST(copy.at("ern").as_string() == std::string("ern:eag:") + kRegion + ":" + kAccount + ":" + kIntegration + ":route:" + id);
        // Everything else carried over.
        BOOST_TEST(copy.at("path").as_string() == "/api/orders");
        BOOST_TEST(copy.at("applicationId").as_string() == "orders");
        BOOST_TEST(copy.at("authentication").as_string() == "EUCLID");
        BOOST_TEST(copy.at("timeout").as_int64() == 120);
        BOOST_TEST(copy.at("methods").as_array().size() == 1u);

        // Stored there, and the source still where it was.
        BOOST_TEST(get(id, kIntegration).at("namespace").as_string() == kIntegration);
        BOOST_TEST(get(id).at("namespace").as_string() == kDevelopment);
    }

    BOOST_AUTO_TEST_CASE(OnlyWhatIsNamedChanges) {
        const auto id = source("orders-v1", "/api/v1/orders");

        const auto [status, copy] = call("copy-route", {{"routeId", id}, {"newRouteId", "orders-v2"}, {"path", "/api/v2/orders"}, {"timeout", 30}});
        BOOST_TEST_REQUIRE(status == 200);
        BOOST_TEST(copy.at("routeId").as_string() == "orders-v2");
        BOOST_TEST(copy.at("path").as_string() == "/api/v2/orders");
        BOOST_TEST(copy.at("timeout").as_int64() == 30);
        BOOST_TEST(copy.at("applicationId").as_string() == "orders");
        BOOST_TEST(copy.at("authentication").as_string() == "EUCLID");
        BOOST_TEST(copy.at("namespace").as_string() == kDevelopment);

        // The source is not touched.
        const auto original = get(id);
        BOOST_TEST(original.at("path").as_string() == "/api/v1/orders");
        BOOST_TEST(original.at("timeout").as_int64() == 120);
    }

    BOOST_AUTO_TEST_CASE(OtherMethodsOnTheSamePathToAnotherApplication) {
        const auto id = source("orders-read", "/api/shared");

        const auto [status, copy] = call("copy-route", {{"routeId", id}, {"newRouteId", "orders-write"},
                                                        {"methods", boost::json::array{"POST", "PUT"}}, {"applicationId", "billing"}});
        BOOST_TEST_REQUIRE(status == 200);
        BOOST_TEST(copy.at("path").as_string() == "/api/shared");
        BOOST_TEST(copy.at("applicationId").as_string() == "billing");
        BOOST_TEST(copy.at("methods").as_array().size() == 2u);
    }

    BOOST_AUTO_TEST_CASE(TheSameRouteAgainIsRefused) {
        const auto id = source("orders-same", "/api/same");
        const auto [status, body] = call("copy-route", {{"routeId", id}});
        BOOST_TEST(status == 409);
    }

    BOOST_AUTO_TEST_CASE(ACopyThatCollidesWithItsSourceIsRefused) {
        const auto id = source("orders-collide", "/api/collide");
        BOOST_TEST(call("copy-route", {{"routeId", id}, {"newRouteId", "orders-collide-2"}}).first == 409);
        // And nothing was stored under the new name.
        BOOST_TEST(call("get-route", {{"routeId", "orders-collide-2"}}).first == 404);
    }

    BOOST_AUTO_TEST_CASE(TheApplicationHasToExistInTheCopysNamespace) {
        const auto [created, ignored] = call("create-route", {{"routeId", "billing-api"}, {"path", "/api/billing"}, {"applicationId", "billing"}});
        BOOST_TEST_REQUIRE(created == 200);
        // billing runs in development only.
        BOOST_TEST(call("copy-route", {{"routeId", "billing-api"}, {"namespace", kIntegration}}).first == 404);
        BOOST_TEST(call("get-route", {{"routeId", "billing-api"}}, kIntegration).first == 404);
    }

    BOOST_AUTO_TEST_CASE(ACopyCanStartOutOfService) {
        const auto id = source("orders-standby", "/api/standby");
        const auto [status, copy] = call("copy-route", {{"routeId", id}, {"newRouteId", "orders-standby-2"},
                                                        {"path", "/api/standby2"}, {"active", false}});
        BOOST_TEST_REQUIRE(status == 200);
        BOOST_TEST(!copy.at("active").as_bool());
        BOOST_TEST(get(id).at("active").as_bool());
    }

    BOOST_AUTO_TEST_CASE(AMissingSourceIsNotFound) {
        BOOST_TEST(call("copy-route", {{"routeId", "no-such-route"}, {"newRouteId", "x"}}).first == 404);
    }

    BOOST_AUTO_TEST_CASE(AnInvalidChangeIsRefusedAndNothingIsStored) {
        const auto id = source("orders-bad", "/api/bad");
        BOOST_TEST(call("copy-route", {{"routeId", id}, {"newRouteId", "orders-bad-2"}, {"path", "no-slash"}}).first == 400);
        BOOST_TEST(call("copy-route", {{"routeId", id}, {"newRouteId", "orders-bad-2"}, {"methods", boost::json::array{"FETCH"}}}).first == 400);
        BOOST_TEST(call("get-route", {{"routeId", "orders-bad-2"}}).first == 404);
    }

    BOOST_AUTO_TEST_CASE(UpdateRouteStillChangesOnlyWhatIsNamed) {
        const auto id = source("orders-update", "/api/update");
        const auto [status, updated] = call("update-route", {{"routeId", id}, {"path", "/api/updated"}});
        BOOST_TEST_REQUIRE(status == 200);
        BOOST_TEST(updated.at("path").as_string() == "/api/updated");
        BOOST_TEST(updated.at("timeout").as_int64() == 120);
        BOOST_TEST(updated.at("authentication").as_string() == "EUCLID");
        BOOST_TEST(call("update-route", {{"routeId", id}, {"applicationId", "no-such-app"}}).first == 404);
    }

    // ── rename-route ─────────────────────────────────────────────────────────

    BOOST_AUTO_TEST_CASE(ARenameKeepsEverythingButTheName) {
        const auto id = source("rename-me", "/api/rename");
        const auto before = get(id);

        const auto [status, renamed] = call("rename-route", {{"routeId", id}, {"newRouteId", "renamed"}});
        BOOST_TEST_REQUIRE(status == 200);
        BOOST_TEST(renamed.at("routeId").as_string() == "renamed");
        BOOST_TEST(renamed.at("ern").as_string() == std::string("ern:eag:") + kRegion + ":" + kAccount + ":" + kDevelopment + ":route:renamed");
        for (const auto *field: {"path", "applicationId", "authentication", "namespace", "type"}) {
            BOOST_TEST_CONTEXT(field) { BOOST_TEST(renamed.at(field) == before.at(field)); }
        }
        BOOST_TEST(renamed.at("timeout") == before.at("timeout"));
        BOOST_TEST(renamed.at("methods") == before.at("methods"));
        BOOST_TEST(renamed.at("active") == before.at("active"));
        BOOST_TEST(renamed.at("created") == before.at("created"));

        // Gone under the old name, there under the new one, and only once.
        BOOST_TEST(call("get-route", {{"routeId", id}}).first == 404);
        BOOST_TEST(get("renamed").at("path").as_string() == "/api/rename");
        std::size_t onPath = 0;
        // Held in a local: the loop walks an array inside the response, which has to outlive it.
        const auto [listed, routes] = call("list-routes", {});
        BOOST_TEST_REQUIRE(listed == 200);
        for (const auto &route: routes.at("routes").as_array()) {
            if (route.at("path").as_string() == "/api/rename") ++onPath;
        }
        BOOST_TEST(onPath == 1u);
    }

    BOOST_AUTO_TEST_CASE(ATakenNameIsRefusedAndNothingChanges) {
        const auto first = source("rename-first", "/api/rename-first");
        const auto second = source("rename-second", "/api/rename-second");
        BOOST_TEST(call("rename-route", {{"routeId", first}, {"newRouteId", second}}).first == 409);
        BOOST_TEST(get(first).at("path").as_string() == "/api/rename-first");
        BOOST_TEST(get(second).at("path").as_string() == "/api/rename-second");
    }

    BOOST_AUTO_TEST_CASE(ANameTakenOnlyInAnotherNamespaceIsFree) {
        const auto [created, ignored] = call("create-route", {{"routeId", "elsewhere"}, {"path", "/api/elsewhere"}, {"applicationId", "orders"}}, kIntegration);
        BOOST_TEST_REQUIRE(created == 200);
        const auto id = source("rename-ns", "/api/rename-ns");
        BOOST_TEST(call("rename-route", {{"routeId", id}, {"newRouteId", "elsewhere"}}).first == 200);
        BOOST_TEST(get("elsewhere").at("path").as_string() == "/api/rename-ns");
        BOOST_TEST(get("elsewhere", kIntegration).at("path").as_string() == "/api/elsewhere");
    }

    BOOST_AUTO_TEST_CASE(TheSameNameOrNoNameIsRefused) {
        const auto id = source("rename-same", "/api/rename-same");
        BOOST_TEST(call("rename-route", {{"routeId", id}, {"newRouteId", id}}).first == 400);
        BOOST_TEST(call("rename-route", {{"routeId", id}}).first == 400);
    }

    BOOST_AUTO_TEST_CASE(RenamingAMissingRouteIsNotFound) {
        BOOST_TEST(call("rename-route", {{"routeId", "no-such-route"}, {"newRouteId", "whatever"}}).first == 404);
    }

    BOOST_AUTO_TEST_CASE(ARouteAnApplicationDeclaresIsRenamedThereNotHere) {
        const auto id = source("declared-route", "/api/declared");
        const auto eap = Euclid::Database::RepositoryFactory::instance().eapRepository();
        auto owner = eap->findApplicationByApplicationId(kAccount, kDevelopment, "orders");
        BOOST_TEST_REQUIRE(owner.has_value());
        owner->infrastructure.push_back(get(id).at("ern").as_string().c_str());
        std::ignore = eap->upsertApplication(*owner);

        const auto [status, body] = call("rename-route", {{"routeId", id}, {"newRouteId", "declared-renamed"}});
        BOOST_TEST(status == 409);
        BOOST_TEST(std::string(body.at("error").as_string()).find("orders") != std::string::npos);
        BOOST_TEST(get(id).at("routeId").as_string() == id);
        BOOST_TEST(call("get-route", {{"routeId", "declared-renamed"}}).first == 404);
    }

    // get-route-count counts what list-routes lists, with the same filter, in the caller's
    // namespace only.
    BOOST_AUTO_TEST_CASE(TheCountIsOfTheRoutesListRoutesWouldList) {
        source("shop-orders", "/api/shop/orders");
        source("shop-invoices", "/api/shop/invoices");
        source("admin-api", "/api/admin");
        // The same name in another namespace, which neither the list nor the count may reach into.
        BOOST_TEST_REQUIRE(call("copy-route", {{"routeId", "admin-api"}, {"namespace", kIntegration}}).first == 200);

        const auto [all, everything] = call("get-route-count", {});
        BOOST_TEST_REQUIRE(all == 200);
        BOOST_TEST(everything.at("count").as_int64() == 3);
        // No filter, so none echoed back.
        BOOST_TEST(!everything.as_object().contains("prefix"));
        const auto [listed, routes] = call("list-routes", {});
        BOOST_TEST_REQUIRE(listed == 200);
        BOOST_TEST(routes.at("routes").as_array().size() == 3u);

        const auto [byPrefix, shop] = call("get-route-count", {{"prefix", "shop-"}});
        BOOST_TEST_REQUIRE(byPrefix == 200);
        BOOST_TEST(shop.at("count").as_int64() == 2);
        BOOST_TEST(shop.at("prefix").as_string() == "shop-");
        BOOST_TEST(shop.at("matchType").as_string() == "prefix");

        const auto [byRegex, ending] = call("get-route-count", {{"prefix", "(orders|api)$"}, {"matchType", "regex"}});
        BOOST_TEST_REQUIRE(byRegex == 200);
        BOOST_TEST(ending.at("count").as_int64() == 2);
        BOOST_TEST(ending.at("matchType").as_string() == "regex");

        const auto [inIntegration, other] = call("get-route-count", {}, kIntegration);
        BOOST_TEST_REQUIRE(inIntegration == 200);
        BOOST_TEST(other.at("count").as_int64() == 1);
    }

    BOOST_AUTO_TEST_CASE(NothingMatchingIsAZeroCountAndABadPatternIsRefused) {
        source("count-only", "/api/count-only");
        const auto [status, body] = call("get-route-count", {{"prefix", "no-such-"}});
        BOOST_TEST_REQUIRE(status == 200);
        BOOST_TEST(body.at("count").as_int64() == 0);

        // A 400 for the caller's pattern, rather than a 500 from the store.
        BOOST_TEST(call("get-route-count", {{"prefix", "(unclosed"}, {"matchType", "regex"}}).first == 400);
        BOOST_TEST(call("get-route-count", {{"prefix", "x"}, {"matchType", "sideways"}}).first == 400);
    }

    // ── allowed sources ────────────────────────────────────────────────────

    BOOST_AUTO_TEST_CASE(ARouteOpenToAnywhereHasAnEmptyList) {
        source("open-route", "/api/open");
        const auto route = get("open-route");
        BOOST_TEST_REQUIRE(route.as_object().contains("allowedSources"));
        BOOST_TEST(route.at("allowedSources").as_array().empty());
    }

    BOOST_AUTO_TEST_CASE(TheAllowedSourcesAreStoredCanonicalAndReplacedWhole) {
        const auto [status, created] = call("create-route", {{"routeId", "fenced"},
                                                             {"path", "/api/fenced"},
                                                             {"applicationId", "orders"},
                                                             {"allowedSources", boost::json::array{"10.0.0.0/8", "192.168.1.7", "192.168.1.7/32", "2001:DB8::/32"}}});
        BOOST_TEST_REQUIRE(status == 200);
        BOOST_TEST(get("fenced").at("allowedSources") == (boost::json::array{"10.0.0.0/8", "192.168.1.7/32", "2001:db8::/32"}));

        // Replaced, not merged.
        BOOST_TEST_REQUIRE(call("update-route", {{"routeId", "fenced"}, {"allowedSources", boost::json::array{"172.16.0.0/12"}}}).first == 200);
        BOOST_TEST(get("fenced").at("allowedSources") == (boost::json::array{"172.16.0.0/12"}));

        // An update that does not name it leaves it alone; a copy carries it.
        BOOST_TEST_REQUIRE(call("update-route", {{"routeId", "fenced"}, {"timeout", 30}}).first == 200);
        BOOST_TEST(get("fenced").at("allowedSources") == (boost::json::array{"172.16.0.0/12"}));
        BOOST_TEST_REQUIRE(call("copy-route", {{"routeId", "fenced"}, {"newRouteId", "fenced-copy"}, {"path", "/api/fenced-copy"}}).first == 200);
        BOOST_TEST(get("fenced-copy").at("allowedSources") == (boost::json::array{"172.16.0.0/12"}));

        // An empty list opens it again.
        BOOST_TEST_REQUIRE(call("update-route", {{"routeId", "fenced"}, {"allowedSources", boost::json::array{}}}).first == 200);
        BOOST_TEST(get("fenced").at("allowedSources").as_array().empty());
    }

    BOOST_AUTO_TEST_CASE(AnUnreadableSourceIsRefusedAndNothingChanges) {
        const auto base = boost::json::object{{"routeId", "bad-fence"}, {"path", "/api/bad-fence"}, {"applicationId", "orders"}};
        for (const auto &bad: {boost::json::value(boost::json::array{"10.0.0.1/8"}), boost::json::value(boost::json::array{"example.com"}),
                               boost::json::value(boost::json::array{42}), boost::json::value("10.0.0.0/8")}) {
            auto request = base;
            request["allowedSources"] = bad;
            BOOST_TEST(call("create-route", request).first == 400, boost::json::serialize(bad));
        }
        BOOST_TEST(call("get-route", {{"routeId", "bad-fence"}}).first == 404);

        source("fence-later", "/api/fence-later");
        BOOST_TEST(call("update-route", {{"routeId", "fence-later"}, {"allowedSources", boost::json::array{"10.0.0.0/33"}}}).first == 400);
        BOOST_TEST(get("fence-later").at("allowedSources").as_array().empty());
    }

    BOOST_AUTO_TEST_CASE(ListAllowedSourcesShowsTheListAndWhetherItRestricts) {
        source("listed-open", "/api/listed-open");
        const auto [openStatus, open] = call("list-allowed-sources", {{"routeId", "listed-open"}});
        BOOST_TEST_REQUIRE(openStatus == 200);
        BOOST_TEST(open.at("routeId").as_string() == "listed-open");
        BOOST_TEST(open.at("allowedSources").as_array().empty());
        BOOST_TEST(open.at("count").to_number<std::int64_t>() == 0);
        BOOST_TEST(!open.at("restricted").as_bool());

        BOOST_TEST_REQUIRE(call("update-route", {{"routeId", "listed-open"}, {"allowedSources", boost::json::array{"192.168.178.0/24", "FD00::/8"}}}).first == 200);
        const auto [status, fenced] = call("list-allowed-sources", {{"routeId", "listed-open"}});
        BOOST_TEST_REQUIRE(status == 200);
        BOOST_TEST(fenced.at("allowedSources") == (boost::json::array{"192.168.178.0/24", "fd00::/8"}));
        BOOST_TEST(fenced.at("count").to_number<std::int64_t>() == 2);
        BOOST_TEST(fenced.at("restricted").as_bool());

        BOOST_TEST(call("list-allowed-sources", {{"routeId", "no-such-route"}}).first == 404);
        BOOST_TEST(call("list-allowed-sources", {}).first == 400);
        // Namespaced like get-route: the route is not visible from integration.
        BOOST_TEST(call("list-allowed-sources", {{"routeId", "listed-open"}}, kIntegration).first == 404);
    }

    BOOST_AUTO_TEST_CASE(AddingKeepsWhatIsListedAndIgnoresWhatIsThere) {
        source("added-to", "/api/added-to");
        const auto [status, first] = call("add-allowed-source", {{"routeId", "added-to"}, {"sources", boost::json::array{"192.168.178.0/24"}}});
        BOOST_TEST_REQUIRE(status == 200);
        BOOST_TEST(first.at("restricted").as_bool());
        BOOST_TEST(first.at("added") == (boost::json::array{"192.168.178.0/24"}));

        // Already there in another spelling, plus one new: only the new one is added.
        const auto [again, second] = call("add-allowed-source", {{"routeId", "added-to"}, {"sources", boost::json::array{"192.168.178.0/24", "FD00::/8"}}});
        BOOST_TEST_REQUIRE(again == 200);
        BOOST_TEST(second.at("added") == (boost::json::array{"fd00::/8"}));
        BOOST_TEST(get("added-to").at("allowedSources") == (boost::json::array{"192.168.178.0/24", "fd00::/8"}));

        // Nothing is half-applied: one bad entry refuses the lot.
        BOOST_TEST(call("add-allowed-source", {{"routeId", "added-to"}, {"sources", boost::json::array{"10.0.0.0/8", "10.0.0.1/8"}}}).first == 400);
        BOOST_TEST(get("added-to").at("allowedSources").as_array().size() == 2);
        BOOST_TEST(call("add-allowed-source", {{"routeId", "added-to"}, {"sources", boost::json::array{}}}).first == 400);
        BOOST_TEST(call("add-allowed-source", {{"routeId", "added-to"}}).first == 400);
        BOOST_TEST(call("add-allowed-source", {{"routeId", "no-such-route"}, {"sources", boost::json::array{"10.0.0.0/8"}}}).first == 404);
    }

    BOOST_AUTO_TEST_CASE(RemovingIsAllOrNothingAndTheLastNeedsOpen) {
        source("removed-from", "/api/removed-from");
        BOOST_TEST_REQUIRE(call("update-route", {{"routeId", "removed-from"},
                                                 {"allowedSources", boost::json::array{"10.0.0.0/8", "192.168.1.7", "fd00::/8"}}}).first == 200);

        // 10.0.0.5 is inside 10.0.0.0/8 but is not an entry: nothing is removed, not even fd00::/8.
        BOOST_TEST(call("remove-allowed-source", {{"routeId", "removed-from"}, {"sources", boost::json::array{"fd00::/8", "10.0.0.5"}}}).first == 404);
        BOOST_TEST(get("removed-from").at("allowedSources").as_array().size() == 3);

        // Any spelling of a listed entry removes it.
        const auto [status, body] = call("remove-allowed-source", {{"routeId", "removed-from"}, {"sources", boost::json::array{"192.168.1.7/32", "FD00::/8"}}});
        BOOST_TEST_REQUIRE(status == 200);
        BOOST_TEST(body.at("allowedSources") == (boost::json::array{"10.0.0.0/8"}));
        BOOST_TEST(body.at("removed") == (boost::json::array{"192.168.1.7/32", "fd00::/8"}));

        // The last one would open the route: refused unless asked for.
        BOOST_TEST(call("remove-allowed-source", {{"routeId", "removed-from"}, {"sources", boost::json::array{"10.0.0.0/8"}}}).first == 409);
        BOOST_TEST(get("removed-from").at("allowedSources") == (boost::json::array{"10.0.0.0/8"}));
        const auto [opened, open] = call("remove-allowed-source", {{"routeId", "removed-from"}, {"sources", boost::json::array{"10.0.0.0/8"}}, {"open", true}});
        BOOST_TEST_REQUIRE(opened == 200);
        BOOST_TEST(!open.at("restricted").as_bool());
        BOOST_TEST(get("removed-from").at("allowedSources").as_array().empty());
    }

BOOST_AUTO_TEST_SUITE_END()
