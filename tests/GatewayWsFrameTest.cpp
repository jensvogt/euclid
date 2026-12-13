// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#define BOOST_TEST_MODULE GatewayWsFrameTest
#include <boost/test/unit_test.hpp>

// Euclid includes
#include <euclid/core/WsFrame.h>

using Euclid::Core::WsFrame;
namespace http = boost::beast::http;

// ── ParseRequest() ──────────────────────────────────────────────────────────

BOOST_AUTO_TEST_CASE(ParseRequest_ValidFrame_ReturnsRequest) {
    std::string error;
    const auto parsed = WsFrame::ParseRequest(
            R"({"type":"request","id":"abc-123","target":"ekm","action":"create-key","body":{"algorithm":"AES","length":256}})", error);

    BOOST_REQUIRE(parsed.has_value());
    BOOST_CHECK_EQUAL(parsed->id, "abc-123");
    BOOST_CHECK_EQUAL(parsed->target, "ekm");
    BOOST_CHECK_EQUAL(parsed->action, "create-key");
    BOOST_CHECK(parsed->body.is_object());
    BOOST_CHECK_EQUAL(parsed->body.as_object().at("algorithm").as_string(), "AES");
}

BOOST_AUTO_TEST_CASE(ParseRequest_MissingBody_DefaultsToEmptyObject) {
    std::string error;
    const auto parsed = WsFrame::ParseRequest(R"({"type":"request","id":"1","target":"eqs","action":"list-queues"})", error);

    BOOST_REQUIRE(parsed.has_value());
    BOOST_CHECK(parsed->body.is_object());
    BOOST_CHECK(parsed->body.as_object().empty());
}

BOOST_AUTO_TEST_CASE(ParseRequest_MalformedJson_ReturnsNullopt) {
    std::string error;
    const auto parsed = WsFrame::ParseRequest("not json", error);

    BOOST_CHECK(!parsed.has_value());
    BOOST_CHECK(!error.empty());
}

BOOST_AUTO_TEST_CASE(ParseRequest_WrongType_ReturnsNullopt) {
    std::string error;
    const auto parsed = WsFrame::ParseRequest(R"({"type":"response","id":"1"})", error);

    BOOST_CHECK(!parsed.has_value());
}

BOOST_AUTO_TEST_CASE(ParseRequest_MissingTarget_ReturnsNullopt) {
    std::string error;
    const auto parsed = WsFrame::ParseRequest(R"({"type":"request","id":"1","action":"create-key"})", error);

    BOOST_CHECK(!parsed.has_value());
}

// ── ToHttpRequest() ──────────────────────────────────────────────────────────

BOOST_AUTO_TEST_CASE(ToHttpRequest_MapsFieldsToHeaders) {
    const WsFrame::Request request{.id = "abc", .target = "ekm", .action = "create-key", .body = boost::json::object{{"algorithm", "AES"}}};

    const auto req = WsFrame::ToHttpRequest(request, "Bearer eyJ...", "acct-1", "eu-central-1", "dev");

    BOOST_CHECK_EQUAL(req.method(), http::verb::post);
    BOOST_CHECK_EQUAL(req["x-euclid-target"], "ekm");
    BOOST_CHECK_EQUAL(req["x-euclid-action"], "create-key");
    BOOST_CHECK_EQUAL(req["authorization"], "Bearer eyJ...");
    BOOST_CHECK_EQUAL(req["x-euclid-account-id"], "acct-1");
    BOOST_CHECK_EQUAL(req["x-euclid-region"], "eu-central-1");
    BOOST_CHECK_EQUAL(req["x-euclid-namespace"], "dev");
    BOOST_CHECK_EQUAL(req.body(), R"({"algorithm":"AES"})");
}

BOOST_AUTO_TEST_CASE(ToHttpRequest_EmptyScopeFields_OmitsHeaders) {
    const WsFrame::Request request{.id = "abc", .target = "eam", .action = "login", .body = boost::json::object{}};

    const auto req = WsFrame::ToHttpRequest(request, "", "", "", "");

    BOOST_CHECK(req["authorization"].empty());
    BOOST_CHECK(req["x-euclid-account-id"].empty());
    BOOST_CHECK(req["x-euclid-region"].empty());
    BOOST_CHECK(req["x-euclid-namespace"].empty());
}

// ── BuildResponseFrame() ─────────────────────────────────────────────────────

