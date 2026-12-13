// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Euclid includes
#include <euclid/core/UuidUtils.h>
#include <euclid/core/WsFrame.h>

namespace Euclid::Core {

    namespace http = boost::beast::http;

    std::optional<WsFrame::Request> WsFrame::ParseRequest(const std::string &text, std::string &error) {

        boost::system::error_code ec;
        const auto jv = boost::json::parse(text, ec);
        if (ec || !jv.is_object()) {
            error = "Invalid JSON frame";
            return std::nullopt;
        }

        const auto &obj = jv.as_object();
        const auto *type = obj.if_contains("type");
        if (!type || !type->is_string() || type->as_string() != "request") {
            error = R"(Expected a "request" frame)";
            return std::nullopt;
        }

        const auto *id = obj.if_contains("id");
        const auto *target = obj.if_contains("target");
        const auto *action = obj.if_contains("action");
        if (!id || !id->is_string() || !target || !target->is_string() || !action || !action->is_string()) {
            error = "Request frame missing id/target/action";
            return std::nullopt;
        }

        Request r;
        r.id = std::string(id->as_string());
        r.target = std::string(target->as_string());
        r.action = std::string(action->as_string());
        if (const auto *body = obj.if_contains("body")) r.body = *body;
        else r.body = boost::json::object{};
        return r;
    }

    http::request<http::string_body> WsFrame::ToHttpRequest(const Request &request, const std::string &authorization, const std::string &accountId, const std::string &region, const std::string &ns) {
        http::request<http::string_body> req{http::verb::post, "/", 11};
        req.set("x-euclid-target", request.target);
        req.set("x-euclid-action", request.action);
        if (!authorization.empty()) req.set(http::field::authorization, authorization);
        if (!accountId.empty()) req.set("x-euclid-account-id", accountId);
        if (!region.empty()) req.set("x-euclid-region", region);
        if (!ns.empty()) req.set("x-euclid-namespace", ns);
        req.set(http::field::content_type, "application/json");
        req.body() = boost::json::serialize(request.body);
        req.prepare_payload();
        return req;
    }

    std::string WsFrame::BuildResponseFrame(const std::string &id, const http::response<http::string_body> &res) {
        boost::json::value body;
        if (!res.body().empty()) {
            boost::system::error_code ec;
            body = boost::json::parse(res.body(), ec);
            // Backend response wasn't JSON (shouldn't normally happen - every module responds
            // with application/json) - pass the raw text through rather than silently dropping it.
            if (ec) body = res.body();
        }
        return boost::json::serialize(boost::json::object{
                {"type", "response"},
                {"id", id},
                {"status", res.result_int()},
                {"body", body},
        });
    }

    std::string WsFrame::BuildErrorFrame(const std::string &id, const unsigned status, const std::string_view message) {
        return boost::json::serialize(boost::json::object{
                {"type", "error"},
                {"id", id},
                {"status", status},
                {"error", std::string(message)},
                {"message", std::string(message)},
        });
    }

    std::string WsFrame::BuildEventFrame(const std::string &topic, const std::string &accountId, const std::string &region, const boost::json::object &body) {
        return boost::json::serialize(boost::json::object{
                {"type", "event"},
                {"id", UuidUtils::CreateRandomUuid()},
                {"topic", topic},
                {"accountId", accountId},
                {"region", region},
                {"body", body},
        });
    }

    std::optional<std::string> WsFrame::FrameType(const std::string &text) {
        boost::system::error_code ec;
        const auto jv = boost::json::parse(text, ec);
        if (ec || !jv.is_object()) return std::nullopt;

        const auto *type = jv.as_object().if_contains("type");
        if (!type || !type->is_string()) return std::nullopt;
        return std::string(type->as_string());
    }

    std::optional<WsFrame::ParsedSubscription> WsFrame::ParseSubscription(const std::string &text, std::string &error) {

        boost::system::error_code ec;
        const auto jv = boost::json::parse(text, ec);
        if (ec || !jv.is_object()) {
            error = "Invalid JSON frame";
            return std::nullopt;
        }

        const auto &obj = jv.as_object();
        const auto *type = obj.if_contains("type");
        if (!type || !type->is_string() || (type->as_string() != "subscribe" && type->as_string() != "unsubscribe")) {
            error = R"(Expected a "subscribe" or "unsubscribe" frame)";
            return std::nullopt;
        }

        const auto *id = obj.if_contains("id");
        const auto *topic = obj.if_contains("topic");
        const auto *name = obj.if_contains("name");
        const bool named = name != nullptr && name->is_string() && !name->as_string().empty();
        // A topic is what there is to subscribe to, so it is required - except on a frame that
        // names an existing subscription, which is attaching to one rather than describing one.
        if (!id || !id->is_string() || ((!topic || !topic->is_string()) && !named)) {
            error = "Subscription frame missing id/topic";
            return std::nullopt;
        }

        ParsedSubscription r;
        r.id = std::string(id->as_string());
        r.type = std::string(type->as_string());
        if (topic && topic->is_string()) r.topic = std::string(topic->as_string());
        if (const auto *filter = obj.if_contains("filter"); filter && filter->is_object()) {
            r.filter = filter->as_object();
        }
        // Optional: naming an EES subscriber attaches this connection to it, so what arrives is
        // what that subscription matched rather than what this frame's topic/filter did.
        if (named) r.name = std::string(name->as_string());
        if (const auto *mode = obj.if_contains("mode"); mode && mode->is_string()) {
            r.mode = std::string(mode->as_string());
        }
        return r;
    }

