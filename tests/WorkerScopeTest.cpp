// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#define BOOST_TEST_MODULE WorkerScopeTest
#include <boost/test/unit_test.hpp>

// C++ includes
#include <chrono>
#include <filesystem>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <vector>

// Boost includes
#include <boost/asio/local/stream_protocol.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/json.hpp>

// Euclid includes
#include <EapServer.h>
#include <euclid/core/Configuration.h>
#include <euclid/core/ErnUtils.h>
#include <euclid/core/JwtUtils.h>
#include <euclid/database/Database.h>
#include <euclid/database/RepositoryFactory.h>
#include <euclid/database/entity/eap/ApplicationIdentity.h>
#include <euclid/database/entity/eap/JobRun.h>
#include <euclid/database/entity/eap/Node.h>

// A worker is its region, account and namespace as well as its name. Two of them that share a name -
// two accounts' "worker-1", or one host's worker for dev and its worker for prod - used to be one:
// each renewed the other's leases, was handed the other's instances to run, and could ask for the
// credentials that go with them. These drive EAP the way workers and operators do.

namespace {

    namespace http = boost::beast::http;
    using namespace std::chrono_literals;
    using Euclid::Database::RepositoryFactory;
    using Euclid::Database::Entity::EAP::Application;
    using Euclid::Database::Entity::EAP::Node;
    using Euclid::Database::Entity::EAP::NodeId;

    constexpr auto kJwtSecret = "test-jwt-secret-at-least-32-bytes-long-for-hs256";
    constexpr auto kRegion = "eu-central-1";
    constexpr auto kAccount = "000000000000";
    constexpr auto kOtherAccount = "111111111111";
    constexpr auto kName = "worker-1";

    std::filesystem::path scratch() {
        static const auto path = std::filesystem::temp_directory_path() / ("euclid-worker-scope-" + std::to_string(std::random_device{}()));
        return path;
    }

    void startServer() {
        static const auto *instance = [] {
            std::filesystem::create_directories(scratch());
            auto *created = new Euclid::EAP::EapServer((scratch() / "eap.sock").string(), 2);
            created->start();
            return created;
        }();
        std::ignore = instance;
    }

    struct Answer {
        int status{};
        boost::json::object body;
    };

    // Who is asking, and where they are working.
    struct Session {
        std::string userId;
        std::string accountId = kAccount;
        std::string nameSpace{};
    };

    Answer call(const Session &session, const std::string &action, const boost::json::object &body) {
        http::request<http::string_body> req(http::verb::post, "/", 11);
        req.set(http::field::authorization, "Bearer " + Euclid::Core::JwtUtils::CreateToken(session.userId, kJwtSecret));
        req.set("x-euclid-target", "eap");
        req.set("x-euclid-action", action);
        req.set("x-euclid-region", kRegion);
        req.set("x-euclid-account-id", session.accountId);
        if (!session.nameSpace.empty()) req.set("x-euclid-namespace", session.nameSpace);
        req.body() = boost::json::serialize(body);
        req.prepare_payload();

        boost::asio::io_context ioc;
        boost::asio::local::stream_protocol::socket socket(ioc);
        socket.connect(boost::asio::local::stream_protocol::endpoint((scratch() / "eap.sock").string()));
        http::write(socket, req);
        boost::beast::flat_buffer buffer;
        http::response<http::string_body> res;
        http::read(socket, buffer, res);
        const auto parsed = res.body().empty() ? boost::json::value{} : boost::json::parse(res.body());
        return {static_cast<int>(res.result_int()), parsed.is_object() ? parsed.as_object() : boost::json::object{}};
    }

    auto eap() { return RepositoryFactory::instance().eapRepository(); }
    auto emm() { return RepositoryFactory::instance().emmRepository(); }

