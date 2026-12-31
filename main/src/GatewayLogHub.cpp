// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// C++ includes
#include <algorithm>

// Euclid includes
#include <euclid/core/LogStream.h>
#include <euclid/core/UuidUtils.h>
#include <euclid/manager/GatewayLogHub.h>
#include <euclid/database/entity/eap/Node.h>

namespace Euclid::main {

    GatewayLogHub::GatewayLogHub(Core::ApplicationLogTap &tap) : _tap(tap) {}

    GatewayLogHub &GatewayLogHub::instance() {
        // Never destroyed, like the tap it reads: sessions post their cleanup to the io_context,
        // which can still be running it while static destructors run at exit.
        static auto *hub = new GatewayLogHub(Core::ApplicationLogTap::instance());
        return *hub;
    }

    std::string GatewayLogHub::Subscribe(const std::weak_ptr<ILogPeer> &client, const std::string &sessionId, const std::string &clientId,
                                         const std::string &applicationId, const std::vector<LogTarget> &targets, const std::size_t lines) {

        std::lock_guard lock(_mutex);

        Subscription subscription{.id = Core::UuidUtils::CreateRandomUuid(),
                                  .sessionId = sessionId,
                                  .client = client,
                                  .applicationId = applicationId,
                                  .lines = std::min(lines, Core::WsFrame::kMaxLogLines),
                                  .targets = targets,
                                  .tapTokens = {},
                                  .watchIds = {},
                                  .active = std::make_shared<std::atomic<bool> >(true)};

        // The ack first, and with the lock held: nothing below may reach the client ahead of it.
        std::vector<Core::WsFrame::LogTargetInfo> listed;
        for (const auto &target: targets) {
            listed.push_back({.instanceId = target.instanceId,
                              .node = Database::Entity::EAP::NodeId::NameOf(target.node),
                              .host = target.host,
                              .available = target.node.empty() || _nodes.contains(target.node)});
        }
        if (const auto peer = client.lock()) {
            peer->PostFrame(Core::WsFrame::BuildLogsAckFrame(clientId, subscription.id, applicationId, listed));
        }

        for (const auto &target: targets) {

            if (target.node.empty()) {
                // In this process: the tap delivers the backlog from inside Watch() and live batches
                // after it, through a sink that needs nothing from the hub - see the class comment
                // on locking.
                const Core::WsFrame::LogFrameSource source{.subscription = subscription.id,
                                                           .applicationId = applicationId,
                                                           .instanceId = target.instanceId,
                                                           .node = Database::Entity::EAP::NodeId::NameOf(target.node),
                                                           .host = target.host};
                auto sink = [client, source, active = subscription.active](const std::string &, std::vector<Core::LogLine> batch,
                                                                            const bool backlog, const bool backlogEnd) {
                    if (!active->load()) return;
                    const auto peer = client.lock();
                    if (!peer) return;
                    // A backlog must arrive whole - the client is waiting for its end; a live batch
                    // may be dropped by a connection that is not keeping up, which it is told about.
                    auto frame = Core::WsFrame::BuildLogFrame(source, backlog, backlogEnd, batch);
                    if (backlog) peer->PostFrame(std::move(frame));
                    else peer->PostEvent(std::move(frame));
                };
                subscription.tapTokens.push_back(_tap.Watch(target.instanceId, subscription.lines, std::move(sink)));
                continue;
            }

            const auto key = watchKey(target.node, target.instanceId);
            auto existing = _watchByKey.find(key);
            if (existing == _watchByKey.end()) {
                Watch watch;
                watch.id = Core::UuidUtils::CreateRandomUuid();
                watch.node = target.node;
                watch.runtimeName = target.runtimeName;
                watch.applicationId = applicationId;
                watch.instanceId = target.instanceId;
                watch.host = target.host;
                existing = _watchByKey.emplace(key, watch.id).first;
                const auto &stored = _watches.emplace(watch.id, std::move(watch)).first->second;
                // Not connected: sent by RegisterNode() when it is.
                sendWatchLocked(stored);
                log_debug << "GatewayLogHub: watch started, node: " << target.node << ", instance: " << target.instanceId;
            }

            auto &watch = _watches.at(existing->second);
            watch.subscribers.insert(subscription.id);
            subscription.watchIds.push_back(watch.id);
            if (watch.backlogComplete) deliverBacklogLocked(subscription, watch);
            else watch.pending.insert(subscription.id);
        }

        auto id = subscription.id;
        _subscriptions.emplace(id, std::move(subscription));
        return id;
    }

