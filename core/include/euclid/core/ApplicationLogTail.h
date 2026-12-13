// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

// C++ includes
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

// Boost includes
#include <boost/json.hpp>
#include <boost/log/trivial.hpp>

namespace Euclid::Core {

    /**
     * @brief One line of an application instance's output, as a live log viewer shows it.
     *
     * @par
     * Deliberately small and flat - the four things a person looking at a stream of output needs
     * per line - rather than the ECS record LogStream writes to the main log. That record is for
     * the collector; this one crosses a websocket hundreds of times a second while somebody is
     * watching, and is what euclid-cli and the RUI render.
     */
    struct LogLine {

        /**
         * @brief When the line was written: the application's own timestamp when it logged JSON
         * that carried one, otherwise when euclid read the line. ISO 8601, UTC, milliseconds.
         */
        std::string timestamp;

        /**
         * @brief trace, debug, info, warning, error or fatal - see Launch::OutputSeverity() for how
         * a line that said nothing about its own level is given one.
         */
        std::string level;

        /**
         * @brief "stdout" or "stderr" - which pipe it came out of.
         */
        std::string stream;

        /**
         * @brief The line, sanitised (see Launch::SanitizeOutput()); for a JSON record, its message.
         */
        std::string message;

        bool operator==(const LogLine &) const = default;
    };

    /**
     * @brief The wire form of a LogLine: {"timestamp","level","stream","message"}.
     */
    [[nodiscard]] boost::json::object ToJson(const LogLine &line);

    /**
     * @brief The other direction - for a gateway reading what a worker sent. Missing fields are
     * left empty; nothing but a non-object is refused, since a line with no level is still a line.
     */
    [[nodiscard]] std::optional<LogLine> LogLineFromJson(const boost::json::value &value);

    /**
     * @brief The level name a log viewer shows for a Boost.Log severity.
     */
    [[nodiscard]] std::string LevelName(boost::log::trivial::severity_level severity);

    /**
     * @brief A timestamp in the form LogLine::timestamp uses.
     */
    [[nodiscard]] std::string LogTimestamp(std::chrono::system_clock::time_point at);

    /**
     * @brief Splits @p lines, in order, into consecutive pieces of at most @p maxBytes of message
     * text each (a single line longer than that is a piece of its own).
     *
     * @par
     * A backlog of two thousand lines can be megabytes, and both ends of every websocket here cap
     * the size of a single message (euclid.gateway.websocket.max-message-size, 1 MiB by default) -
     * a backlog sent as one frame would have the gateway close the connection it arrived on.
     *
     * @return at least one piece, possibly empty: a caller marks the last piece as the end of a
     * backlog, and an empty backlog still has to say that it has ended.
     */
    [[nodiscard]] std::vector<std::vector<LogLine> > ChunkLines(const std::vector<LogLine> &lines, std::size_t maxBytes);

    /**
     * @brief The last lines an instance wrote, bounded by count.
     *
     * @par
     * Not thread-safe by itself - ApplicationLogTap and the gateway's watches each hold one under
     * a lock of their own.
     */
    class LogRing {
    public:
        explicit LogRing(std::size_t capacity) : _capacity(capacity) {}

        void Append(LogLine line);

        /**
         * @brief The newest @p lines lines, oldest first, further cut from the front until their
         * message text fits in @p maxBytes - so asking for the maximum cannot turn into tens of
         * megabytes when the application happens to write very long lines.
         */
        [[nodiscard]] std::vector<LogLine> Tail(std::size_t lines, std::size_t maxBytes = static_cast<std::size_t>(-1)) const;

        [[nodiscard]] std::size_t Size() const { return _lines.size(); }
        [[nodiscard]] std::size_t Capacity() const { return _capacity; }

    private:
        std::size_t _capacity;
        std::deque<LogLine> _lines;
    };

    /**
     * @brief Every application instance's recent output, held in memory by the process that drains
     * its pipes, and the live feed of what it writes next for whoever is watching.
     *
     * @par Why a ring buffer and not the application's log file
     * The obvious source for "the last 200 lines" is \<euclid.logging.dir\>/\<application\>.log,
     * but that file exists only when euclid.logging.application-files is switched on, and its
     * content is whatever survived the "app" channel's level - which the shipped configuration sets
     * to warning, so an application's ordinary output never reaches it. A viewer that showed
     * nothing until somebody changed both settings and restarted would be a viewer nobody trusts.
     * The ring records every line at every level, before any channel filter, independently of what
     * goes to files and the console - and costs a bounded amount of memory per instance
     * (euclid.logging.tail.lines, 2000 by default) for it, in the process that already holds the
     * pipe.
     *
     * @par Why the tap is in core
     * The manager (for instances it runs itself) and a worker (for the ones placed on its node)
     * drain pipes the same way - both call Launch::EmitOutput() - so recording there covers both
     * with one hook. The gateway lives in the manager's process, so for the manager's own instances
     * it reads this directly; a worker serves the same thing over its connection to the gateway.
     *
     * @par Watching
     * Watch() returns the backlog and registers a sink for what follows under one lock, so not a
     * line falls between the two. Live lines are batched per watch - flushed at maxBatch lines or
     * when the oldest pending line is flushInterval old - because a websocket frame per line from a
     * chatty application is a frame per line on every connection watching it. Nothing is batched,
     * and nothing but the ring is touched, while nobody watches.
     *
     * @par Sinks
     * A sink runs with this object's lock held, on whichever thread produced the line (a pipe
     * reader, or the flusher). It must be quick and must not call back into the tap: serialise,
     * queue, return. That is what keeps the order of what a watcher sees the order the lines were
     * written in, without a second lock.
     *
     * @author jensvogt47\@gmail.com
     */
    class ApplicationLogTap {
    public:

