// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

// C++ includes
#include <atomic>
#include <cstddef>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

// Euclid includes
#include <euclid/core/ApplicationLogTail.h>
#include <euclid/core/WsFrame.h>

namespace Euclid::main {

    /**
     * @brief The two ways the log hub writes to a websocket connection - see IWsSession, which is
     * what implements it outside the tests.
     *
     * @par
     * Kept to these two so the hub's bookkeeping can be exercised without sockets, a database or an
     * io_context (tests/GatewayLogHubTest.cpp).
     */
    class ILogPeer {
    public:
        virtual ~ILogPeer() = default;

        /**
         * @brief A frame that must arrive: an ack, a backlog, a control frame for a node.
         */
        virtual void PostFrame(std::string frame) = 0;

        /**
         * @brief A frame that may be dropped when the connection is not keeping up: a live batch.
         * The connection's outbox counts what it drops and tells the client with a "lag" frame.
         */
        virtual void PostEvent(std::string frame) = 0;
    };

    /**
     * @brief One instance a client subscription covers, resolved from EAP's records at subscribe
     * time - see ResolveLogTargets() in GatewayLogFrames.cpp.
     */
    struct LogTarget {
        std::string instanceId;
        /**
         * @brief What the instance's process runs as, and what a node knows it by.
         */
        std::string runtimeName;
        /**
         * @brief The worker node it is assigned to, as its Entity::EAP::NodeId::key() - clients are
         * shown the name in it - or empty for an instance the manager runs itself - in which case its output is in this very process, in Core::ApplicationLogTap.
         */
        std::string node;
        std::string host;
    };

    /**
     * @brief Fans application output out to websocket clients, from the manager's own instances and
     * from worker nodes, and keeps the nodes streaming exactly what somebody is watching.
     *
     * @par Manager-host instances
     * Their output is drained in this process, so a subscription watches Core::ApplicationLogTap
     * directly, one tap watch per instance per subscription - nothing to share, nothing crosses a
     * network.
     *
     * @par Worker-node instances
     * Nothing connects to a worker; every worker keeps one websocket open to the gateway and says
     * which node it is (node-hello, checked against the node's registered principal before
     * RegisterNode() is called). The hub keeps one *watch* per (node, instance), however many
     * clients look at that instance: the first subscription sends the node log-watch, the last one
     * to go sends log-unwatch. A worker therefore streams nothing at all unless somebody is
     * watching, and never streams the same instance twice.
     *
     * @par Backlog for a shared watch
     * A watch always asks its node for the full backlog (WsFrame::kMaxLogLines) and keeps what
     * arrives, and everything after, in a ring of its own. A client joining a watch that is already
     * running is served its backlog from that ring rather than by asking the node again - which is
     * also what makes a second client's backlog consistent with the first's. A client that joins
     * before the node's backlog has finished arriving is held as "pending" and served when it has.
     *
     * @par Node reconnects
     * Watches outlive the node's connection. When it comes back, RegisterNode() re-sends every
     * watch it holds, asking for no backlog if the first one already arrived - what the client sees
     * is a gap for the time the node was away, not the same lines twice.
     *
     * @par Locking
     * One mutex. Frames are posted to peers with it held, which is what keeps an ack ahead of the
     * backlog it announces and a backlog ahead of the live lines after it; posting is a queue
     * operation and never blocks. Core::ApplicationLogTap is called with it held too, and its sinks
     * never call back here, so the order is always hub then tap.
     *
     * @par
     * A peer's last reference may be dropped while the lock is held (a weak_ptr locked for one
     * post). Sessions therefore must not call into the hub from their destructors synchronously -
     * GatewayWsSession posts CloseSession() to its io_context instead.
     *
     * @author jensvogt47\@gmail.com
     */
    class GatewayLogHub {
    public:
        explicit GatewayLogHub(Core::ApplicationLogTap &tap);

        /**
         * @brief The gateway's hub, over the process-wide tap.
         */
        [[nodiscard]] static GatewayLogHub &instance();