    std::string WsFrame::BuildSubscriptionAckFrame(const std::string &id, const std::string &ackType, const std::string &name) {
        boost::json::object frame{
                {"type", ackType},
                {"id", id},
        };
        // Echoed because a client that named nothing still has a subscription, and this is the
        // only place it learns the name its events arrive under.
        if (!name.empty()) frame["name"] = name;
        return boost::json::serialize(frame);
    }

    // ── Live application logs ────────────────────────────────────────────────

    namespace {

        // Parses text as an object frame of the given type; sets error and answers nothing when it
        // is not one.
        std::optional<boost::json::object> objectFrame(const std::string &text, const std::string_view type, std::string &error) {
            boost::system::error_code ec;
            auto jv = boost::json::parse(text, ec);
            if (ec || !jv.is_object()) {
                error = "Invalid JSON frame";
                return std::nullopt;
            }
            const auto *found = jv.as_object().if_contains("type");
            if (found == nullptr || !found->is_string() || found->as_string() != type) {
                error = "Expected a \"" + std::string(type) + "\" frame";
                return std::nullopt;
            }
            return std::move(jv.as_object());
        }

        std::string field(const boost::json::object &object, const char *key) {
            const auto *value = object.if_contains(key);
            return value != nullptr && value->is_string() ? std::string(value->as_string()) : std::string{};
        }

        bool flag(const boost::json::object &object, const char *key) {
            const auto *value = object.if_contains(key);
            return value != nullptr && value->is_bool() && value->as_bool();
        }

        // A count from a JSON number of any representation; negative and non-numbers are nothing.
        std::optional<std::size_t> count(const boost::json::object &object, const char *key) {
            const auto *value = object.if_contains(key);
            if (value == nullptr || !value->is_number()) return std::nullopt;
            boost::system::error_code ec;
            const auto number = value->to_number<double>(ec);
            if (ec || number < 0) return std::size_t{0};
            return static_cast<std::size_t>(number);
        }

        boost::json::array entriesJson(const std::vector<LogLine> &lines) {
            boost::json::array entries;
            entries.reserve(lines.size());
            for (const auto &line: lines) entries.emplace_back(ToJson(line));
            return entries;
        }

    }// namespace

    std::optional<WsFrame::LogsSubscribe> WsFrame::ParseLogsSubscribe(const std::string &text, std::string &error) {
        const auto frame = objectFrame(text, "logs-subscribe", error);
        if (!frame) return std::nullopt;

        LogsSubscribe parsed;
        parsed.id = field(*frame, "id");
        parsed.applicationId = field(*frame, "applicationId");
        parsed.instanceId = field(*frame, "instanceId");
        if (parsed.applicationId.empty()) {
            error = "logs-subscribe frame missing applicationId";
            return std::nullopt;
        }
        // Clamped rather than refused: asking for more than there is is a normal thing for a
        // viewer to do, and the answer is "all of it", not an error.
        if (const auto lines = count(*frame, "lines")) parsed.lines = std::min(*lines, kMaxLogLines);
        return parsed;
    }

    std::optional<WsFrame::LogsUnsubscribe> WsFrame::ParseLogsUnsubscribe(const std::string &text, std::string &error) {
        const auto frame = objectFrame(text, "logs-unsubscribe", error);
        if (!frame) return std::nullopt;
        LogsUnsubscribe parsed{.id = field(*frame, "id"), .subscription = field(*frame, "subscription")};
        if (parsed.subscription.empty()) {
            error = "logs-unsubscribe frame missing subscription";
            return std::nullopt;
        }
        return parsed;
    }

    std::string WsFrame::BuildLogsAckFrame(const std::string &id, const std::string &subscription, const std::string &applicationId,
                                           const std::vector<LogTargetInfo> &targets) {
        boost::json::array list;
        for (const auto &target: targets) {
            list.emplace_back(boost::json::object{
                    {"instanceId", target.instanceId},
                    {"node", target.node},
                    {"host", target.host},
                    {"available", target.available},
            });
        }
        return boost::json::serialize(boost::json::object{
                {"type", "logs-ack"},
                {"id", id},
                {"subscription", subscription},
                {"applicationId", applicationId},
                {"targets", std::move(list)},
        });
    }

