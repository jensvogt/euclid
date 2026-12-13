// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

// C++ includes
#include <chrono>
#include <memory>
#include <optional>
#include <string>

// Euclid includes
#include <euclid/cli/credentials/Credentials.h>

namespace Euclid::CLI {

    /**
     * @brief A websocket connection to the gateway, authenticated like HttpClient's requests.
     *
     * @par
     * The gateway upgrades any request to a websocket and authenticates the upgrade request exactly
     * as it authenticates an HTTP call (Core::HttpActionServer::Authenticate()). So the upgrade
     * carries what HttpClient would sign a request with - see HttpClient::BuildSignedRequest() - and
     * the same endpoint, CA file and credentials work for both.
     *
     * @par Threading
     * One thread reads: Read() runs the connection's io_context, so every write queued by Send()
     * from any other thread is carried out while that thread waits for the next message. That
     * keeps every operation on the stream on one thread - which is what Beast, and OpenSSL under a
     * TLS stream, require - without a second thread of the connection's own.
     *
     * @par
     * The server pings an idle connection (euclid.gateway.websocket.idle-timeout-seconds) and Beast
     * answers while a read is outstanding, so a connection whose owner sits in Read() stays up
     * however long nothing is said.
     *
     * @author jensvogt47\@gmail.com
     */
    class WsClient {
    public:
        WsClient(std::string endpoint, Credentials::Entry authentication, std::string caCertPath = {});
        ~WsClient();

        WsClient(const WsClient &) = delete;
        WsClient &operator=(const WsClient &) = delete;

        /**
         * @brief Connects and completes the websocket handshake within @p timeout.
         *
         * @throws std::runtime_error saying why - unreachable, TLS refused, or the gateway's answer
         * to the upgrade (an authentication failure arrives as a plain HTTP 401/403).
         */
        void Connect(std::chrono::seconds timeout);

        /**
         * @brief Waits for the next text message, carrying out queued writes meanwhile.
         *
         * @param timeout how long to wait; nothing waits indefinitely
         * @param timedOut set to whether it was the timeout that ended the wait - a read cut short
         *                 by it stays outstanding and the next Read() continues it
         * @return the message, or nothing when the connection has ended (or timed out)
         */
        [[nodiscard]] std::optional<std::string> Read(std::optional<std::chrono::milliseconds> timeout = std::nullopt, bool *timedOut = nullptr);

        /**
         * @brief Queues a text message. Safe from any thread.
         *
         * @param droppable whether the message may be refused when more than maxQueuedBytes are
         *                  already waiting - for traffic whose loss is better than unbounded memory
         * @return false when it was refused, or the connection is not open
         */
        bool Send(std::string text, bool droppable = false);

        /**
         * @brief Closes the connection; a Read() in progress returns nothing. Safe from any thread.
         */
        void Close();

        [[nodiscard]] bool IsOpen() const;

        /**
         * @brief Why the connection ended, once it has.
         */
        [[nodiscard]] std::string LastError() const;

        /**
         * @brief Most bytes queued for writing before droppable messages are refused.
         */
        static constexpr std::size_t kMaxQueuedBytes = 8 * 1024 * 1024;

    private:
        struct Impl;
        std::unique_ptr<Impl> _impl;
    };

}// namespace Euclid::CLI
