// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#define BOOST_TEST_MODULE GatewayLogHubTest
#include <boost/test/unit_test.hpp>

// C++ includes
#include <deque>
#include <mutex>
#include <optional>

// Euclid includes
#include <WorkerLogStream.h>
#include <euclid/core/ApplicationLogTail.h>
#include <euclid/core/WsFrame.h>
#include <euclid/manager/GatewayLogHub.h>

using namespace Euclid;
using Core::WsFrame;

namespace {

    // A websocket connection without the socket: records what the hub would have written to it.
    struct FakePeer final : main::ILogPeer {
        std::mutex mutex;
        std::vector<boost::json::object> frames;

        void PostFrame(std::string frame) override { record(frame); }
        void PostEvent(std::string frame) override { record(frame); }

        void record(const std::string &frame) {
            std::lock_guard lock(mutex);
            frames.push_back(boost::json::parse(frame).as_object());
        }

        std::vector<boost::json::object> ofType(const std::string &type) {
            std::lock_guard lock(mutex);
            std::vector<boost::json::object> found;
            for (const auto &frame: frames) {
                if (frame.at("type").as_string() == type) found.push_back(frame);
            }
            return found;
        }
    };

    main::LogTarget remote(const std::string &instanceId, const std::string &node = "node-a") {
        return {.instanceId = instanceId, .runtimeName = "rt-orders", .node = node, .host = node + ".lan"};
    }

    Core::LogLine line(const std::string &message) {
        return {.timestamp = "2026-01-01T00:00:00.000Z", .level = "info", .stream = "stdout", .message = message};
    }

    std::string watchIdOf(FakePeer &node) {
        const auto watches = node.ofType("log-watch");
        BOOST_REQUIRE(!watches.empty());
        return std::string(watches.back().at("watch").as_string());
    }

}// namespace