BOOST_AUTO_TEST_CASE(BuildResponseFrame_JsonBody_EmbedsParsedBody) {
    http::response<http::string_body> res{http::status::ok, 11};
    res.body() = R"({"ern":"ern:euclid:keys:..."})";
    res.prepare_payload();

    const auto frame = WsFrame::BuildResponseFrame("abc", res);
    const auto jv = boost::json::parse(frame);

    BOOST_CHECK_EQUAL(jv.at("type").as_string(), "response");
    BOOST_CHECK_EQUAL(jv.at("id").as_string(), "abc");
    BOOST_CHECK_EQUAL(jv.at("status").as_int64(), 200);
    BOOST_CHECK_EQUAL(jv.at("body").at("ern").as_string(), "ern:euclid:keys:...");
}

BOOST_AUTO_TEST_CASE(BuildResponseFrame_EmptyBody_EmbedsNull) {
    http::response<http::string_body> res{http::status::no_content, 11};
    res.prepare_payload();

    const auto frame = WsFrame::BuildResponseFrame("abc", res);
    const auto jv = boost::json::parse(frame);

    BOOST_CHECK(jv.at("body").is_null());
}

// ── BuildErrorFrame() / BuildEventFrame() ────────────────────────────────────

BOOST_AUTO_TEST_CASE(BuildErrorFrame_HasExpectedShape) {
    const auto frame = WsFrame::BuildErrorFrame("abc", 400, "bad request");
    const auto jv = boost::json::parse(frame);

    BOOST_CHECK_EQUAL(jv.at("type").as_string(), "error");
    BOOST_CHECK_EQUAL(jv.at("id").as_string(), "abc");
    BOOST_CHECK_EQUAL(jv.at("status").as_int64(), 400);
    BOOST_CHECK_EQUAL(jv.at("error").as_string(), "bad request");
}

BOOST_AUTO_TEST_CASE(BuildEventFrame_HasExpectedShape) {
    const auto frame = WsFrame::BuildEventFrame("ekm.key.created", "acct-1", "eu-central-1", boost::json::object{{"ern", "ern:euclid:keys:..."}});
    const auto jv = boost::json::parse(frame);

    BOOST_CHECK_EQUAL(jv.at("type").as_string(), "event");
    BOOST_CHECK(jv.at("id").as_string().size() > 0);
    BOOST_CHECK_EQUAL(jv.at("topic").as_string(), "ekm.key.created");
    BOOST_CHECK_EQUAL(jv.at("accountId").as_string(), "acct-1");
    BOOST_CHECK_EQUAL(jv.at("region").as_string(), "eu-central-1");
    BOOST_CHECK_EQUAL(jv.at("body").at("ern").as_string(), "ern:euclid:keys:...");
}

// ── FrameType() ──────────────────────────────────────────────────────────────

BOOST_AUTO_TEST_CASE(FrameType_ValidFrame_ReturnsType) {
    const auto type = WsFrame::FrameType(R"({"type":"subscribe","id":"1","topic":"eqs.message.sent"})");

    BOOST_REQUIRE(type.has_value());
    BOOST_CHECK_EQUAL(*type, "subscribe");
}

BOOST_AUTO_TEST_CASE(FrameType_MalformedJson_ReturnsNullopt) {
    BOOST_CHECK(!WsFrame::FrameType("not json").has_value());
}

BOOST_AUTO_TEST_CASE(FrameType_MissingType_ReturnsNullopt) {
    BOOST_CHECK(!WsFrame::FrameType(R"({"id":"1"})").has_value());
}

// ── ParseSubscription() ───────────────────────────────────────────────────────

BOOST_AUTO_TEST_CASE(ParseSubscription_ValidSubscribeFrame_ReturnsSubscription) {
    std::string error;
    const auto parsed = WsFrame::ParseSubscription(
            R"({"type":"subscribe","id":"abc-123","topic":"eqs.message.sent","filter":{"queueErn":"ern:eqs:queue/orders"}})", error);

    BOOST_REQUIRE(parsed.has_value());
    BOOST_CHECK_EQUAL(parsed->id, "abc-123");
    BOOST_CHECK_EQUAL(parsed->type, "subscribe");
    BOOST_CHECK_EQUAL(parsed->topic, "eqs.message.sent");
    BOOST_CHECK_EQUAL(parsed->filter.at("queueErn").as_string(), "ern:eqs:queue/orders");
}

