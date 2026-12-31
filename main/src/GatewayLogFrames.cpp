// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Boost includes
#include <boost/asio/post.hpp>
#include <boost/beast/http.hpp>

// Euclid includes
#include <euclid/core/LogStream.h>
#include <euclid/core/SystemUtils.h>
#include <euclid/core/WsFrame.h>
#include <euclid/database/RepositoryFactory.h>
#include <euclid/database/entity/eap/Application.h>
#include <euclid/database/entity/eap/Node.h>
#include <euclid/database/repository/eam/IEamRepository.h>
#include <euclid/manager/GatewayLogFrames.h>
#include <euclid/manager/GatewayLogHub.h>
#include <euclid/manager/GatewayWsSession.h>

namespace Euclid::main {

    namespace http = boost::beast::http;

    namespace {

        // Who the session's principal is, in the account it connected to - Database::ResolveCaller,
        // as every module handler does it, from the headers the upgrade request carried.
        std::optional<Database::Entity::EAM::User> resolveCaller(const LogSessionInfo &info) {
            http::request<http::string_body> req;
            if (!info.accountId.empty()) req.set("x-euclid-account-id", info.accountId);
            if (!info.region.empty()) req.set("x-euclid-region", info.region);
            if (!info.ns.empty()) req.set("x-euclid-namespace", info.ns);
            return Database::ResolveCaller(info.subject, req);
        }

        struct Resolution {
            std::vector<LogTarget> targets;
            unsigned status = 200;
            std::string error;
        };

        // Which instances a logs-subscribe covers and where each runs.
        //
        // Read from the repository rather than asked of EAP over its socket: the gateway is in the
        // manager's process, which already holds the repository (the Controller reconciles from
        // it), and the question is two lookups - the application, then its module row - that EAP
        // would answer from the same place. Going through EAP would add a round trip and an action
        // that exists only for this.
        //
        // The permission is EAP's own: every EAP action that shows an application - list-applications,
        // get-application - is administrator-only (see requireAdmin() in EapServer.cpp), and an
        // application's output shows at least as much as its definition does.
        Resolution resolveTargets(const LogSessionInfo &info, const std::string &applicationId, const std::string &instanceId) {

            const auto user = resolveCaller(info);
            if (!user.has_value()) return {.targets = {}, .status = 401, .error = "No such principal"};

            if (!Database::IsEamAdmin(*Database::RepositoryFactory::instance().eamRepository(), user->userId)) {
                return {.targets = {}, .status = 403, .error = "Administrator privileges required"};
            }

            const auto application = Database::RepositoryFactory::instance().eapRepository()->findApplicationByApplicationId(user->accountId, info.ns, applicationId);
            if (!application.has_value()) return {.targets = {}, .status = 404, .error = "Application not found: " + applicationId};

            const auto runtimeName = Database::Entity::EAP::RuntimeName(*application);
            const auto module = Database::RepositoryFactory::instance().emmRepository()->findByName(runtimeName);

            Resolution resolution;
            if (module.has_value()) {
                const auto localHost = Core::SystemUtils::GetHostName();
                for (const auto &instance: module->instances) {
                    if (!instanceId.empty() && instance.instanceId != instanceId) continue;
                    // assignedTo is the master's decision of where the slot runs - empty for the
                    // manager's own host - and so where its pipes are drained and its ring is kept.
                    // host is what the node reported, for display only.
                    resolution.targets.push_back({.instanceId = instance.instanceId,
                                                  .runtimeName = runtimeName,
                                                  .node = instance.assignedTo,
                                                  .host = !instance.host.empty() ? instance.host
                                                          : instance.assignedTo.empty()
                                                                  ? localHost
                                                                  : Database::Entity::EAP::NodeId::NameOf(instance.assignedTo)});
                }
            }
            if (!instanceId.empty() && resolution.targets.empty()) {
                return {.targets = {}, .status = 404, .error = "Instance " + instanceId + " not found in application " + applicationId};
            }
            return resolution;
        }

        void handleSubscribe(const std::shared_ptr<IWsSession> &self, boost::asio::io_context &ioc, const LogSessionInfo &info, const std::string &text) {
            std::string error;
            auto parsed = Core::WsFrame::ParseLogsSubscribe(text, error);
            if (!parsed) {
                self->PostFrame(Core::WsFrame::BuildErrorFrame("", 400, error));
                return;
            }
            boost::asio::post(ioc, [self, info, request = std::move(*parsed)] {
                try {
                    const auto resolution = resolveTargets(info, request.applicationId, request.instanceId);
                    if (resolution.status != 200) {
                        self->PostFrame(Core::WsFrame::BuildErrorFrame(request.id, resolution.status, resolution.error));
                        return;
                    }
                    const auto subscription = GatewayLogHub::instance().Subscribe(self, info.sessionId, request.id, request.applicationId,
                                                                                  resolution.targets, request.lines);
                    log_debug << "GatewayWsSession: logs subscribed, application: " << request.applicationId
                              << ", instances: " << resolution.targets.size() << ", subscription: " << subscription;
                } catch (const std::exception &e) {
                    log_error << "GatewayWsSession: logs-subscribe failed, application: " << request.applicationId << ", error: " << e.what();
                    self->PostFrame(Core::WsFrame::BuildErrorFrame(request.id, 500, e.what()));
                }
            });
        }

