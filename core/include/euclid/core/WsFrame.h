// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

// C++ includes
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Boost includes
#include <boost/beast/http.hpp>
#include <boost/json.hpp>

// Euclid includes
#include <euclid/core/ApplicationLogTail.h>

namespace Euclid::Core {

    /**
     * @brief Wire protocol for the gateway's websocket transport: JSON envelopes multiplexing
     * request/response action calls, subscribe/unsubscribe control frames, and server-pushed
     * events over one persistent connection, alongside the gateway's existing one-shot HTTP path.
     *
     * Event delivery is opt-in: a session receives nothing until it sends a "subscribe" frame.
     * That frame registers (or attaches to) an EES subscription - see Database::EventBus's
     * external subscribers - and what the session then receives is what that subscription
     * matched, decided when the event was published rather than per connection here.
     *
     * Pure, socket-free (de)serialization only - main's GatewayWsSession/GatewayWsTlsSession own
     * the actual websocket::stream and call into this for every frame they send/receive, so the
     * framing logic itself stays unit-testable without a real connection (see
     * tests/GatewayWsFrameTest.cpp).
     *
     * @author jensvogt47\@gmail.com
     */
    class WsFrame {
    public:

        // ── Credentials on the upgrade ───────────────────────────────────────
        //
        // What a browser sends in place of the headers it cannot set. The WebSocket API takes a
        // URL and a list of subprotocols and nothing else, so euclid-web has no way to send
        // Authorization, x-euclid-account-id, -region or -namespace the way the RUI and the CLI
        // do; it offers "euclid.bearer.<jwt>" beside the plain "euclid" as its subprotocols, and
        // names the three non-secret fields in the query string. The gateway copies whichever of
        // those it finds into the headers it already reads, so the authenticated path stays one
        // path - see GatewayServer's AdoptBrowserCredentials().
        //
        // A JWT is base64url text and dots, every character of which an RFC 7230 token allows, so
        // it travels as it stands. It deliberately does not travel in the URL: a query string is
        // written to access logs, proxy logs and browser history, and a bearer token in any of
        // those is a session somebody else can replay.

        /** The prefix naming the bearer token among the offered subprotocols. */
        static constexpr std::string_view kBearerSubprotocol = "euclid.bearer.";

        /** The subprotocol the gateway agrees to, which a browser offers beside its token. */
        static constexpr std::string_view kSubprotocol = "euclid";

        /**
         * @brief A parsed inbound "request" frame - see ParseRequest().
         */
        struct Request {
            /**
             * @brief Client-chosen correlation id, echoed back verbatim on the matching
             * "response"/"error" frame so a client can multiplex several concurrent in-flight
             * requests over one connection. Unlike x-euclid-request-id (server-generated, per
             * HTTP response only), this one genuinely originates from the client.
             */
            std::string id;

            /**
             * @brief Target service, e.g. "ekm" - maps 1:1 onto the x-euclid-target header used
             * by the HTTP path.
             */
            std::string target;

            /**
             * @brief Action name, e.g. "create-key" - maps 1:1 onto the x-euclid-action header.
             */
            std::string action;

            /**
             * @brief Request payload, passed through as the backend HTTP request's JSON body.
             */
            boost::json::value body;
        };

        /**
         * @brief Parses one inbound websocket text frame as a client request.
         *
         * @param text  raw frame payload
         * @param error set to a human-readable message when parsing fails
         * @return the parsed request, or std::nullopt if text isn't a well-formed
         * {"type":"request",...} frame (malformed JSON, wrong/missing "type", or missing
         * id/target/action).
         */
        [[nodiscard]]
        static std::optional<Request> ParseRequest(const std::string &text, std::string &error);

        /**
         * @brief Builds the synthetic HTTP request the existing gateway routing path
         * (ServiceController::acquireInstance() + forwardToService()) already understands, from
         * a parsed websocket request frame plus the caller's identity cached on the websocket
         * session at handshake time.
         *
         * Carries the same x-euclid-target/x-euclid-action/x-euclid-account-id/-region/
         * -namespace headers a one-shot HTTP call would, plus the original Authorization header
         * from the upgrade request - the gateway's own handshake-time check
         * (Core::HttpActionServer::Authenticate()) is only a fast-fail routing-layer gate; every
         * module independently re-authenticates each request it receives to resolve its own
         * caller identity (e.g. EkmServer::handleCreateKey() needs auth.user->accountId), exactly
         * as it does for a request forwarded from the HTTP path - so the same original bearer
         * token/SigV4 signature has to be threaded through here too, not dropped.
         */
        [[nodiscard]]
        static boost::beast::http::request<boost::beast::http::string_body>
        ToHttpRequest(const Request &request, const std::string &authorization, const std::string &accountId, const std::string &region, const std::string &ns);