BOOST_AUTO_TEST_CASE(ParseSubscription_ValidUnsubscribeFrame_ReturnsSubscription) {
    std::string error;
    const auto parsed = WsFrame::ParseSubscription(R"({"type":"unsubscribe","id":"1","topic":"eqs.message.sent"})", error);

    BOOST_REQUIRE(parsed.has_value());
    BOOST_CHECK_EQUAL(parsed->type, "unsubscribe");
}

BOOST_AUTO_TEST_CASE(ParseSubscription_MissingFilter_DefaultsToEmptyObject) {
    std::string error;
    const auto parsed = WsFrame::ParseSubscription(R"({"type":"subscribe","id":"1","topic":"ekm.key.created"})", error);

    BOOST_REQUIRE(parsed.has_value());
    BOOST_CHECK(parsed->filter.empty());
}

BOOST_AUTO_TEST_CASE(ParseSubscription_WrongType_ReturnsNullopt) {
    std::string error;
    const auto parsed = WsFrame::ParseSubscription(R"({"type":"request","id":"1","topic":"eqs.message.sent"})", error);

    BOOST_CHECK(!parsed.has_value());
}

BOOST_AUTO_TEST_CASE(ParseSubscription_MissingTopic_ReturnsNullopt) {
    std::string error;
    const auto parsed = WsFrame::ParseSubscription(R"({"type":"subscribe","id":"1"})", error);

    BOOST_CHECK(!parsed.has_value());
}

BOOST_AUTO_TEST_CASE(ParseSubscription_NameWithoutTopic_IsAnAttach) {
    std::string error;
    const auto parsed = WsFrame::ParseSubscription(R"({"type":"subscribe","id":"1","name":"invoice-import"})", error);

    // Naming a subscription and saying nothing else means "send me what this one gets" - the
    // subscription already exists, so there is nothing to describe and a topic would be a second,
    // conflicting definition of it.
    BOOST_REQUIRE(parsed.has_value());
    BOOST_CHECK_EQUAL(parsed->name, "invoice-import");
    BOOST_CHECK(parsed->topic.empty());
}

BOOST_AUTO_TEST_CASE(ParseSubscription_ModeIsCarried) {
    std::string error;
    const auto parsed = WsFrame::ParseSubscription(
            R"({"type":"subscribe","id":"1","topic":"esm.object.created","name":"ui","mode":"live"})", error);

    BOOST_REQUIRE(parsed.has_value());
    BOOST_CHECK_EQUAL(parsed->mode, "live");
}

BOOST_AUTO_TEST_CASE(ParseSubscription_NoNameNoTopic_ReturnsNullopt) {
    std::string error;
    const auto parsed = WsFrame::ParseSubscription(R"({"type":"subscribe","id":"1","filter":{"a":1}})", error);

    // Neither a subscription to describe nor one to attach to.
    BOOST_CHECK(!parsed.has_value());
}

// ── BuildSubscriptionAckFrame() ───────────────────────────────────────────────

BOOST_AUTO_TEST_CASE(BuildSubscriptionAckFrame_HasExpectedShape) {
    const auto frame = WsFrame::BuildSubscriptionAckFrame("abc", "subscribed");
    const auto jv = boost::json::parse(frame);

    BOOST_CHECK_EQUAL(jv.at("type").as_string(), "subscribed");
    BOOST_CHECK_EQUAL(jv.at("id").as_string(), "abc");
    // No name was involved, so none is claimed - a client that named its own subscription does
    // not need to be told what it called it.
    BOOST_CHECK(!jv.as_object().if_contains("name"));
}

BOOST_AUTO_TEST_CASE(BuildSubscriptionAckFrame_CarriesTheName) {
    const auto frame = WsFrame::BuildSubscriptionAckFrame("abc", "subscribed", "ws-1234");
    const auto jv = boost::json::parse(frame);

    // The one place a client that named nothing learns the name the gateway gave its
    // subscription, which is what it would need to attach a second connection to the same one.
    BOOST_CHECK_EQUAL(jv.at("name").as_string(), "ws-1234");
}

// ── Live application logs ───────────────────────────────────────────────────

