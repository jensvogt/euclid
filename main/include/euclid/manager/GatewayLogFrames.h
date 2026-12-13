// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

// C++ includes
#include <memory>
#include <optional>
#include <string>

// Boost includes
#include <boost/asio/io_context.hpp>

namespace Euclid::main {

    class IWsSession;

    /**
     * @brief What a websocket session knows about itself that the log frames need.
     */
    struct LogSessionInfo {
        /**
         * @brief This connection, as GatewayLogHub knows it.
         */
        std::string sessionId;
        /**
         * @brief The principal the handshake authenticated - Core::HttpActionServer::Authenticate()'s
         * subject. A logs-subscribe is checked against it as an EAP administrator, a node-hello
         * against the node's registered principal.
         */
        std::string subject;
        std::string accountId;
        std::string region;
        std::string ns;
    };

    /**
     * @brief Whether a frame type is one of the live-log frames HandleLogFrame() takes.
     */
    [[nodiscard]] bool IsLogFrameType(const std::optional<std::string> &type);

    /**
     * @brief One inbound live-log frame: logs-subscribe / logs-unsubscribe from a client,
     * node-hello / log-lines from a worker.
     *
     * @par
     * A subscribe and a hello need the database - who the caller is, whether it may watch, which
     * node runs what - and are posted onto @p ioc so the read loop is not held up by it, like a
     * request frame. log-lines and logs-unsubscribe are in-memory bookkeeping and are handled inline.
     */
    void HandleLogFrame(const std::shared_ptr<IWsSession> &self, boost::asio::io_context &ioc, const LogSessionInfo &info,
                        const std::string &type, const std::string &text);

    /**
     * @brief Ends every subscription of a connection that has gone, and its node registration -
     * posted to @p ioc, never run inline: this is called from a session's destructor, which may
     * itself be running inside GatewayLogHub's lock (see the hub's class comment).
     */
    void CloseLogSession(boost::asio::io_context &ioc, const std::string &sessionId);

}// namespace Euclid::main
