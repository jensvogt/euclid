// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#define BOOST_TEST_MODULE ApplicationLogTailTest
#include <boost/test/unit_test.hpp>

// C++ includes
#include <thread>

// Euclid includes
#include <euclid/core/ApplicationLogTail.h>

using namespace Euclid::Core;

namespace {

    LogLine line(const std::string &message) {
        return LogLine{.timestamp = "2026-01-01T00:00:00.000Z", .level = "info", .stream = "stdout", .message = message};
    }

    struct Delivery {
        std::string instanceId;
        std::vector<LogLine> lines;
        bool backlog;
        bool backlogEnd;
    };

    // Collects what a watch delivers. Sinks run under the tap's lock, possibly on the flusher, so
    // the collector has a lock of its own.
    struct Collector {
        std::mutex mutex;
        std::vector<Delivery> deliveries;

        ApplicationLogTap::Sink sink() {
            return [this](const std::string &instanceId, std::vector<LogLine> lines, const bool backlog, const bool backlogEnd) {
                std::lock_guard lock(mutex);
                deliveries.push_back({instanceId, std::move(lines), backlog, backlogEnd});
            };
        }

        std::size_t size() {
            std::lock_guard lock(mutex);
            return deliveries.size();
        }
    };

}// namespace

// ── LogRing ──────────────────────────────────────────────────────────────────

BOOST_AUTO_TEST_CASE(LogRing_KeepsTheNewestLines) {
    LogRing ring(3);
    for (const auto *m: {"a", "b", "c", "d", "e"}) ring.Append(line(m));
    BOOST_CHECK_EQUAL(ring.Size(), 3u);
    const auto tail = ring.Tail(10);
    BOOST_REQUIRE_EQUAL(tail.size(), 3u);
    BOOST_CHECK_EQUAL(tail[0].message, "c");
    BOOST_CHECK_EQUAL(tail[2].message, "e");
}

BOOST_AUTO_TEST_CASE(LogRing_TailIsTheNewestN_OldestFirst) {
    LogRing ring(10);
    for (const auto *m: {"a", "b", "c", "d"}) ring.Append(line(m));
    const auto tail = ring.Tail(2);
    BOOST_REQUIRE_EQUAL(tail.size(), 2u);
    BOOST_CHECK_EQUAL(tail[0].message, "c");
    BOOST_CHECK_EQUAL(tail[1].message, "d");
    BOOST_CHECK(ring.Tail(0).empty());
}

BOOST_AUTO_TEST_CASE(LogRing_TailRespectsTheByteBudget) {
    LogRing ring(10);
    for (const auto *m: {"aaaa", "bbbb", "cccc"}) ring.Append(line(m));
    // Room for two four-byte lines only - the newest two.
    const auto tail = ring.Tail(10, 9);
    BOOST_REQUIRE_EQUAL(tail.size(), 2u);
    BOOST_CHECK_EQUAL(tail[0].message, "bbbb");
}

BOOST_AUTO_TEST_CASE(LogRing_ZeroCapacityKeepsNothing) {
    LogRing ring(0);
    ring.Append(line("a"));
    BOOST_CHECK_EQUAL(ring.Size(), 0u);
}

BOOST_AUTO_TEST_CASE(ChunkLines_SplitsByBytesAndAlwaysAnswersOnePiece) {
    BOOST_CHECK_EQUAL(ChunkLines({}, 10).size(), 1u);
    BOOST_CHECK(ChunkLines({}, 10).front().empty());

    const auto chunks = ChunkLines({line("12345"), line("12345"), line("12345"), line("123456789012")}, 10);
    BOOST_REQUIRE_EQUAL(chunks.size(), 3u);
    BOOST_CHECK_EQUAL(chunks[0].size(), 2u);
    BOOST_CHECK_EQUAL(chunks[1].size(), 1u);
    // Longer than a piece by itself: a piece of its own rather than lost.
    BOOST_CHECK_EQUAL(chunks[2].size(), 1u);
}

BOOST_AUTO_TEST_CASE(LevelName_And_LogTimestamp) {
    BOOST_CHECK_EQUAL(LevelName(boost::log::trivial::warning), "warning");
    BOOST_CHECK_EQUAL(LevelName(boost::log::trivial::debug), "debug");
    const auto at = std::chrono::system_clock::time_point(std::chrono::milliseconds(1767225600123));
    BOOST_CHECK_EQUAL(LogTimestamp(at), "2026-01-01T00:00:00.123Z");
}

// ── ApplicationLogTap ────────────────────────────────────────────────────────