        void handleUnsubscribe(const std::shared_ptr<IWsSession> &self, const LogSessionInfo &info, const std::string &text) {
            std::string error;
            const auto parsed = Core::WsFrame::ParseLogsUnsubscribe(text, error);
            if (!parsed) {
                self->PostFrame(Core::WsFrame::BuildErrorFrame("", 400, error));
                return;
            }
            if (!GatewayLogHub::instance().Unsubscribe(info.sessionId, parsed->subscription)) {
                self->PostFrame(Core::WsFrame::BuildErrorFrame(parsed->id, 404, "No such subscription: " + parsed->subscription));
                return;
            }
            self->PostFrame(Core::WsFrame::BuildLogsUnsubscribedFrame(parsed->id, parsed->subscription));
        }

        // A worker introducing itself. Believed only for the node whose registration this
        // principal owns - the same binding register-node enforces (see handleRegisterNode() in
        // EapServer.cpp) - so a client cannot pose as a node and be sent its watches, nor feed lines
        // into other people's viewers.
        void handleNodeHello(const std::shared_ptr<IWsSession> &self, boost::asio::io_context &ioc, const LogSessionInfo &info, const std::string &text) {
            std::string error;
            auto node = Core::WsFrame::ParseNodeHello(text, error);
            if (!node) {
                self->PostFrame(Core::WsFrame::BuildErrorFrame("", 400, error));
                return;
            }
            boost::asio::post(ioc, [self, info, node = std::move(*node)] {
                try {
                    const auto user = resolveCaller(info);
                    if (!user.has_value()) {
                        self->PostFrame(Core::WsFrame::BuildErrorFrame("", 401, "No such principal"));
                        return;
                    }
                    // The node of this connection's region, account and namespace: the same name in
                    // another is another worker, with other applications' output to send.
                    const auto id = Database::Entity::EAP::NodeId::OfSession(info.region, user->accountId, info.ns, node);
                    const auto registered = Database::RepositoryFactory::instance().eapRepository()->findNode(id);
                    if (!registered.has_value() || registered->principal != user->userId) {
                        log_warning << "GatewayWsSession: node-hello refused, node: " << id.key() << ", principal: " << user->userId;
                        self->PostFrame(Core::WsFrame::BuildErrorFrame("", 403, "Not the principal node '" + node + "' is registered to"));
                        return;
                    }
                    // The ack before the watches RegisterNode() re-sends, so the worker knows it is
                    // accepted before it is asked for anything.
                    self->PostFrame(Core::WsFrame::BuildNodeHelloAckFrame(node));
                    GatewayLogHub::instance().RegisterNode(id.key(), info.sessionId, self);
                } catch (const std::exception &e) {
                    log_error << "GatewayWsSession: node-hello failed, node: " << node << ", error: " << e.what();
                    self->PostFrame(Core::WsFrame::BuildErrorFrame("", 500, e.what()));
                }
            });
        }

        void handleLogLines(const std::shared_ptr<IWsSession> &self, const LogSessionInfo &info, const std::string &text) {
            std::string error;
            const auto parsed = Core::WsFrame::ParseLogLines(text, error);
            if (!parsed) {
                self->PostFrame(Core::WsFrame::BuildErrorFrame("", 400, error));
                return;
            }
            if (!GatewayLogHub::instance().OnLogLines(info.sessionId, *parsed)) {
                self->PostFrame(Core::WsFrame::BuildErrorFrame("", 403, "log-lines is only accepted from a node's connection (send node-hello first)"));
            }
        }

    }// namespace

    bool IsLogFrameType(const std::optional<std::string> &type) {
        return type == "logs-subscribe" || type == "logs-unsubscribe" || type == "node-hello" || type == "log-lines";
    }

    void HandleLogFrame(const std::shared_ptr<IWsSession> &self, boost::asio::io_context &ioc, const LogSessionInfo &info,
                        const std::string &type, const std::string &text) {
        if (type == "logs-subscribe") handleSubscribe(self, ioc, info, text);
        else if (type == "logs-unsubscribe") handleUnsubscribe(self, info, text);
        else if (type == "node-hello") handleNodeHello(self, ioc, info, text);
        else if (type == "log-lines") handleLogLines(self, info, text);
    }

    void CloseLogSession(boost::asio::io_context &ioc, const std::string &sessionId) {
        boost::asio::post(ioc, [sessionId] { GatewayLogHub::instance().CloseSession(sessionId); });
    }

}// namespace Euclid::main
