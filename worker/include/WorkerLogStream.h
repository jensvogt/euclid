// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

// C++ includes
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

// Euclid includes
#include <euclid/cli/credentials/Credentials.h>
#include <euclid/cli/http/WsClient.h>

namespace Euclid::Worker {

    /**
     * @brief This node's end of live application log streaming: one outbound websocket to the
     * gateway, over which the gateway asks for exactly the instances somebody is watching.
     *
     * @par Why outbound, and why one
     * Nothing connects to a worker - it is an HTTP client of the master and may sit behind NAT or a
     * firewall that only lets it out - so the gateway cannot ask a node for anything except over a
     * connection the node opened. One connection, to the same endpoint with the same credentials
     * the node already posts to, carries every watch; the gateway multiplexes clients onto it (see
     * main's GatewayLogHub), so ten people watching one instance cost the node one stream.
     *
     * @par Cost when nobody watches
     * The connection is idle - the gateway pings it now and then - and no line is serialised or
     * sent. Lines are always recorded in Core::ApplicationLogTap's ring (that is the backlog a watch
     * starts with), which is a lock and a deque push per line whether or not this exists.
     *
     * @par Independence from the renew loop
     * A thread of its own, a connection of its own: connecting, reconnecting and streaming never
     * hold up register-node/renew-node, whose lease a slow gateway websocket must not be able to
     * cost the node. A failure here only logs and retries with backoff (1 s doubling to 60 s).
     *
     * @par Protocol
     * After connecting it sends node-hello and waits for node-hello-ack - the gateway checks that
     * this session's principal is the one the node is registered to. Then: log-watch starts a
     * Core::ApplicationLogTap watch whose batches go back as log-lines; log-unwatch ends it. A lost
     * connection ends every watch here; the gateway re-sends the ones still wanted when the node
     * is back.
     *
     * @author jensvogt47\@gmail.com
     */
    class LogStreamer {
    public:
        LogStreamer(std::string endpoint, CLI::Credentials::Entry credentials, std::string caCertPath, std::string nodeName);
        ~LogStreamer();

        LogStreamer(const LogStreamer &) = delete;
        LogStreamer &operator=(const LogStreamer &) = delete;

        /**
         * @brief Starts the connection thread. Does nothing when euclid.worker.log-stream.enabled is false.
         */
        void Start();

        /**
         * @brief Closes the connection and joins the thread; ends every watch.
         */
        void Stop();

        /**
         * @brief Handles one frame from the gateway - public for the tests, which drive it without
         * a socket through the send function given here.
         *
         * @param send how to answer; must be safe to call from any thread
         */
        void HandleFrame(const std::string &text, const std::function<bool(std::string, bool)> &send);

        /**
         * @brief Ends every watch - what a lost connection means.
         */
        void UnwatchAll();

        [[nodiscard]] std::size_t WatchCount() const;

    private:
        void run();

        std::string _endpoint;
        CLI::Credentials::Entry _credentials;
        std::string _caCertPath;
        std::string _nodeName;

        std::atomic<bool> _stopping{false};
        std::thread _thread;

        mutable std::mutex _mutex;
        // The connection now open, for Stop() to close.
        std::shared_ptr<CLI::WsClient> _client;
        // Gateway watch id -> Core::ApplicationLogTap token.
        std::map<std::string, long> _watches;
    };

}// namespace Euclid::Worker