BOOST_AUTO_TEST_CASE(Tap_WatchDeliversBacklogThenEndsIt) {
    ApplicationLogTap tap(100, std::chrono::milliseconds(10'000), 100);
    for (const auto *m: {"a", "b", "c"}) tap.Append("rt", "i-1", line(m));

    Collector collector;
    const auto token = tap.Watch("i-1", 2, collector.sink());

    BOOST_REQUIRE_EQUAL(collector.size(), 1u);
    const auto &backlog = collector.deliveries[0];
    BOOST_CHECK(backlog.backlog);
    BOOST_CHECK(backlog.backlogEnd);
    BOOST_REQUIRE_EQUAL(backlog.lines.size(), 2u);
    BOOST_CHECK_EQUAL(backlog.lines[0].message, "b");
    tap.Unwatch(token);
}

BOOST_AUTO_TEST_CASE(Tap_EmptyBacklogStillEnds) {
    ApplicationLogTap tap(100, std::chrono::milliseconds(10'000), 100);
    Collector collector;
    tap.Watch("never-wrote", 200, collector.sink());
    BOOST_REQUIRE_EQUAL(collector.size(), 1u);
    BOOST_CHECK(collector.deliveries[0].backlogEnd);
    BOOST_CHECK(collector.deliveries[0].lines.empty());
}

BOOST_AUTO_TEST_CASE(Tap_LiveLinesAreBatchedByCount) {
    ApplicationLogTap tap(100, std::chrono::milliseconds(10'000), 3);
    Collector collector;
    tap.Watch("i-1", 0, collector.sink());

    tap.Append("rt", "i-1", line("1"));
    tap.Append("rt", "i-1", line("2"));
    BOOST_CHECK_EQUAL(collector.size(), 1u);// the backlog only
    tap.Append("rt", "i-1", line("3"));
    BOOST_REQUIRE_EQUAL(collector.size(), 2u);
    BOOST_CHECK(!collector.deliveries[1].backlog);
    BOOST_CHECK_EQUAL(collector.deliveries[1].lines.size(), 3u);

    // Another instance's lines are not this watch's.
    tap.Append("rt", "i-2", line("x"));
    tap.FlushAll();
    BOOST_CHECK_EQUAL(collector.size(), 2u);
}

BOOST_AUTO_TEST_CASE(Tap_LiveLinesAreFlushedByAge) {
    ApplicationLogTap tap(100, std::chrono::milliseconds(20), 100);
    Collector collector;
    tap.Watch("i-1", 0, collector.sink());
    tap.Append("rt", "i-1", line("lonely"));

    for (int i = 0; i < 200 && collector.size() < 2; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    BOOST_REQUIRE_EQUAL(collector.size(), 2u);
    BOOST_CHECK_EQUAL(collector.deliveries[1].lines.at(0).message, "lonely");
}

BOOST_AUTO_TEST_CASE(Tap_UnwatchStopsDelivery) {
    ApplicationLogTap tap(100, std::chrono::milliseconds(10'000), 1);
    Collector collector;
    const auto token = tap.Watch("i-1", 0, collector.sink());
    BOOST_CHECK_EQUAL(tap.WatchCount(), 1u);
    tap.Unwatch(token);
    BOOST_CHECK_EQUAL(tap.WatchCount(), 0u);
    tap.Append("rt", "i-1", line("after"));
    BOOST_CHECK_EQUAL(collector.size(), 1u);
}

BOOST_AUTO_TEST_CASE(Tap_OverlongLinesAreCut) {
    ApplicationLogTap tap(10, std::chrono::milliseconds(10'000), 100);
    tap.Append("rt", "i-1", line(std::string(ApplicationLogTap::kMaxLineBytes * 2, 'x')));
    Collector collector;
    tap.Watch("i-1", 1, collector.sink());
    const auto &cut = collector.deliveries.at(0).lines.at(0).message;
    BOOST_CHECK(cut.size() < ApplicationLogTap::kMaxLineBytes + 32);
    BOOST_CHECK(cut.ends_with("[truncated]"));
}

BOOST_AUTO_TEST_CASE(Tap_ForgetsTheQuietestInstanceBeyondItsLimit) {
    ApplicationLogTap tap(10, std::chrono::milliseconds(10'000), 100, 2);
    tap.Append("rt", "old", line("o"));
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    tap.Append("rt", "mid", line("m"));
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    tap.Append("rt", "new", line("n"));

    Collector collector;
    tap.Watch("old", 10, collector.sink());
    tap.Watch("new", 10, collector.sink());
    BOOST_CHECK(collector.deliveries.at(0).lines.empty());
    BOOST_CHECK_EQUAL(collector.deliveries.at(1).lines.size(), 1u);
}
