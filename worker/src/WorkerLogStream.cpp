// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// C++ includes
#include <algorithm>
#include <chrono>

// Euclid includes
#include <WorkerLogStream.h>
#include <euclid/core/ApplicationLogTail.h>
#include <euclid/core/Configuration.h>
#include <euclid/core/LogStream.h>
#include <euclid/core/WsFrame.h>

namespace Euclid::Worker {

    LogStreamer::LogStreamer(std::string endpoint, CLI::Credentials::Entry credentials, std::string caCertPath, std::string nodeName)
        : _endpoint(std::move(endpoint)), _credentials(std::move(credentials)), _caCertPath(std::move(caCertPath)), _nodeName(std::move(nodeName)) {}

    LogStreamer::~LogStreamer() {
        Stop();
    }

    void LogStreamer::Start() {
        if (!Core::Configuration::instance().getOr<bool>("euclid.worker.log-stream.enabled", true)) {
            log_info << "Live log streaming switched off (euclid.worker.log-stream.enabled)";
            return;
        }
        if (_thread.joinable()) return;
        _stopping = false;
        _thread = std::thread([this] { run(); });
    }

    void LogStreamer::Stop() {
        _stopping = true;
        {
            std::lock_guard lock(_mutex);
            if (_client) _client->Close();
        }
        if (_thread.joinable()) _thread.join();
        UnwatchAll();
    }

    std::size_t LogStreamer::WatchCount() const {
        std::lock_guard lock(_mutex);
        return _watches.size();
    }

    void LogStreamer::UnwatchAll() {
        std::map<std::string, long> watches;
        {
            std::lock_guard lock(_mutex);
            watches = std::exchange(_watches, {});
        }
        for (const auto &[id, token]: watches) Core::ApplicationLogTap::instance().Unwatch(token);
    }

    void LogStreamer::HandleFrame(const std::string &text, const std::function<bool(std::string, bool)> &send) {

        const auto type = Core::WsFrame::FrameType(text);
        std::string error;

        if (type == "log-watch") {
            const auto watch = Core::WsFrame::ParseLogWatch(text, error);
            if (!watch) {
                log_warning << "Log stream: malformed log-watch from the gateway: " << error;
                return;
            }
            // A re-sent watch (the gateway does that after a reconnect) replaces the old one rather
            // than streaming the instance twice.
            long previous = 0;
            {
                std::lock_guard lock(_mutex);
                if (const auto found = _watches.find(watch->watch); found != _watches.end()) previous = found->second;
            }
            if (previous != 0) Core::ApplicationLogTap::instance().Unwatch(previous);

            // Runs under the tap's lock - so: serialise, queue, return. A backlog is sent whatever
            // the queue holds, since the gateway is holding clients until it ends; a live batch is
            // dropped when the connection is that far behind, rather than growing without bound.
            auto sink = [send, id = watch->watch](const std::string &instanceId, std::vector<Core::LogLine> lines, const bool backlog, const bool backlogEnd) {
                send(Core::WsFrame::BuildLogLinesFrame({.watch = id, .instanceId = instanceId, .backlog = backlog, .backlogEnd = backlogEnd, .entries = std::move(lines)}),
                     !backlog);
            };
            const auto token = Core::ApplicationLogTap::instance().Watch(watch->instanceId, watch->lines, std::move(sink));
            {
                std::lock_guard lock(_mutex);
                _watches[watch->watch] = token;
            }
            log_debug << "Log stream: watching instance " << watch->instanceId << " of " << watch->applicationId << ", watch: " << watch->watch;
            return;
        }

        if (type == "log-unwatch") {
            const auto watch = Core::WsFrame::ParseLogUnwatch(text, error);
            if (!watch) return;
            long token = 0;
            {
                std::lock_guard lock(_mutex);
                if (const auto found = _watches.find(*watch); found != _watches.end()) {
                    token = found->second;
                    _watches.erase(found);
                }
            }
            if (token != 0) Core::ApplicationLogTap::instance().Unwatch(token);
            log_debug << "Log stream: watch ended: " << *watch;
            return;
        }

        if (type == "error") {
            log_warning << "Log stream: the gateway answered with an error: " << text;
        }
        // node-hello-ack, lag and anything newer: nothing to do.
    }

    void LogStreamer::run() {

        constexpr auto kMaxBackoff = std::chrono::seconds(60);
        auto backoff = std::chrono::seconds(1);

        while (!_stopping) {

            auto client = std::make_shared<CLI::WsClient>(_endpoint, _credentials, _caCertPath);
            bool helloAcked = false;
            try {
                client->Connect(std::chrono::seconds(30));
                {
                    std::lock_guard lock(_mutex);
                    _client = client;
                }
                if (_stopping) break;
                client->Send(Core::WsFrame::BuildNodeHelloFrame(_nodeName));

                const auto send = [weak = std::weak_ptr(client)](std::string frame, const bool droppable) {
                    const auto open = weak.lock();
                    return open && open->Send(std::move(frame), droppable);
                };

                while (!_stopping) {
                    const auto frame = client->Read();
                    if (!frame) break;
                    if (!helloAcked && Core::WsFrame::FrameType(*frame) == "node-hello-ack") {
                        helloAcked = true;
                        backoff = std::chrono::seconds(1);
                        log_info << "Live log streaming connected to " << _endpoint << ", node: " << _nodeName;
                        continue;
                    }
                    if (!helloAcked && Core::WsFrame::FrameType(*frame) == "error") {
                        // Refused as this node: retrying at once will be refused again.
                        log_warning << "Live log streaming refused by the gateway: " << *frame;
                        client->Close();
                        break;
                    }
                    HandleFrame(*frame, send);
                }
                if (!_stopping) log_info << "Live log streaming disconnected: " << client->LastError();
            } catch (const std::exception &e) {
                log_warning << "Live log streaming could not connect to " << _endpoint << ": " << e.what();
            }

            {
                std::lock_guard lock(_mutex);
                _client.reset();
            }
            // Whatever was being watched went with the connection; the gateway asks again.
            UnwatchAll();

            for (auto slept = std::chrono::milliseconds(0); slept < backoff && !_stopping; slept += std::chrono::milliseconds(200)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
            backoff = std::min(backoff * 2, kMaxBackoff);
        }
    }

}// namespace Euclid::Worker
