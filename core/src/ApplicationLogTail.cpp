// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// C++ includes
#include <algorithm>
#include <format>

// Euclid includes
#include <euclid/core/ApplicationLogTail.h>
#include <euclid/core/Configuration.h>

namespace Euclid::Core {

    namespace {

        std::string stringOf(const boost::json::object &object, const char *key) {
            const auto *value = object.if_contains(key);
            return value != nullptr && value->is_string() ? std::string(value->as_string()) : std::string{};
        }

    }// namespace

    boost::json::object ToJson(const LogLine &line) {
        return boost::json::object{
                {"timestamp", line.timestamp},
                {"level", line.level},
                {"stream", line.stream},
                {"message", line.message},
        };
    }

    std::optional<LogLine> LogLineFromJson(const boost::json::value &value) {
        if (!value.is_object()) return std::nullopt;
        const auto &object = value.as_object();
        return LogLine{.timestamp = stringOf(object, "timestamp"),
                       .level = stringOf(object, "level"),
                       .stream = stringOf(object, "stream"),
                       .message = stringOf(object, "message")};
    }

    std::string LevelName(const boost::log::trivial::severity_level severity) {
        switch (severity) {
            case boost::log::trivial::trace:
                return "trace";
            case boost::log::trivial::debug:
                return "debug";
            case boost::log::trivial::info:
                return "info";
            case boost::log::trivial::warning:
                return "warning";
            case boost::log::trivial::error:
                return "error";
            case boost::log::trivial::fatal:
                return "fatal";
        }
        return "info";
    }

    std::string LogTimestamp(const std::chrono::system_clock::time_point at) {
        // Milliseconds rather than the clock's own precision: what an application writes is at
        // most that, and a viewer lining up euclid's timestamps with the application's own should
        // not be looking at nine digits on one side and three on the other.
        return std::format("{:%FT%T}Z", std::chrono::floor<std::chrono::milliseconds>(at));
    }

    std::vector<std::vector<LogLine> > ChunkLines(const std::vector<LogLine> &lines, const std::size_t maxBytes) {
        std::vector<std::vector<LogLine> > chunks(1);
        std::size_t bytes = 0;
        for (const auto &line: lines) {
            if (!chunks.back().empty() && bytes + line.message.size() > maxBytes) {
                chunks.emplace_back();
                bytes = 0;
            }
            bytes += line.message.size();
            chunks.back().push_back(line);
        }
        return chunks;
    }

    // ── LogRing ─────────────────────────────────────────────────────────────

    void LogRing::Append(LogLine line) {
        if (_capacity == 0) return;
        if (_lines.size() == _capacity) _lines.pop_front();
        _lines.push_back(std::move(line));
    }

    std::vector<LogLine> LogRing::Tail(const std::size_t lines, const std::size_t maxBytes) const {
        const auto wanted = std::min(lines, _lines.size());
        // Walked from the newest backwards, since it is the newest lines that are asked for and the
        // byte budget is spent on them first.
        std::size_t bytes = 0;
        std::size_t taken = 0;
        for (auto it = _lines.rbegin(); it != _lines.rend() && taken < wanted; ++it) {
            if (bytes + it->message.size() > maxBytes) break;
            bytes += it->message.size();
            ++taken;
        }
        return {_lines.end() - static_cast<std::ptrdiff_t>(taken), _lines.end()};
    }

    // ── ApplicationLogTap ───────────────────────────────────────────────────

    ApplicationLogTap::ApplicationLogTap(const std::size_t capacity, const std::chrono::milliseconds flushInterval, const std::size_t maxBatch,
                                         const std::size_t maxInstances)
        : _capacity(capacity), _flushInterval(flushInterval), _maxBatch(std::max<std::size_t>(1, maxBatch)),
          _maxInstances(std::max<std::size_t>(1, maxInstances)) {}

    ApplicationLogTap::~ApplicationLogTap() {
        {
            std::lock_guard lock(_mutex);
            _stopping = true;
        }
        _wake.notify_all();
        if (_flusher.joinable()) _flusher.join();
    }