BOOST_AUTO_TEST_CASE(TwoClientsOnOneInstance_OneWatch_LastUnsubscribeUnwatches) {
    Core::ApplicationLogTap tap(100, std::chrono::milliseconds(10'000), 100);
    main::GatewayLogHub hub(tap);

    auto node = std::make_shared<FakePeer>();
    hub.RegisterNode("node-a", "node-session", node);

    auto first = std::make_shared<FakePeer>();
    auto second = std::make_shared<FakePeer>();
    const auto sub1 = hub.Subscribe(first, "client-1", "logs-1", "orders", {remote("i-1")}, 10);
    const auto sub2 = hub.Subscribe(second, "client-2", "logs-1", "orders", {remote("i-1")}, 10);

    BOOST_CHECK_EQUAL(hub.WatchCount(), 1u);
    BOOST_REQUIRE_EQUAL(node->ofType("log-watch").size(), 1u);
    BOOST_CHECK_EQUAL(node->ofType("log-watch")[0].at("instanceId").as_string(), "i-1");
    BOOST_CHECK_EQUAL(node->ofType("log-watch")[0].at("runtimeName").as_string(), "rt-orders");

    // The ack names the subscription and the target, and comes first.
    BOOST_REQUIRE(!first->frames.empty());
    BOOST_CHECK_EQUAL(first->frames[0].at("type").as_string(), "logs-ack");
    BOOST_CHECK_EQUAL(first->frames[0].at("subscription").as_string(), sub1);
    BOOST_CHECK_EQUAL(first->frames[0].at("targets").as_array().at(0).at("node").as_string(), "node-a");

    BOOST_CHECK(hub.Unsubscribe("client-1", sub1));
    BOOST_CHECK(node->ofType("log-unwatch").empty());
    BOOST_CHECK_EQUAL(hub.WatchCount(), 1u);

    // Another connection cannot end it.
    BOOST_CHECK(!hub.Unsubscribe("client-1", sub2));

    BOOST_CHECK(hub.Unsubscribe("client-2", sub2));
    BOOST_REQUIRE_EQUAL(node->ofType("log-unwatch").size(), 1u);
    BOOST_CHECK_EQUAL(hub.WatchCount(), 0u);
}

BOOST_AUTO_TEST_CASE(BacklogFromNode_ServedToPendingAndLaterSubscribers) {
    Core::ApplicationLogTap tap(100, std::chrono::milliseconds(10'000), 100);
    main::GatewayLogHub hub(tap);
    auto node = std::make_shared<FakePeer>();
    hub.RegisterNode("node-a", "node-session", node);

    auto first = std::make_shared<FakePeer>();
    hub.Subscribe(first, "client-1", "logs-1", "orders", {remote("i-1")}, 2);
    const auto watch = watchIdOf(*node);

    BOOST_CHECK(hub.OnLogLines("node-session", {.watch = watch, .instanceId = "i-1", .backlog = true, .backlogEnd = false, .entries = {line("a"), line("b")}}));
    BOOST_CHECK(first->ofType("log").empty());// still waiting for the end of the backlog
    BOOST_CHECK(hub.OnLogLines("node-session", {.watch = watch, .instanceId = "i-1", .backlog = true, .backlogEnd = true, .entries = {line("c")}}));

    auto logs = first->ofType("log");
    BOOST_REQUIRE_EQUAL(logs.size(), 1u);
    BOOST_CHECK(logs[0].at("backlog").as_bool());
    BOOST_CHECK(logs[0].at("backlogEnd").as_bool());
    BOOST_REQUIRE_EQUAL(logs[0].at("entries").as_array().size(), 2u);// asked for two
    BOOST_CHECK_EQUAL(logs[0].at("entries").as_array()[1].at("message").as_string(), "c");
    BOOST_CHECK_EQUAL(logs[0].at("node").as_string(), "node-a");
    BOOST_CHECK_EQUAL(logs[0].at("host").as_string(), "node-a.lan");

    // Live.
    hub.OnLogLines("node-session", {.watch = watch, .instanceId = "i-1", .backlog = false, .backlogEnd = false, .entries = {line("d")}});
    logs = first->ofType("log");
    BOOST_REQUIRE_EQUAL(logs.size(), 2u);
    BOOST_CHECK(!logs[1].at("backlog").as_bool());

    // A second client joining the running watch gets its backlog from the gateway's ring, without
    // the node being asked again.
    auto second = std::make_shared<FakePeer>();
    hub.Subscribe(second, "client-2", "logs-9", "orders", {remote("i-1")}, 10);
    BOOST_CHECK_EQUAL(node->ofType("log-watch").size(), 1u);
    const auto backlog = second->ofType("log");
    BOOST_REQUIRE_EQUAL(backlog.size(), 1u);
    BOOST_CHECK_EQUAL(backlog[0].at("entries").as_array().size(), 4u);
    BOOST_CHECK(backlog[0].at("backlogEnd").as_bool());
}

BOOST_AUTO_TEST_CASE(LogLinesFromNonNodeSession_Refused_AndNodesSpeakOnlyForTheirOwnWatches) {
    Core::ApplicationLogTap tap(100, std::chrono::milliseconds(10'000), 100);
    main::GatewayLogHub hub(tap);
    auto nodeA = std::make_shared<FakePeer>();
    auto nodeB = std::make_shared<FakePeer>();
    hub.RegisterNode("node-a", "session-a", nodeA);
    hub.RegisterNode("node-b", "session-b", nodeB);

    auto client = std::make_shared<FakePeer>();
    hub.Subscribe(client, "client-1", "logs-1", "orders", {remote("i-1", "node-a")}, 10);
    const auto watch = watchIdOf(*nodeA);

    // A client speaking a node's part.
    BOOST_CHECK(!hub.OnLogLines("client-1", {.watch = watch, .instanceId = "i-1", .backlog = true, .backlogEnd = true, .entries = {line("forged")}}));
    // Another node using node-a's watch id: accepted as a node frame, but ignored.
    BOOST_CHECK(hub.OnLogLines("session-b", {.watch = watch, .instanceId = "i-1", .backlog = true, .backlogEnd = true, .entries = {line("forged")}}));
    BOOST_CHECK(client->ofType("log").empty());

    BOOST_CHECK_EQUAL(hub.NodeOf("session-a"), "node-a");
    BOOST_CHECK_EQUAL(hub.NodeOf("client-1"), "");
}

BOOST_AUTO_TEST_CASE(WatchWaitsForNodeAndIsResentOnReconnect) {
    Core::ApplicationLogTap tap(100, std::chrono::milliseconds(10'000), 100);
    main::GatewayLogHub hub(tap);

    auto client = std::make_shared<FakePeer>();
    hub.Subscribe(client, "client-1", "logs-1", "orders", {remote("i-1")}, 10);
    // Not connected: the ack says so.
    BOOST_CHECK(!client->frames[0].at("targets").as_array()[0].at("available").as_bool());

    auto node = std::make_shared<FakePeer>();
    hub.RegisterNode("node-a", "node-session", node);
    const auto watch = watchIdOf(*node);
    BOOST_CHECK_EQUAL(node->ofType("log-watch")[0].at("lines").to_number<long>(), static_cast<long>(WsFrame::kMaxLogLines));
    hub.OnLogLines("node-session", {.watch = watch, .instanceId = "i-1", .backlog = true, .backlogEnd = true, .entries = {line("a")}});

    hub.CloseSession("node-session");
    BOOST_CHECK(!hub.NodeConnected("node-a"));
    BOOST_CHECK_EQUAL(hub.WatchCount(), 1u);

    auto again = std::make_shared<FakePeer>();
    hub.RegisterNode("node-a", "node-session-2", again);
    const auto resent = again->ofType("log-watch");
    BOOST_REQUIRE_EQUAL(resent.size(), 1u);
    BOOST_CHECK_EQUAL(std::string(resent[0].at("watch").as_string()), watch);
    // Its backlog already arrived once - not asked for twice.
    BOOST_CHECK_EQUAL(resent[0].at("lines").to_number<long>(), 0);
}

BOOST_AUTO_TEST_CASE(ClosingClientSession_EndsItsSubscriptions) {
    Core::ApplicationLogTap tap(100, std::chrono::milliseconds(10'000), 100);
    main::GatewayLogHub hub(tap);
    auto node = std::make_shared<FakePeer>();
    hub.RegisterNode("node-a", "node-session", node);

    auto client = std::make_shared<FakePeer>();
    hub.Subscribe(client, "client-1", "a", "orders", {remote("i-1"), remote("i-2")}, 10);
    hub.Subscribe(client, "client-1", "b", "orders", {{.instanceId = "local-1", .runtimeName = "rt-orders", .node = "", .host = "mgr"}}, 10);
    BOOST_CHECK_EQUAL(hub.WatchCount(), 2u);
    BOOST_CHECK_EQUAL(tap.WatchCount(), 1u);

    hub.CloseSession("client-1");
    BOOST_CHECK_EQUAL(hub.SubscriptionCount(), 0u);
    BOOST_CHECK_EQUAL(hub.WatchCount(), 0u);
    BOOST_CHECK_EQUAL(tap.WatchCount(), 0u);
    BOOST_CHECK_EQUAL(node->ofType("log-unwatch").size(), 2u);
}

BOOST_AUTO_TEST_CASE(ManagerHostInstance_StreamsFromTheTapInProcess) {
    Core::ApplicationLogTap tap(100, std::chrono::milliseconds(10'000), 100);
    main::GatewayLogHub hub(tap);
    tap.Append("rt-orders", "local-1", line("before"));

    auto client = std::make_shared<FakePeer>();
    const auto subscription = hub.Subscribe(client, "client-1", "logs-1", "orders",
                                            {{.instanceId = "local-1", .runtimeName = "rt-orders", .node = "", .host = "mgr"}}, 10);
    // Ack, then backlog.
    BOOST_REQUIRE_EQUAL(client->frames.size(), 2u);
    BOOST_CHECK_EQUAL(client->frames[0].at("type").as_string(), "logs-ack");
    BOOST_CHECK(client->frames[0].at("targets").as_array()[0].at("available").as_bool());
    BOOST_CHECK_EQUAL(client->frames[1].at("entries").as_array()[0].at("message").as_string(), "before");
    BOOST_CHECK_EQUAL(client->frames[1].at("subscription").as_string(), subscription);

    tap.Append("rt-orders", "local-1", line("after"));
    tap.FlushAll();
    const auto logs = client->ofType("log");
    BOOST_REQUIRE_EQUAL(logs.size(), 2u);
    BOOST_CHECK(!logs[1].at("backlog").as_bool());
    BOOST_CHECK_EQUAL(logs[1].at("entries").as_array()[0].at("message").as_string(), "after");

    BOOST_CHECK(hub.Unsubscribe("client-1", subscription));
    tap.Append("rt-orders", "local-1", line("unseen"));
    tap.FlushAll();
    BOOST_CHECK_EQUAL(client->ofType("log").size(), 2u);
}

// The node's end and the gateway's end wired back to back without a socket: what a worker's
// LogStreamer sends in answer to a log-watch is what the hub turns into client frames. Queued in
// both directions and pumped, as the real connection does - a frame is never handled inside the
// call that sent it.
BOOST_AUTO_TEST_CASE(WorkerStreamer_AnswersWatchesFromItsTap) {
    // The worker side reads the process-wide tap - the one EmitOutput writes to.
    auto &tap = Core::ApplicationLogTap::instance();
    tap.Append("rt-orders", "remote-1", line("on the node"));

    Core::ApplicationLogTap gatewayTap(100, std::chrono::milliseconds(10'000), 100);
    main::GatewayLogHub hub(gatewayTap);
    Worker::LogStreamer streamer("http://localhost:1", {}, {}, "node-a");

    struct Wire final : main::ILogPeer {
        std::mutex mutex;
        std::deque<std::string> toNode;
        std::deque<std::string> toGateway;
        void PostFrame(std::string frame) override {
            std::lock_guard lock(mutex);
            toNode.push_back(std::move(frame));
        }
        void PostEvent(std::string frame) override { PostFrame(std::move(frame)); }
    };
    auto wire = std::make_shared<Wire>();
    const std::function<bool(std::string, bool)> back = [wire](std::string frame, bool) {
        std::lock_guard lock(wire->mutex);
        wire->toGateway.push_back(std::move(frame));
        return true;
    };
    const auto pump = [&] {
        while (true) {
            std::optional<std::string> forNode, forGateway;
            {
                std::lock_guard lock(wire->mutex);
                if (!wire->toNode.empty()) {
                    forNode = std::move(wire->toNode.front());
                    wire->toNode.pop_front();
                } else if (!wire->toGateway.empty()) {
                    forGateway = std::move(wire->toGateway.front());
                    wire->toGateway.pop_front();
                }
            }
            if (forNode) streamer.HandleFrame(*forNode, back);
            else if (forGateway) {
                std::string error;
                const auto parsed = WsFrame::ParseLogLines(*forGateway, error);
                BOOST_REQUIRE(parsed.has_value());
                BOOST_CHECK(hub.OnLogLines("node-session", *parsed));
            } else return;
        }
    };
    hub.RegisterNode("node-a", "node-session", wire);

    auto client = std::make_shared<FakePeer>();
    const auto subscription = hub.Subscribe(client, "client-1", "logs-1", "orders", {remote("remote-1")}, 5);
    pump();
    BOOST_CHECK_EQUAL(streamer.WatchCount(), 1u);

    auto logs = client->ofType("log");
    BOOST_REQUIRE_EQUAL(logs.size(), 1u);
    BOOST_CHECK(logs[0].at("backlogEnd").as_bool());
    BOOST_CHECK_EQUAL(logs[0].at("entries").as_array().back().at("message").as_string(), "on the node");

    tap.Append("rt-orders", "remote-1", line("live on the node"));
    tap.FlushAll();
    pump();
    logs = client->ofType("log");
    BOOST_REQUIRE_EQUAL(logs.size(), 2u);
    BOOST_CHECK_EQUAL(logs[1].at("entries").as_array()[0].at("message").as_string(), "live on the node");

    hub.Unsubscribe("client-1", subscription);
    pump();
    BOOST_CHECK_EQUAL(streamer.WatchCount(), 0u);
}