        /**
         * @brief Starts a client subscription: acks it, delivers each target's backlog, then streams.
         *
         * @param client         where the frames go
         * @param sessionId      the connection, for CloseSession()
         * @param clientId       the id the client gave its logs-subscribe frame, echoed in the ack
         * @param applicationId  as the client named it, echoed in every frame
         * @param targets        the instances to stream - resolved by the caller
         * @param lines          backlog lines per instance
         * @return the subscription id
         */
        std::string Subscribe(const std::weak_ptr<ILogPeer> &client, const std::string &sessionId, const std::string &clientId,
                              const std::string &applicationId, const std::vector<LogTarget> &targets, std::size_t lines);

        /**
         * @brief Ends one subscription of one connection. A connection cannot end another's.
         *
         * @return false when the connection holds no such subscription
         */
        bool Unsubscribe(const std::string &sessionId, const std::string &subscription);

        /**
         * @brief A node's worker has connected (and proven it is that node). Replaces any earlier
         * connection of the same node and sends it every watch the hub holds for the node.
         */
        void RegisterNode(const std::string &node, const std::string &sessionId, const std::weak_ptr<ILogPeer> &peer);

        /**
         * @brief Which node a connection is, or empty if it never said - or said and was refused.
         */
        [[nodiscard]] std::string NodeOf(const std::string &sessionId) const;

        [[nodiscard]] bool NodeConnected(const std::string &node) const;

        /**
         * @brief One batch from a node. Ignored when the watch is unknown (it was just ended - lines
         * cross an unwatch on the wire) or belongs to another node.
         *
         * @return false when @p sessionId is not a node's connection at all - the caller answers
         * with an error, since that is a client speaking a node's part.
         */
        bool OnLogLines(const std::string &sessionId, const Core::WsFrame::LogLines &lines);

        /**
         * @brief A connection has gone: ends its subscriptions and, if it was a node's, forgets the
         * node's connection (its watches stay, see the class comment).
         */
        void CloseSession(const std::string &sessionId);

        /**
         * @brief Watches currently held, over all nodes - for tests and diagnostics.
         */
        [[nodiscard]] std::size_t WatchCount() const;

        [[nodiscard]] std::size_t SubscriptionCount() const;

    private:
        struct Subscription {
            std::string id;
            std::string sessionId;
            std::weak_ptr<ILogPeer> client;
            std::string applicationId;
            std::size_t lines = 0;
            std::vector<LogTarget> targets;
            std::vector<long> tapTokens;
            std::vector<std::string> watchIds;
            // Cleared on unsubscribe, read by tap sinks still in flight: a sink fires with the tap's
            // lock held, which an Unwatch() waits for - but a frame it already posted is past that.
            std::shared_ptr<std::atomic<bool> > active;
        };

        struct Watch {
            std::string id;
            std::string node;
            std::string runtimeName;
            std::string applicationId;
            std::string instanceId;
            std::string host;
            std::set<std::string> subscribers;
            // Subscribers still waiting for the node's backlog - see the class comment.
            std::set<std::string> pending;
            Core::LogRing ring{Core::WsFrame::kMaxLogLines};
            bool backlogComplete = false;
        };

        struct NodePeer {
            std::string sessionId;
            std::weak_ptr<ILogPeer> peer;
        };

        static std::string watchKey(const std::string &node, const std::string &instanceId) { return node + "\n" + instanceId; }

        void sendToNodeLocked(const std::string &node, const std::string &frame) const;
        void sendWatchLocked(const Watch &watch) const;
        void deliverBacklogLocked(const Subscription &subscription, const Watch &watch) const;
        void dropSubscriptionLocked(const std::string &subscriptionId);

        Core::ApplicationLogTap &_tap;
        mutable std::mutex _mutex;
        std::map<std::string, Subscription> _subscriptions;
        std::map<std::string, Watch> _watches;
        std::map<std::string, std::string> _watchByKey;
        std::map<std::string, NodePeer> _nodes;
        std::map<std::string, std::string> _nodeBySession;
    };

}// namespace Euclid::main