    bool GatewayLogHub::Unsubscribe(const std::string &sessionId, const std::string &subscription) {
        std::lock_guard lock(_mutex);
        const auto found = _subscriptions.find(subscription);
        if (found == _subscriptions.end() || found->second.sessionId != sessionId) return false;
        dropSubscriptionLocked(subscription);
        return true;
    }

    void GatewayLogHub::dropSubscriptionLocked(const std::string &subscriptionId) {

        const auto found = _subscriptions.find(subscriptionId);
        if (found == _subscriptions.end()) return;
        auto &subscription = found->second;

        subscription.active->store(false);
        for (const auto token: subscription.tapTokens) _tap.Unwatch(token);

        for (const auto &watchId: subscription.watchIds) {
            const auto watch = _watches.find(watchId);
            if (watch == _watches.end()) continue;
            watch->second.subscribers.erase(subscriptionId);
            watch->second.pending.erase(subscriptionId);
            if (!watch->second.subscribers.empty()) continue;

            // The last one watching: the node stops sending, and the ring goes with the watch - a
            // later subscriber asks the node afresh, which has kept its own.
            sendToNodeLocked(watch->second.node, Core::WsFrame::BuildLogUnwatchFrame(watchId));
            log_debug << "GatewayLogHub: watch ended, node: " << watch->second.node << ", instance: " << watch->second.instanceId;
            _watchByKey.erase(watchKey(watch->second.node, watch->second.instanceId));
            _watches.erase(watch);
        }

        _subscriptions.erase(found);
    }

    void GatewayLogHub::RegisterNode(const std::string &node, const std::string &sessionId, const std::weak_ptr<ILogPeer> &peer) {
        std::lock_guard lock(_mutex);

        // A worker that reconnects before the gateway has noticed its old connection die: the new
        // one is the one that works, and the old one's frames are no longer the node's.
        if (const auto previous = _nodes.find(node); previous != _nodes.end() && previous->second.sessionId != sessionId) {
            _nodeBySession.erase(previous->second.sessionId);
        }
        _nodes[node] = NodePeer{.sessionId = sessionId, .peer = peer};
        _nodeBySession[sessionId] = node;

        for (const auto &[id, watch]: _watches) {
            if (watch.node == node) sendWatchLocked(watch);
        }
        log_info << "GatewayLogHub: node connected for log streaming, node: " << node;
    }

    std::string GatewayLogHub::NodeOf(const std::string &sessionId) const {
        std::lock_guard lock(_mutex);
        const auto found = _nodeBySession.find(sessionId);
        return found == _nodeBySession.end() ? std::string{} : found->second;
    }

    bool GatewayLogHub::NodeConnected(const std::string &node) const {
        std::lock_guard lock(_mutex);
        return _nodes.contains(node);
    }