BOOST_AUTO_TEST_CASE(BuildErrorFrame_CarriesMessageUnderBothNames) {
    const auto jv = boost::json::parse(WsFrame::BuildErrorFrame("logs-1", 404, "Application not found: x"));
    // "error" is what existing clients read; "message" is what the log viewer's contract names it.
    BOOST_CHECK_EQUAL(jv.at("error").as_string(), "Application not found: x");
    BOOST_CHECK_EQUAL(jv.at("message").as_string(), "Application not found: x");
    BOOST_CHECK_EQUAL(jv.at("id").as_string(), "logs-1");
}

BOOST_AUTO_TEST_CASE(ParseLogsSubscribe_FullFrame) {
    std::string error;
    const auto parsed = WsFrame::ParseLogsSubscribe(R"({"type":"logs-subscribe","id":"logs-1","applicationId":"orders","instanceId":"i-1","lines":50})", error);
    BOOST_REQUIRE(parsed.has_value());
    BOOST_CHECK_EQUAL(parsed->id, "logs-1");
    BOOST_CHECK_EQUAL(parsed->applicationId, "orders");
    BOOST_CHECK_EQUAL(parsed->instanceId, "i-1");
    BOOST_CHECK_EQUAL(parsed->lines, 50u);
}

BOOST_AUTO_TEST_CASE(ParseLogsSubscribe_DefaultsAndClamps) {
    std::string error;
    const auto defaulted = WsFrame::ParseLogsSubscribe(R"({"type":"logs-subscribe","id":"a","applicationId":"orders"})", error);
    BOOST_REQUIRE(defaulted.has_value());
    BOOST_CHECK(defaulted->instanceId.empty());
    BOOST_CHECK_EQUAL(defaulted->lines, WsFrame::kDefaultLogLines);

    const auto clamped = WsFrame::ParseLogsSubscribe(R"({"type":"logs-subscribe","id":"a","applicationId":"orders","lines":100000})", error);
    BOOST_REQUIRE(clamped.has_value());
    BOOST_CHECK_EQUAL(clamped->lines, WsFrame::kMaxLogLines);

    const auto negative = WsFrame::ParseLogsSubscribe(R"({"type":"logs-subscribe","id":"a","applicationId":"orders","lines":-5})", error);
    BOOST_REQUIRE(negative.has_value());
    BOOST_CHECK_EQUAL(negative->lines, 0u);
}

BOOST_AUTO_TEST_CASE(ParseLogsSubscribe_MissingApplication_Refused) {
    std::string error;
    BOOST_CHECK(!WsFrame::ParseLogsSubscribe(R"({"type":"logs-subscribe","id":"a"})", error).has_value());
    BOOST_CHECK(!error.empty());
    BOOST_CHECK(!WsFrame::ParseLogsSubscribe(R"({"type":"subscribe","id":"a","applicationId":"x"})", error).has_value());
}

BOOST_AUTO_TEST_CASE(ParseLogsUnsubscribe_RequiresSubscription) {
    std::string error;
    const auto parsed = WsFrame::ParseLogsUnsubscribe(R"({"type":"logs-unsubscribe","subscription":"s-1"})", error);
    BOOST_REQUIRE(parsed.has_value());
    BOOST_CHECK_EQUAL(parsed->subscription, "s-1");
    BOOST_CHECK(parsed->id.empty());
    BOOST_CHECK(!WsFrame::ParseLogsUnsubscribe(R"({"type":"logs-unsubscribe"})", error).has_value());
}

BOOST_AUTO_TEST_CASE(BuildLogsAckFrame_HasExpectedShape) {
    const auto jv = boost::json::parse(WsFrame::BuildLogsAckFrame("logs-1", "sub-1", "orders",
                                                                  {{.instanceId = "i-1", .node = "", .host = "mgr", .available = true},
                                                                   {.instanceId = "i-2", .node = "n1", .host = "n1.lan", .available = false}}));
    BOOST_CHECK_EQUAL(jv.at("type").as_string(), "logs-ack");
    BOOST_CHECK_EQUAL(jv.at("id").as_string(), "logs-1");
    BOOST_CHECK_EQUAL(jv.at("subscription").as_string(), "sub-1");
    const auto &targets = jv.at("targets").as_array();
    BOOST_REQUIRE_EQUAL(targets.size(), 2u);
    BOOST_CHECK_EQUAL(targets[0].at("instanceId").as_string(), "i-1");
    BOOST_CHECK_EQUAL(targets[0].at("node").as_string(), "");
    BOOST_CHECK_EQUAL(targets[1].at("node").as_string(), "n1");
    BOOST_CHECK_EQUAL(targets[1].at("host").as_string(), "n1.lan");
    BOOST_CHECK_EQUAL(targets[1].at("available").as_bool(), false);
}