    // Grants are cached by user id for the life of the process, so every case makes its own users.
    std::string makeUser(const std::string &role, const std::string &accountId, const std::vector<std::string> &namespaces) {
        static int count = 0;
        const auto userId = role + "-" + std::to_string(++count);
        Euclid::Database::Entity::EAM::User user;
        user.userId = userId;
        user.email = userId + "@example.org";
        user.accountId = accountId;
        user.region = kRegion;
        user.ern = std::string("ern:eam:") + kRegion + ":" + accountId + ":user:" + userId;
        const auto eam = RepositoryFactory::instance().eamRepository();
        std::ignore = eam->upsertUser(user);

        Euclid::Database::Entity::EAM::Grant grant;
        grant.role = role;
        grant.principal = user.ern;
        grant.accountId = accountId;
        grant.namespaces = namespaces;
        grant.resources = {"*"};
        std::ignore = eam->addGrant(grant);
        return userId;
    }

    // An application with one slot, called what it runs as.
    void makeApplication(const std::string &name, const std::string &accountId, const std::string &nameSpace, const std::string &assignedTo) {
        Application application;
        application.applicationId = name;
        application.runtimeName = name;
        application.accountId = accountId;
        application.region = kRegion;
        application.nameSpace = nameSpace;
        application.userId = "app-" + name;
        application.ern = Euclid::Core::createEapApplicationErn(accountId, nameSpace, name);
        std::ignore = eap()->upsertApplication(application);

        Euclid::Database::Entity::Module module;
        module.name = name;
        Euclid::Database::Entity::ModuleInstance instance;
        instance.instanceId = name + "-1";
        instance.assignedTo = assignedTo;
        instance.leaseExpiresAt = std::chrono::system_clock::now() + 10s;
        emm()->upsertInstance(module, instance);
    }

    Euclid::Database::Entity::ModuleInstance slot(const std::string &name) {
        const auto module = emm()->findByName(name);
        BOOST_REQUIRE(module.has_value());
        BOOST_REQUIRE(module->instances.size() == 1U);
        return module->instances.front();
    }

    bool renewed(const std::string &name) { return slot(name).leaseExpiresAt > std::chrono::system_clock::now() + 20s; }

    std::string keyOf(const std::string &accountId, const std::string &nameSpace) {
        return NodeId{.region = kRegion, .accountId = accountId, .nameSpace = nameSpace, .name = kName}.key();
    }

    void registerNode(const Session &session) {
        const auto answer = call(session, "register-node", {{"node", kName}, {"cpuCount", 4}});
        BOOST_REQUIRE_MESSAGE(answer.status == 200, boost::json::serialize(answer.body));
    }

    // What a renewal hands this worker to run.
    std::set<std::string> assignedTo(const Session &session) {
        const auto answer = call(session, "renew-node", {{"node", kName}});
        BOOST_REQUIRE_MESSAGE(answer.status == 200, boost::json::serialize(answer.body));
        std::set<std::string> names;
        for (const auto &instance: answer.body.at("instances").as_array()) {
            names.emplace(instance.as_object().at("runtimeName").as_string().c_str());
        }
        return names;
    }

    using Names = std::set<std::string>;

    struct Fixture {
        Fixture() {
            auto &configuration = Euclid::Core::Configuration::instance();
            configuration.set<std::string>("euclid.modules.eam.jwt-secret", kJwtSecret);
            configuration.set<std::string>("euclid.region", kRegion);
            startServer();
            Euclid::Database::Database::instance().initializeMemory();
            Euclid::Database::WireAuthorizationLookup();

            Euclid::Database::Entity::EAM::Role role;
            role.name = "node-operator";
            role.accountId = kAccount;
            role.permissions = {"eap:list-nodes", "eap:get-node", "eap:drain-node", "eap:assign-instance"};
            std::ignore = RepositoryFactory::instance().eamRepository()->upsertRole(role);
        }
    };

    struct Cleanup {
        ~Cleanup() {
            std::error_code ec;
            std::filesystem::remove_all(scratch(), ec);
        }
    };

}// namespace

BOOST_TEST_GLOBAL_FIXTURE(Cleanup);

BOOST_FIXTURE_TEST_SUITE(Scope, Fixture)

// ── Workers that share a name ───────────────────────────────────────────────