    ApplicationLogTap &ApplicationLogTap::instance() {
        const auto &configuration = Configuration::instance();
        // Read once, on first use: the ring's size is not something worth re-reading per line, and
        // a changed setting taking effect on the next start is what every other logging setting
        // does too. Never destroyed: pipe readers are detached threads and may still be appending
        // while static destructors run at exit.
        static auto *tap = new ApplicationLogTap(static_cast<std::size_t>(std::max(0L, configuration.getOr<long>("euclid.logging.tail.lines", 2000))),
                                     std::chrono::milliseconds(std::max(10L, configuration.getOr<long>("euclid.logging.tail.flush-ms", 200))),
                                     static_cast<std::size_t>(std::max(1L, configuration.getOr<long>("euclid.logging.tail.batch-lines", 100))));
        return *tap;
    }

    void ApplicationLogTap::Append(const std::string &runtimeName, const std::string &instanceId, LogLine line) {

        if (line.message.size() > kMaxLineBytes) {
            line.message.resize(kMaxLineBytes);
            line.message += " [truncated]";
        }

        std::lock_guard lock(_mutex);

        // Before the ring: a ring of capacity zero still has watchers, and the line is theirs too.
        // Sinks run under the lock (see the class comment), which is what puts this line after the
        // backlog a concurrent Watch() delivers and before anything appended after it.
        for (auto &[token, watcher]: _watchers) {
            if (watcher.instanceId != instanceId) continue;
            if (watcher.pending.empty()) watcher.oldest = std::chrono::steady_clock::now();
            watcher.pending.push_back(line);
            if (watcher.pending.size() >= _maxBatch) flushLocked(watcher);
        }

        if (_capacity == 0) return;

        auto found = _instances.find(instanceId);
        if (found == _instances.end()) {
            evictLocked();
            found = _instances.emplace(instanceId, Instance{.runtimeName = runtimeName, .ring = LogRing(_capacity)}).first;
        }
        found->second.lastWritten = std::chrono::steady_clock::now();
        found->second.ring.Append(std::move(line));
    }

    void ApplicationLogTap::evictLocked() {
        while (_instances.size() >= _maxInstances) {
            const auto quietest = std::ranges::min_element(_instances, {}, [](const auto &entry) { return entry.second.lastWritten; });
            _instances.erase(quietest);
        }
    }

    long ApplicationLogTap::Watch(const std::string &instanceId, const std::size_t lines, Sink sink) {

        std::lock_guard lock(_mutex);

        std::vector<LogLine> backlog;
        if (const auto found = _instances.find(instanceId); found != _instances.end() && lines > 0) {
            backlog = found->second.ring.Tail(lines, kMaxBacklogBytes);
        }
        const auto chunks = ChunkLines(backlog, kChunkBytes);
        for (std::size_t i = 0; i < chunks.size(); ++i) {
            sink(instanceId, chunks[i], true, i + 1 == chunks.size());
        }

        const auto token = _nextToken++;
        _watchers.emplace(token, Watcher{.instanceId = instanceId, .sink = std::move(sink), .pending = {}, .oldest = {}});
        ensureFlusherLocked();
        return token;
    }

    void ApplicationLogTap::Unwatch(const long token) {
        std::lock_guard lock(_mutex);
        _watchers.erase(token);
    }

    std::size_t ApplicationLogTap::WatchCount() const {
        std::lock_guard lock(_mutex);
        return _watchers.size();
    }

    void ApplicationLogTap::flushLocked(Watcher &watcher) {
        if (watcher.pending.empty()) return;
        auto lines = std::exchange(watcher.pending, {});
        watcher.sink(watcher.instanceId, std::move(lines), false, false);
    }

    void ApplicationLogTap::FlushAll() {
        std::lock_guard lock(_mutex);
        for (auto &[token, watcher]: _watchers) flushLocked(watcher);
    }

    void ApplicationLogTap::ensureFlusherLocked() {
        // Started by the first watch rather than in the constructor: the tap exists in every
        // process that drains a pipe, and one where nobody ever watches should not carry a thread
        // waking five times a second for nothing.
        if (_flusher.joinable()) return;
        _flusher = std::thread([this] { flusherLoop(); });
    }

    void ApplicationLogTap::flusherLoop() {
        std::unique_lock lock(_mutex);
        while (!_stopping) {
            // A quarter of the interval, so a line waits at most about 1.25 intervals - checking
            // exactly at the interval would make the worst case twice it.
            _wake.wait_for(lock, std::max(std::chrono::milliseconds(5), _flushInterval / 4));
            if (_stopping) break;
            const auto now = std::chrono::steady_clock::now();
            for (auto &[token, watcher]: _watchers) {
                if (!watcher.pending.empty() && now - watcher.oldest >= _flushInterval) flushLocked(watcher);
            }
        }
    }

}// namespace Euclid::Core