        /**
         * @brief Receives a watch's lines: the backlog first, in one or more calls with backlog set
         * and the last of them with backlogEnd set, then live batches.
         */
        using Sink = std::function<void(const std::string &instanceId, std::vector<LogLine> lines, bool backlog, bool backlogEnd)>;

        /**
         * @param capacity     lines kept per instance
         * @param flushInterval how long a live line may wait for others to share its batch
         * @param maxBatch     lines after which a batch is sent without waiting
         * @param maxInstances instances a ring is kept for; past it the one that has been quiet the
         *                     longest is forgotten. instanceIds are stable per slot, so this only
         *                     comes into play for an installation that has run very many pools.
         */
        ApplicationLogTap(std::size_t capacity, std::chrono::milliseconds flushInterval, std::size_t maxBatch,
                          std::size_t maxInstances = 512);

        ~ApplicationLogTap();

        ApplicationLogTap(const ApplicationLogTap &) = delete;
        ApplicationLogTap &operator=(const ApplicationLogTap &) = delete;

        /**
         * @brief The process-wide tap, sized from euclid.logging.tail.lines (2000; 0 switches the
         * ring off), batched per euclid.logging.tail.flush-ms (200) and .batch-lines (100).
         */
        [[nodiscard]] static ApplicationLogTap &instance();

        /**
         * @brief Records one line of an instance's output and hands it to whoever is watching.
         */
        void Append(const std::string &runtimeName, const std::string &instanceId, LogLine line);

        /**
         * @brief Starts watching one instance: delivers its last @p lines lines (capped at the ring's
         * capacity and at maxBacklogBytes) through @p sink, then everything it writes from now on.
         *
         * @par
         * The instance need not have written anything yet - or be running at all: a watch on an
         * instance that has not started is how a viewer opened before a restart sees the restart.
         *
         * @return a token for Unwatch()
         */
        long Watch(const std::string &instanceId, std::size_t lines, Sink sink);

        /**
         * @brief Stops a watch. Its pending batch is dropped: whoever asked to stop is not waiting
         * for it. Safe to call with a token already removed.
         */
        void Unwatch(long token);

        /**
         * @brief Sends every pending batch now, regardless of age. The flusher's own step, exposed
         * so a test does not have to sleep through flushInterval.
         */
        void FlushAll();

        [[nodiscard]] std::size_t WatchCount() const;

        /**
         * @brief Most message bytes a backlog is allowed to carry, whatever the line count asked.
         */
        static constexpr std::size_t kMaxBacklogBytes = 2 * 1024 * 1024;

        /**
         * @brief Message bytes per backlog frame - see ChunkLines().
         */
        static constexpr std::size_t kChunkBytes = 256 * 1024;

        /**
         * @brief A line longer than this is cut, and says so: one runaway line must not be able to
         * make a ring of two thousand lines a gigabyte.
         */
        static constexpr std::size_t kMaxLineBytes = 16 * 1024;

    private:
        struct Watcher {
            std::string instanceId;
            Sink sink;
            std::vector<LogLine> pending;
            std::chrono::steady_clock::time_point oldest{};
        };

        struct Instance {
            std::string runtimeName;
            LogRing ring;
            std::chrono::steady_clock::time_point lastWritten{};
        };

        void flushLocked(Watcher &watcher);
        void flusherLoop();
        void ensureFlusherLocked();
        void evictLocked();

        const std::size_t _capacity;
        const std::chrono::milliseconds _flushInterval;
        const std::size_t _maxBatch;
        const std::size_t _maxInstances;

        mutable std::mutex _mutex;
        std::map<std::string, Instance> _instances;
        std::map<long, Watcher> _watchers;
        long _nextToken{1};

        std::condition_variable _wake;
        bool _stopping{false};
        std::thread _flusher;
    };

}// namespace Euclid::Core