BOOST_AUTO_TEST_CASE(TwoAccountsWorkersOfOneNameLeaveEachOtherAlone) {

    const Session mine{.userId = makeUser("node", kAccount, {"*"})};
    const Session theirs{.userId = makeUser("node", kOtherAccount, {"*"}), .accountId = kOtherAccount};
    registerNode(mine);
    registerNode(theirs);
    makeApplication("orders", kAccount, "dev", keyOf(kAccount, ""));
    makeApplication("billing", kOtherAccount, "dev", keyOf(kOtherAccount, ""));

    BOOST_CHECK(assignedTo(mine) == Names{"orders"});
    BOOST_TEST(renewed("orders"));
    BOOST_TEST(!renewed("billing"), "a worker renewed another account's lease");
    BOOST_CHECK(assignedTo(theirs) == Names{"billing"});
}

BOOST_AUTO_TEST_CASE(ADevWorkerAndAProdWorkerOfOneNameLeaveEachOtherAlone) {

    // One host, one principal, two workers: nothing but the namespace tells them apart.
    const auto userId = makeUser("node", kAccount, {"*"});
    const Session dev{.userId = userId, .nameSpace = "dev"};
    const Session prod{.userId = userId, .nameSpace = "prod"};
    registerNode(dev);
    registerNode(prod);
    BOOST_TEST(eap()->listNodes(kAccount).size() == 2U);

    makeApplication("orders-dev", kAccount, "dev", keyOf(kAccount, "dev"));
    makeApplication("orders-prod", kAccount, "prod", keyOf(kAccount, "prod"));

    BOOST_CHECK(assignedTo(dev) == Names{"orders-dev"});
    BOOST_TEST(!renewed("orders-prod"), "a dev worker renewed a prod lease");
    BOOST_CHECK(assignedTo(prod) == Names{"orders-prod"});

    // Nor may it report on the other's instance, or be given what that instance signs with.
    const boost::json::object prodSlot{{"node", kName}, {"runtimeName", "orders-prod"}, {"instanceId", "orders-prod-1"}, {"pid", 4242}};
    BOOST_TEST(call(dev, "report-node-instance", prodSlot).status == 409);
    BOOST_TEST(slot("orders-prod").pid != 4242);
    BOOST_TEST(call(dev, "issue-instance-credentials", prodSlot).status == 403);
    BOOST_TEST(call(prod, "report-node-instance", prodSlot).status == 200);
    BOOST_TEST(slot("orders-prod").pid == 4242);
}

BOOST_AUTO_TEST_CASE(AStartingWorkerClosesOnlyItsOwnJobRuns) {

    const auto userId = makeUser("node", kAccount, {"*"});
    for (const auto *nameSpace: {"dev", "prod"}) {
        Euclid::Database::Entity::EAP::JobRun run;
        run.accountId = kAccount;
        run.nameSpace = nameSpace;
        run.applicationId = "export";
        run.instanceId = std::string("export-") + nameSpace;
        run.node = kName;
        run.nodeKey = keyOf(kAccount, nameSpace);
        run.startedAt = std::chrono::system_clock::now();
        run.expiresAt = run.startedAt + 1h;
        BOOST_REQUIRE(eap()->startJobRun(run));
    }

    BOOST_REQUIRE(call({.userId = userId, .nameSpace = "dev"}, "register-node", {{"node", kName}, {"starting", true}}).status == 200);

    BOOST_TEST(eap()->listJobRuns(kAccount, "dev", "export", 0, 0).at(0).state == "LOST");
    BOOST_TEST(eap()->listJobRuns(kAccount, "prod", "export", 0, 0).at(0).state == "RUNNING");
}

BOOST_AUTO_TEST_CASE(AWorkerCannotServeANamespaceItWasNotGranted) {

    const auto userId = makeUser("node", kAccount, {"dev"});
    BOOST_TEST(call({.userId = userId, .nameSpace = "dev"}, "register-node", {{"node", kName}}).status == 200);
    BOOST_TEST(call({.userId = userId, .nameSpace = "prod"}, "register-node", {{"node", kName}}).status == 403);
    // Nor by naming none, which would serve every namespace.
    BOOST_TEST(call({.userId = userId}, "register-node", {{"node", kName}}).status == 403);
}