BOOST_AUTO_TEST_CASE(BuildLogFrame_HasExpectedShape) {
    const std::vector<Euclid::Core::LogLine> lines{{.timestamp = "2026-01-01T00:00:00.000Z", .level = "info", .stream = "stdout", .message = "hello"}};
    const auto jv = boost::json::parse(WsFrame::BuildLogFrame({.subscription = "sub-1", .applicationId = "orders", .instanceId = "i-1", .node = "n1", .host = "h"},
                                                              true, true, lines));
    BOOST_CHECK_EQUAL(jv.at("type").as_string(), "log");
    BOOST_CHECK_EQUAL(jv.at("subscription").as_string(), "sub-1");
    BOOST_CHECK_EQUAL(jv.at("applicationId").as_string(), "orders");
    BOOST_CHECK_EQUAL(jv.at("instanceId").as_string(), "i-1");
    BOOST_CHECK_EQUAL(jv.at("node").as_string(), "n1");
    BOOST_CHECK_EQUAL(jv.at("host").as_string(), "h");
    BOOST_CHECK_EQUAL(jv.at("backlog").as_bool(), true);
    BOOST_CHECK_EQUAL(jv.at("backlogEnd").as_bool(), true);
    const auto &entry = jv.at("entries").as_array().at(0);
    BOOST_CHECK_EQUAL(entry.at("timestamp").as_string(), "2026-01-01T00:00:00.000Z");
    BOOST_CHECK_EQUAL(entry.at("level").as_string(), "info");
    BOOST_CHECK_EQUAL(entry.at("stream").as_string(), "stdout");
    BOOST_CHECK_EQUAL(entry.at("message").as_string(), "hello");

    // backlogEnd means nothing on a live frame and is never set there.
    const auto live = boost::json::parse(WsFrame::BuildLogFrame({.subscription = "s"}, false, true, lines));
    BOOST_CHECK_EQUAL(live.at("backlogEnd").as_bool(), false);
}

BOOST_AUTO_TEST_CASE(NodeFrames_RoundTrip) {
    std::string error;
    BOOST_CHECK_EQUAL(WsFrame::ParseNodeHello(WsFrame::BuildNodeHelloFrame("node-a"), error).value_or(""), "node-a");
    BOOST_CHECK(!WsFrame::ParseNodeHello(R"({"type":"node-hello"})", error).has_value());

    const auto watch = WsFrame::ParseLogWatch(WsFrame::BuildLogWatchFrame({.watch = "w1", .applicationId = "orders", .runtimeName = "rt-orders",
                                                                            .instanceId = "i-1", .lines = 2000}),
                                              error);
    BOOST_REQUIRE(watch.has_value());
    BOOST_CHECK_EQUAL(watch->watch, "w1");
    BOOST_CHECK_EQUAL(watch->runtimeName, "rt-orders");
    BOOST_CHECK_EQUAL(watch->instanceId, "i-1");
    BOOST_CHECK_EQUAL(watch->lines, 2000u);
    BOOST_CHECK(!WsFrame::ParseLogWatch(R"({"type":"log-watch","watch":"w1"})", error).has_value());

    BOOST_CHECK_EQUAL(WsFrame::ParseLogUnwatch(WsFrame::BuildLogUnwatchFrame("w1"), error).value_or(""), "w1");

    const auto lines = WsFrame::ParseLogLines(
            WsFrame::BuildLogLinesFrame({.watch = "w1", .instanceId = "i-1", .backlog = true, .backlogEnd = true,
                                         .entries = {{.timestamp = "t", .level = "error", .stream = "stderr", .message = "boom"}}}),
            error);
    BOOST_REQUIRE(lines.has_value());
    BOOST_CHECK_EQUAL(lines->watch, "w1");
    BOOST_CHECK(lines->backlog);
    BOOST_CHECK(lines->backlogEnd);
    BOOST_REQUIRE_EQUAL(lines->entries.size(), 1u);
    BOOST_CHECK_EQUAL(lines->entries[0].message, "boom");
    BOOST_CHECK_EQUAL(lines->entries[0].stream, "stderr");
}