    std::string WsFrame::BuildLogsUnsubscribedFrame(const std::string &id, const std::string &subscription) {
        return boost::json::serialize(boost::json::object{
                {"type", "logs-unsubscribed"},
                {"id", id},
                {"subscription", subscription},
        });
    }

    std::string WsFrame::BuildLogFrame(const LogFrameSource &source, const bool backlog, const bool backlogEnd, const std::vector<LogLine> &lines) {
        return boost::json::serialize(boost::json::object{
                {"type", "log"},
                {"subscription", source.subscription},
                {"applicationId", source.applicationId},
                {"instanceId", source.instanceId},
                {"node", source.node},
                {"host", source.host},
                {"backlog", backlog},
                {"backlogEnd", backlog && backlogEnd},
                {"entries", entriesJson(lines)},
        });
    }

    std::optional<std::string> WsFrame::ParseNodeHello(const std::string &text, std::string &error) {
        const auto frame = objectFrame(text, "node-hello", error);
        if (!frame) return std::nullopt;
        auto node = field(*frame, "node");
        if (node.empty()) {
            error = "node-hello frame missing node";
            return std::nullopt;
        }
        return node;
    }

    std::string WsFrame::BuildNodeHelloFrame(const std::string &node) {
        return boost::json::serialize(boost::json::object{{"type", "node-hello"}, {"node", node}});
    }

    std::string WsFrame::BuildNodeHelloAckFrame(const std::string &node) {
        return boost::json::serialize(boost::json::object{{"type", "node-hello-ack"}, {"node", node}});
    }

    std::optional<WsFrame::LogWatch> WsFrame::ParseLogWatch(const std::string &text, std::string &error) {
        const auto frame = objectFrame(text, "log-watch", error);
        if (!frame) return std::nullopt;
        LogWatch parsed{.watch = field(*frame, "watch"),
                        .applicationId = field(*frame, "applicationId"),
                        .runtimeName = field(*frame, "runtimeName"),
                        .instanceId = field(*frame, "instanceId"),
                        .lines = std::min(count(*frame, "lines").value_or(0), kMaxLogLines)};
        if (parsed.watch.empty() || parsed.instanceId.empty()) {
            error = "log-watch frame missing watch/instanceId";
            return std::nullopt;
        }
        return parsed;
    }

    std::string WsFrame::BuildLogWatchFrame(const LogWatch &watch) {
        return boost::json::serialize(boost::json::object{
                {"type", "log-watch"},
                {"watch", watch.watch},
                {"applicationId", watch.applicationId},
                {"runtimeName", watch.runtimeName},
                {"instanceId", watch.instanceId},
                {"lines", watch.lines},
        });
    }

    std::optional<std::string> WsFrame::ParseLogUnwatch(const std::string &text, std::string &error) {
        const auto frame = objectFrame(text, "log-unwatch", error);
        if (!frame) return std::nullopt;
        auto watch = field(*frame, "watch");
        if (watch.empty()) {
            error = "log-unwatch frame missing watch";
            return std::nullopt;
        }
        return watch;
    }

    std::string WsFrame::BuildLogUnwatchFrame(const std::string &watch) {
        return boost::json::serialize(boost::json::object{{"type", "log-unwatch"}, {"watch", watch}});
    }

    std::optional<WsFrame::LogLines> WsFrame::ParseLogLines(const std::string &text, std::string &error) {
        const auto frame = objectFrame(text, "log-lines", error);
        if (!frame) return std::nullopt;
        LogLines parsed{.watch = field(*frame, "watch"),
                        .instanceId = field(*frame, "instanceId"),
                        .backlog = flag(*frame, "backlog"),
                        .backlogEnd = flag(*frame, "backlogEnd"),
                        .entries = {}};
        if (parsed.watch.empty()) {
            error = "log-lines frame missing watch";
            return std::nullopt;
        }
        if (const auto *entries = frame->if_contains("entries"); entries != nullptr && entries->is_array()) {
            for (const auto &entry: entries->as_array()) {
                if (auto line = LogLineFromJson(entry)) parsed.entries.push_back(std::move(*line));
            }
        }
        return parsed;
    }

    std::string WsFrame::BuildLogLinesFrame(const LogLines &lines) {
        return boost::json::serialize(boost::json::object{
                {"type", "log-lines"},
                {"watch", lines.watch},
                {"instanceId", lines.instanceId},
                {"backlog", lines.backlog},
                {"backlogEnd", lines.backlog && lines.backlogEnd},
                {"entries", entriesJson(lines.entries)},
        });
    }

}// namespace Euclid::Core