// ── What a node may be given ────────────────────────────────────────────────

BOOST_AUTO_TEST_CASE(ANodeServesItsOwnRegionAccountAndNamespace) {

    Application application;
    application.accountId = kAccount;
    application.region = kRegion;
    application.nameSpace = "dev";

    const auto node = [](const std::string &region, const std::string &accountId, const std::string &nameSpace) {
        Node made;
        made.name = kName;
        made.region = region;
        made.accountId = accountId;
        made.nameSpace = nameSpace;
        return made;
    };
    using Euclid::Database::Entity::EAP::ServesApplication;
    BOOST_TEST(ServesApplication(node(kRegion, kAccount, "dev"), application));
    BOOST_TEST(ServesApplication(node(kRegion, kAccount, ""), application));
    BOOST_TEST(!ServesApplication(node(kRegion, kAccount, "prod"), application));
    BOOST_TEST(!ServesApplication(node(kRegion, kOtherAccount, "dev"), application));
    BOOST_TEST(!ServesApplication(node("us-east-1", kAccount, "dev"), application));

    // An application's record carries its creator's home region, which is not where it runs.
    application.region = "us-east-1";
    BOOST_TEST(ServesApplication(node(kRegion, kAccount, "dev"), application));

    // Where the installation names no region, the record is what there is to go by.
    Euclid::Core::Configuration::instance().set<std::string>("euclid.region", "");
    BOOST_TEST(!ServesApplication(node(kRegion, kAccount, "dev"), application));
    BOOST_TEST(ServesApplication(node("us-east-1", kAccount, "dev"), application));

    // One at the account root is no namespace's worker's.
    application.nameSpace = "";
    BOOST_TEST(!ServesApplication(node("us-east-1", kAccount, "dev"), application));
    BOOST_TEST(ServesApplication(node("us-east-1", kAccount, ""), application));
}

BOOST_AUTO_TEST_CASE(AnInstanceIsNotAssignedOutsideItsNamespace) {

    registerNode({.userId = makeUser("node", kAccount, {"*"}), .nameSpace = "dev"});
    makeApplication("orders-dev", kAccount, "dev", "");
    makeApplication("orders-prod", kAccount, "prod", "");

    const Session operatorSession{.userId = makeUser("node-operator", kAccount, {"*"}), .nameSpace = "dev"};
    BOOST_TEST(call(operatorSession, "assign-instance", {{"node", kName}, {"runtimeName", "orders-prod"}, {"instanceId", "orders-prod-1"}}).status == 409);
    BOOST_TEST(slot("orders-prod").assignedTo.empty());
    BOOST_TEST(call(operatorSession, "assign-instance", {{"node", kName}, {"runtimeName", "orders-dev"}, {"instanceId", "orders-dev-1"}}).status == 200);
    BOOST_TEST(slot("orders-dev").assignedTo == keyOf(kAccount, "dev"));
}

// ── Operators ───────────────────────────────────────────────────────────────

BOOST_AUTO_TEST_CASE(DrainingANameDrainsTheOneInTheSessionsNamespace) {

    const auto worker = makeUser("node", kAccount, {"*"});
    registerNode({.userId = worker, .nameSpace = "dev"});
    registerNode({.userId = worker, .nameSpace = "prod"});
    const auto drained = [](const std::string &nameSpace) {
        return eap()->findNode({.region = kRegion, .accountId = kAccount, .nameSpace = nameSpace, .name = kName})->drained;
    };

    const auto everywhere = makeUser("node-operator", kAccount, {"*"});
    BOOST_TEST(call({.userId = everywhere, .nameSpace = "dev"}, "drain-node", {{"node", kName}}).status == 200);
    BOOST_TEST(drained("dev"));
    BOOST_TEST(!drained("prod"));

    // From the account root the name is two nodes, and the id says which.
    BOOST_TEST(call({.userId = everywhere}, "drain-node", {{"node", kName}}).status == 409);
    BOOST_TEST(!drained("prod"));
    BOOST_TEST(call({.userId = everywhere}, "drain-node", {{"node", keyOf(kAccount, "prod")}}).status == 200);
    BOOST_TEST(drained("prod"));
}