        /**
         * @brief Builds the outbound "response" frame for a backend HTTP response, echoing the
         * request frame's client-supplied id.
         */
        [[nodiscard]]
        static std::string BuildResponseFrame(const std::string &id, const boost::beast::http::response<boost::beast::http::string_body> &res);

        /**
         * @brief Builds a protocol-level "error" frame - malformed frame, unknown target,
         * unavailable backend, etc. - as opposed to an application-level error, which arrives as
         * a non-2xx "response" frame instead.
         *
         * @par
         * {"type":"error","id","status","error","message"}: the text under both names - "error" is
         * what existing clients read, "message" what the log viewer's contract names it.
         *
         * @param id echoed client-supplied correlation id, or empty if the frame that caused the
         * error couldn't even be parsed far enough to have one.
         */
        [[nodiscard]]
        static std::string BuildErrorFrame(const std::string &id, unsigned status, std::string_view message);

        /**
         * @brief Builds an unsolicited "event" frame, pushed by Core::EventPusher via the
         * gateway's event-ingest listener to the sessions attached to the EES subscriber the
         * event was matched for.
         */
        [[nodiscard]]
        static std::string BuildEventFrame(const std::string &topic, const std::string &accountId, const std::string &region, const boost::json::object &body);

        /**
         * @brief A parsed inbound "subscribe"/"unsubscribe" frame - see ParseSubscription().
         */
        struct ParsedSubscription {
            /**
             * @brief Client-chosen correlation id, echoed back on the matching ack frame - see
             * Request::id's doc comment for why this isn't x-euclid-request-id.
             */
            std::string id;

            /**
             * @brief Either "subscribe" or "unsubscribe", i.e. the frame's own "type" - included
             * here (rather than only used to pick which parse path ran) so the caller can decide
             * whether to add or remove the subscription without re-inspecting the raw frame.
             */
            std::string type;

            /**
             * @brief What to subscribe to: an event type, and the payload fields that must match
             * exactly for an event of that type to be delivered. Both are handed to EES as they
             * stand - the filter is evaluated when the event is published, not here.
             */
            std::string topic;
            boost::json::object filter;

            /**
             * @brief EES subscriber name this connection wants events delivered under, or empty
             * for the per-connection topic/filter matching that came first.
             *
             * A name is what turns a connection into the live end of a durable subscription: the
             * events it receives are the ones EES decided belong to that name (its filter, its
             * account), rather than ones this connection asked for and only it knows about. That
             * is also what makes them survive a disconnect - see Database::EventBus's external
             * subscribers.
             */
            std::string name;

            /**
             * @brief Requested delivery mode, "durable" or "live", or empty for the default.
             *
             * A frame that names no subscriber gets a live subscription of its own, since it
             * cannot outlive the connection that asked for it. A named one defaults to durable:
             * naming a subscription is how a client says it wants what happened while it was
             * away.
             */
            std::string mode;
        };

        /**
         * @brief Peeks at a frame's top-level "type" field without fully parsing it as any
         * specific frame kind - lets a caller decide which of ParseRequest()/ParseSubscription()
         * to try.
         *
         * @param text raw frame payload
         * @return the "type" field's value, or std::nullopt if text isn't a well-formed JSON
         * object with a string "type" field.
         */
        [[nodiscard]]
        static std::optional<std::string> FrameType(const std::string &text);

        /**
         * @brief Parses one inbound websocket text frame as a client subscribe/unsubscribe request.
         *
         * @param text  raw frame payload
         * @param error set to a human-readable message when parsing fails
         * @return the parsed subscription, or std::nullopt if text isn't a well-formed
         * {"type":"subscribe"|"unsubscribe",...} frame (malformed JSON, wrong/missing "type",
         * missing id, or missing topic on a frame that names no subscriber either). A missing
         * "filter" defaults to an empty object.
         *
         * @par
         * A frame carrying a "name" but no "topic" is an attach: it says which existing
         * subscription's events this connection wants, without redefining it. That is the one
         * case where a subscription frame describes nothing to subscribe to.
         */
        [[nodiscard]]
        static std::optional<ParsedSubscription> ParseSubscription(const std::string &text, std::string &error);

        /**
         * @brief Builds the ack frame for a successful subscribe/unsubscribe, echoing the
         * request frame's client-supplied id.
         *
         * @param id      echoed client-supplied correlation id
         * @param ackType "subscribed" or "unsubscribed"
         */
        [[nodiscard]]
        static std::string BuildSubscriptionAckFrame(const std::string &id, const std::string &ackType, const std::string &name = {});

        // ── Live application logs ────────────────────────────────────────────
        //
        // Two conversations share these frames. A client (euclid-cli, the RUI) asks the gateway for
        // an application's output with "logs-subscribe" and receives "log" frames until it sends
        // "logs-unsubscribe" or closes the socket. For an instance on a worker node, the gateway in
        // turn asks that node - over the one websocket every worker keeps open to it, introduced by
        // "node-hello" - with "log-watch", receives "log-lines" back, and ends it with
        // "log-unwatch" once no client is left watching. See GatewayLogHub for the bookkeeping
        // between the two and Worker::LogStreamer for the node's end.