    bool GatewayLogHub::OnLogLines(const std::string &sessionId, const Core::WsFrame::LogLines &lines) {

        std::lock_guard lock(_mutex);

        const auto node = _nodeBySession.find(sessionId);
        if (node == _nodeBySession.end()) return false;

        const auto found = _watches.find(lines.watch);
        // Lines for a watch just ended cross the unwatch on the wire; and a node may only speak
        // for its own watches, whatever id it puts in a frame.
        if (found == _watches.end() || found->second.node != node->second) return true;
        auto &watch = found->second;

        for (const auto &line: lines.entries) watch.ring.Append(line);

        if (lines.backlog) {
            if (!lines.backlogEnd) return true;
            // Everything the node had is in the ring now - and the ring is what pending subscribers
            // are served from, each with as many lines as it asked for.
            watch.backlogComplete = true;
            for (const auto &subscriptionId: std::exchange(watch.pending, {})) {
                if (const auto subscription = _subscriptions.find(subscriptionId); subscription != _subscriptions.end()) {
                    deliverBacklogLocked(subscription->second, watch);
                }
            }
            return true;
        }

        if (lines.entries.empty()) return true;
        for (const auto &subscriptionId: watch.subscribers) {
            // Still waiting for a backlog: these lines are in the ring and reach it as part of that.
            if (watch.pending.contains(subscriptionId)) continue;
            const auto subscription = _subscriptions.find(subscriptionId);
            if (subscription == _subscriptions.end()) continue;
            if (const auto peer = subscription->second.client.lock()) {
                peer->PostEvent(Core::WsFrame::BuildLogFrame({.subscription = subscriptionId,
                                                              .applicationId = subscription->second.applicationId,
                                                              .instanceId = watch.instanceId,
                                                              .node = Database::Entity::EAP::NodeId::NameOf(watch.node),
                                                              .host = watch.host},
                                                             false, false, lines.entries));
            }
        }
        return true;
    }

    void GatewayLogHub::CloseSession(const std::string &sessionId) {
        std::lock_guard lock(_mutex);

        std::vector<std::string> owned;
        for (const auto &[id, subscription]: _subscriptions) {
            if (subscription.sessionId == sessionId) owned.push_back(id);
        }
        for (const auto &id: owned) dropSubscriptionLocked(id);

        if (const auto node = _nodeBySession.find(sessionId); node != _nodeBySession.end()) {
            if (const auto peer = _nodes.find(node->second); peer != _nodes.end() && peer->second.sessionId == sessionId) {
                _nodes.erase(peer);
                log_info << "GatewayLogHub: node disconnected from log streaming, node: " << node->second;
            }
            _nodeBySession.erase(node);
        }
    }

    std::size_t GatewayLogHub::WatchCount() const {
        std::lock_guard lock(_mutex);
        return _watches.size();
    }

    std::size_t GatewayLogHub::SubscriptionCount() const {
        std::lock_guard lock(_mutex);
        return _subscriptions.size();
    }

    void GatewayLogHub::sendToNodeLocked(const std::string &node, const std::string &frame) const {
        const auto found = _nodes.find(node);
        if (found == _nodes.end()) return;
        if (const auto peer = found->second.peer.lock()) peer->PostFrame(frame);
    }

    void GatewayLogHub::sendWatchLocked(const Watch &watch) const {
        // The full backlog the first time, so any later subscriber can be served from the ring;
        // none on a re-send after a reconnect once it has arrived - see the class comment.
        sendToNodeLocked(watch.node, Core::WsFrame::BuildLogWatchFrame({.watch = watch.id,
                                                                        .applicationId = watch.applicationId,
                                                                        .runtimeName = watch.runtimeName,
                                                                        .instanceId = watch.instanceId,
                                                                        .lines = watch.backlogComplete ? 0 : Core::WsFrame::kMaxLogLines}));
    }

    void GatewayLogHub::deliverBacklogLocked(const Subscription &subscription, const Watch &watch) const {
        const auto peer = subscription.client.lock();
        if (!peer) return;
        const Core::WsFrame::LogFrameSource source{.subscription = subscription.id,
                                                   .applicationId = subscription.applicationId,
                                                   .instanceId = watch.instanceId,
                                                   .node = Database::Entity::EAP::NodeId::NameOf(watch.node),
                                                   .host = watch.host};
        const auto chunks = Core::ChunkLines(watch.ring.Tail(subscription.lines, Core::ApplicationLogTap::kMaxBacklogBytes),
                                             Core::ApplicationLogTap::kChunkBytes);
        for (std::size_t i = 0; i < chunks.size(); ++i) {
            peer->PostFrame(Core::WsFrame::BuildLogFrame(source, true, i + 1 == chunks.size(), chunks[i]));
        }
    }

}// namespace Euclid::main