BOOST_AUTO_TEST_CASE(AnOperatorOfDevCannotTouchProdsNode) {

    registerNode({.userId = makeUser("node", kAccount, {"*"}), .nameSpace = "prod"});

    const Session dev{.userId = makeUser("node-operator", kAccount, {"dev"}), .nameSpace = "dev"};
    BOOST_TEST(call(dev, "drain-node", {{"node", kName}}).status == 404);
    BOOST_TEST(call(dev, "drain-node", {{"node", keyOf(kAccount, "prod")}}).status == 404);
    BOOST_TEST(!eap()->listNodes(kAccount).at(0).drained);

    // Somebody granted both finds it from wherever they are working, as before.
    BOOST_TEST(call({.userId = makeUser("node-operator", kAccount, {"*"}), .nameSpace = "dev"}, "drain-node", {{"node", kName}}).status == 200);
    BOOST_TEST(eap()->listNodes(kAccount).at(0).drained);
}

// ── Through an upgrade ──────────────────────────────────────────────────────

BOOST_AUTO_TEST_CASE(ANodeFromBeforeScopesKeepsWhatItIsRunning) {

    // The registration and the slots as a manager without scopes left them: a name and nothing else.
    const auto userId = makeUser("node", kAccount, {"*"});
    Node before;
    before.name = kName;
    before.accountId = kAccount;
    before.principal = userId;
    before.drained = true;
    BOOST_TEST(before.key() == kName);
    std::ignore = eap()->upsertNode(before);
    makeApplication("orders-dev", kAccount, "dev", kName);
    makeApplication("orders-prod", kAccount, "prod", kName);
    makeApplication("billing", kOtherAccount, "dev", kName);

    // Its worker's next renewal, not a restart.
    BOOST_CHECK(assignedTo({.userId = userId}) == (Names{"orders-dev", "orders-prod"}));

    const auto nodes = eap()->listNodes(kAccount);
    BOOST_REQUIRE(nodes.size() == 1U);
    BOOST_TEST(nodes.front().key() == keyOf(kAccount, ""));
    BOOST_TEST(nodes.front().drained, "the drain was lost");
    BOOST_TEST(slot("orders-dev").assignedTo == keyOf(kAccount, ""));
    // Another account's slot of that name is not this worker's, though it was handed to it before.
    BOOST_TEST(slot("billing").assignedTo == kName);
    BOOST_TEST(!renewed("billing"));
}

BOOST_AUTO_TEST_CASE(ANodeFromBeforeScopesIsNotAnotherPrincipalsToTake) {

    Node before;
    before.name = kName;
    before.accountId = kAccount;
    before.principal = "somebody-else";
    std::ignore = eap()->upsertNode(before);
    makeApplication("orders", kAccount, "dev", kName);

    const Session session{.userId = makeUser("node", kAccount, {"*"})};
    BOOST_TEST(call(session, "renew-node", {{"node", kName}}).status == 404);
    BOOST_TEST(slot("orders").assignedTo == kName);

    // Nor may it take the name while the worker it belongs to has yet to call.
    BOOST_TEST(call(session, "register-node", {{"node", kName}}).status == 409);
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_CASE(AKeyShowsItsName) {
    BOOST_TEST(NodeId::NameOf(keyOf(kAccount, "dev")) == kName);
    BOOST_TEST(NodeId::NameOf(kName) == kName);
    BOOST_TEST(NodeId::NameOf("eu-central-1/000000000000/*/rack/3") == "rack/3");
    BOOST_TEST(keyOf(kAccount, "") == "eu-central-1/000000000000/*/worker-1");
}