        /**
         * @brief Backlog lines a logs-subscribe gets when it asks for none, and the most it may ask.
         */
        static constexpr std::size_t kDefaultLogLines = 200;
        static constexpr std::size_t kMaxLogLines = 2000;

        /**
         * @brief {"type":"logs-subscribe","id","applicationId","instanceId"?,"lines"?} - instanceId
         * empty (or absent) for every instance of the application; lines clamped to kMaxLogLines.
         */
        struct LogsSubscribe {
            std::string id;
            std::string applicationId;
            std::string instanceId;
            std::size_t lines = kDefaultLogLines;
        };

        [[nodiscard]]
        static std::optional<LogsSubscribe> ParseLogsSubscribe(const std::string &text, std::string &error);

        /**
         * @brief {"type":"logs-unsubscribe","id"?,"subscription"}.
         */
        struct LogsUnsubscribe {
            std::string id;
            std::string subscription;
        };

        [[nodiscard]]
        static std::optional<LogsUnsubscribe> ParseLogsUnsubscribe(const std::string &text, std::string &error);

        /**
         * @brief One instance a subscription covers, as its ack lists it.
         *
         * @par
         * node is empty for an instance the manager runs itself, and names the worker node
         * otherwise. available says whether its output can be streamed right now: always for the
         * manager's own instances, and for a node's only while that node's worker is connected to
         * the gateway - a client should not wait for a backlog from a node that cannot send one.
         */
        struct LogTargetInfo {
            std::string instanceId;
            std::string node;
            std::string host;
            bool available = true;
        };

        [[nodiscard]]
        static std::string BuildLogsAckFrame(const std::string &id, const std::string &subscription, const std::string &applicationId,
                                             const std::vector<LogTargetInfo> &targets);

        [[nodiscard]]
        static std::string BuildLogsUnsubscribedFrame(const std::string &id, const std::string &subscription);

        /**
         * @brief Where a "log" frame's lines came from - the same for every frame of one instance
         * of one subscription.
         */
        struct LogFrameSource {
            std::string subscription;
            std::string applicationId;
            std::string instanceId;
            std::string node;
            std::string host;
        };

        /**
         * @brief {"type":"log","subscription","applicationId","instanceId","node","host","backlog",
         * "backlogEnd","entries":[...]}.
         *
         * @par
         * A backlog may take several frames (see ChunkLines()); backlogEnd marks the last of them,
         * and is sent even when the backlog is empty, so a client printing "the last N lines and
         * exit" knows when it has them. Always false on a live frame.
         */
        [[nodiscard]]
        static std::string BuildLogFrame(const LogFrameSource &source, bool backlog, bool backlogEnd, const std::vector<LogLine> &lines);

        /**
         * @brief {"type":"node-hello","node"} - the first frame of a worker's connection, saying which
         * node it is. Believed only if the session authenticated as the principal that registered
         * that node.
         */
        [[nodiscard]]
        static std::optional<std::string> ParseNodeHello(const std::string &text, std::string &error);

        [[nodiscard]]
        static std::string BuildNodeHelloFrame(const std::string &node);

        [[nodiscard]]
        static std::string BuildNodeHelloAckFrame(const std::string &node);

        /**
         * @brief {"type":"log-watch","watch","applicationId","runtimeName","instanceId","lines"} -
         * gateway to node: start sending one instance's output. runtimeName alongside the
         * applicationId because that is what a node knows its instances by.
         */
        struct LogWatch {
            std::string watch;
            std::string applicationId;
            std::string runtimeName;
            std::string instanceId;
            std::size_t lines = 0;
        };

        [[nodiscard]]
        static std::optional<LogWatch> ParseLogWatch(const std::string &text, std::string &error);

        [[nodiscard]]
        static std::string BuildLogWatchFrame(const LogWatch &watch);

        /**
         * @brief {"type":"log-unwatch","watch"} - gateway to node: nobody is watching any more.
         */
        [[nodiscard]]
        static std::optional<std::string> ParseLogUnwatch(const std::string &text, std::string &error);

        [[nodiscard]]
        static std::string BuildLogUnwatchFrame(const std::string &watch);

        /**
         * @brief {"type":"log-lines","watch","instanceId","backlog","backlogEnd","entries"} - node to
         * gateway, one batch of a watched instance's output.
         */
        struct LogLines {
            std::string watch;
            std::string instanceId;
            bool backlog = false;
            bool backlogEnd = false;
            std::vector<LogLine> entries;
        };

        [[nodiscard]]
        static std::optional<LogLines> ParseLogLines(const std::string &text, std::string &error);

        [[nodiscard]]
        static std::string BuildLogLinesFrame(const LogLines &lines);
    };

}// namespace Euclid::Core
