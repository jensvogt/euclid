// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#define BOOST_TEST_MODULE JobRunTest
#include <boost/test/unit_test.hpp>

// C++ includes
#include <chrono>
#include <string>

// Euclid includes
#include <euclid/database/Database.h>
#include <euclid/database/entity/eap/JobRun.h>
#include <euclid/database/repository/eap/MongoEapRepository.h>

using Euclid::Database::MongoEapRepository;
using Euclid::Database::Entity::EAP::EndsJobRun;
using Euclid::Database::Entity::EAP::JobRun;

// A job's run history: one row per process, opened by its start and closed by its end, newest
// first - and a row whose end was never heard of closed by the next start of its slot.

namespace {

    using Clock = std::chrono::system_clock;
    using std::chrono::minutes;

    constexpr auto kAccount = "000000000000";
    constexpr auto kNamespace = "development";

    // Whole milliseconds, which is what a BSON date holds: a time with nanoseconds does not
    // compare equal to itself once stored.
    Clock::time_point at(const int minute) {
        return Clock::time_point{std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::hours(490000) + minutes(minute))};
    }

    MongoEapRepository freshRepository() {
        Euclid::Database::Database::instance().initializeMemory();
        return MongoEapRepository{};
    }

    JobRun runOf(const std::string &applicationId, const std::string &instanceId, const Clock::time_point startedAt) {
        JobRun run;
        run.accountId = kAccount;
        run.nameSpace = kNamespace;
        run.applicationId = applicationId;
        run.runtimeName = applicationId;
        run.instanceId = instanceId;
        run.node = "vogje01-desktop";
        run.host = "192.168.178.45";
        run.pid = 4711;
        run.startedAt = startedAt;
        // Far ahead: these runs are dated in the past, and startJobRun() prunes expired rows.
        run.expiresAt = Clock::now() + std::chrono::hours(24);
        return run;
    }

}// namespace

BOOST_AUTO_TEST_CASE(AStartOpensARunAndItsEndClosesIt) {

    auto repository = freshRepository();
    BOOST_REQUIRE(repository.startJobRun(runOf("export", "export-1", at(0))));

    auto runs = repository.listJobRuns(kAccount, kNamespace, "export", 0, 0);
    BOOST_REQUIRE(runs.size() == 1U);
    BOOST_TEST(runs[0].state == "RUNNING");
    BOOST_TEST(!runs[0].endedAt.has_value());
    // Still running: elapsed is the time so far.
    BOOST_TEST(runs[0].elapsedMs(at(3)) == 3L * 60 * 1000);

    BOOST_TEST(repository.finishJobRun("export-1", "COMPLETED", "exit code 0", at(42)));

    runs = repository.listJobRuns(kAccount, kNamespace, "export", 0, 0);
    BOOST_REQUIRE(runs.size() == 1U);
    BOOST_TEST(runs[0].state == "COMPLETED");
    BOOST_TEST(runs[0].exit == "exit code 0");
    BOOST_REQUIRE(runs[0].endedAt.has_value());
    BOOST_TEST((*runs[0].endedAt == at(42)));
    // Finished: elapsed stops at the end, whatever the time now.
    BOOST_TEST(runs[0].elapsedMs(at(500)) == 42L * 60 * 1000);
    BOOST_TEST(runs[0].node == "vogje01-desktop");
    BOOST_TEST(runs[0].pid == 4711L);
}

BOOST_AUTO_TEST_CASE(EachAttemptIsARowOfItsOwn) {

    auto repository = freshRepository();

    // Crashes, is started again in the same slot, and then succeeds.
    std::ignore = repository.startJobRun(runOf("export", "export-1", at(0)));
    std::ignore = repository.finishJobRun("export-1", "CRASHED", "exit code 1", at(1));
    std::ignore = repository.startJobRun(runOf("export", "export-1", at(2)));
    std::ignore = repository.finishJobRun("export-1", "COMPLETED", "exit code 0", at(30));

    const auto runs = repository.listJobRuns(kAccount, kNamespace, "export", 0, 0);
    BOOST_REQUIRE(runs.size() == 2U);
    // Newest first.
    BOOST_TEST(runs[0].state == "COMPLETED");
    BOOST_TEST(runs[1].state == "CRASHED");
    BOOST_TEST(runs[1].exit == "exit code 1");
}

BOOST_AUTO_TEST_CASE(AStartReportedTwiceIsOneRun) {

    auto repository = freshRepository();
    std::ignore = repository.startJobRun(runOf("export", "export-1", at(0)));
    std::ignore = repository.startJobRun(runOf("export", "export-1", at(0)));

    BOOST_TEST(repository.countJobRuns(kAccount, kNamespace, "export") == 1L);
    // And the repeat did not close the run it repeats as LOST.
    BOOST_TEST(repository.listJobRuns(kAccount, kNamespace, "export", 0, 0)[0].state == "RUNNING");
}

BOOST_AUTO_TEST_CASE(ARunWhoseEndWasNeverHeardOfIsLost) {

    auto repository = freshRepository();
    std::ignore = repository.startJobRun(runOf("export", "export-1", at(0)));
    // Its worker went away; the slot reports a new start.
    std::ignore = repository.startJobRun(runOf("export", "export-1", at(60)));

    const auto runs = repository.listJobRuns(kAccount, kNamespace, "export", 0, 0);
    BOOST_REQUIRE(runs.size() == 2U);
    BOOST_TEST(runs[0].state == "RUNNING");
    BOOST_TEST(runs[1].state == "LOST");
    // It ended no later than the slot's next start.
    BOOST_REQUIRE(runs[1].endedAt.has_value());
    BOOST_TEST((*runs[1].endedAt == at(60)));

    // The end that follows closes the new run, not the lost one.
    BOOST_TEST(repository.finishJobRun("export-1", "COMPLETED", "exit code 0", at(70)));
    BOOST_TEST(repository.listJobRuns(kAccount, kNamespace, "export", 0, 0)[1].state == "LOST");
}

BOOST_AUTO_TEST_CASE(AnEndWithNoRunToCloseChangesNothing) {

    auto repository = freshRepository();
    // A run that started before history was kept, or a STOPPED for a job that had already finished.
    BOOST_TEST(!repository.finishJobRun("export-1", "STOPPED", "stopped on request", at(1)));

    std::ignore = repository.startJobRun(runOf("export", "export-1", at(0)));
    std::ignore = repository.finishJobRun("export-1", "COMPLETED", "exit code 0", at(5));
    BOOST_TEST(!repository.finishJobRun("export-1", "STOPPED", "stopped on request", at(6)));
    BOOST_TEST(repository.listJobRuns(kAccount, kNamespace, "export", 0, 0)[0].state == "COMPLETED");
}

BOOST_AUTO_TEST_CASE(RunsAreListedPerApplicationAndPaged) {

    auto repository = freshRepository();
    for (int i = 0; i < 5; ++i) {
        std::ignore = repository.startJobRun(runOf("export", "export-1", at(i * 10)));
        std::ignore = repository.finishJobRun("export-1", "COMPLETED", "exit code 0", at(i * 10 + 5));
    }
    std::ignore = repository.startJobRun(runOf("other", "other-1", at(0)));

    BOOST_TEST(repository.countJobRuns(kAccount, kNamespace, "export") == 5L);
    const auto first = repository.listJobRuns(kAccount, kNamespace, "export", 2, 0);
    const auto third = repository.listJobRuns(kAccount, kNamespace, "export", 2, 2);
    BOOST_REQUIRE(first.size() == 2U);
    BOOST_REQUIRE(third.size() == 1U);
    BOOST_TEST((first[0].startedAt == at(40)));
    BOOST_TEST((third[0].startedAt == at(0)));

    BOOST_TEST(repository.deleteJobRuns(kAccount, kNamespace, "export") == 5L);
    BOOST_TEST(repository.countJobRuns(kAccount, kNamespace, "export") == 0L);
    BOOST_TEST(repository.countJobRuns(kAccount, kNamespace, "other") == 1L);
}

BOOST_AUTO_TEST_CASE(ClearingKeepsTheRunThatIsStillRunning) {

    auto repository = freshRepository();
    BOOST_REQUIRE(repository.startJobRun(runOf("export", "export-1", at(0))));
    BOOST_REQUIRE(repository.finishJobRun("export-1", "COMPLETED", "exit code 0", at(5)));
    BOOST_REQUIRE(repository.startJobRun(runOf("export", "export-2", at(10))));
    BOOST_REQUIRE(repository.finishJobRun("export-2", "CRASHED", "exit code 1", at(11)));
    BOOST_REQUIRE(repository.startJobRun(runOf("export", "export-3", at(20))));
    BOOST_REQUIRE(repository.startJobRun(runOf("other", "other-1", at(0))));
    BOOST_REQUIRE(repository.finishJobRun("other-1", "COMPLETED", "exit code 0", at(1)));

    BOOST_TEST(repository.deleteEndedJobRuns(kAccount, kNamespace, "export") == 2L);

    const auto runs = repository.listJobRuns(kAccount, kNamespace, "export", 0, 0);
    BOOST_REQUIRE(runs.size() == 1U);
    BOOST_TEST(runs[0].instanceId == "export-3");
    BOOST_TEST(runs[0].state == "RUNNING");
    // Another application's history is not touched.
    BOOST_TEST(repository.countJobRuns(kAccount, kNamespace, "other") == 1L);

    // And the kept run can still be closed.
    BOOST_TEST(repository.finishJobRun("export-3", "COMPLETED", "exit code 0", at(25)));
    BOOST_TEST(repository.listJobRuns(kAccount, kNamespace, "export", 0, 0)[0].state == "COMPLETED");
}

BOOST_AUTO_TEST_CASE(OneEndedRunCanBeDeletedByItsId) {

    auto repository = freshRepository();
    BOOST_REQUIRE(repository.startJobRun(runOf("export", "export-1", at(0))));
    BOOST_REQUIRE(repository.finishJobRun("export-1", "CRASHED", "exit code 1", at(1)));
    BOOST_REQUIRE(repository.startJobRun(runOf("export", "export-1", at(5))));
    BOOST_REQUIRE(repository.finishJobRun("export-1", "COMPLETED", "exit code 0", at(6)));
    BOOST_REQUIRE(repository.startJobRun(runOf("export", "export-2", at(10))));

    auto runs = repository.listJobRuns(kAccount, kNamespace, "export", 0, 0);
    BOOST_REQUIRE(runs.size() == 3U);
    const auto running = runs[0].oid;
    const auto completed = runs[1].oid;
    const auto crashed = runs[2].oid;
    BOOST_REQUIRE(!crashed.empty());

    // Found only under its own application, and a runId that is not an object id is no run.
    BOOST_TEST(repository.findJobRun(kAccount, kNamespace, "export", crashed).has_value());
    BOOST_TEST(!repository.findJobRun(kAccount, kNamespace, "other", crashed).has_value());
    BOOST_TEST(!repository.findJobRun(kAccount, kNamespace, "export", "not-an-id").has_value());
    BOOST_TEST(!repository.deleteEndedJobRun(kAccount, kNamespace, "export", "not-an-id"));
    BOOST_TEST(!repository.deleteEndedJobRun(kAccount, kNamespace, "other", crashed));

    // The retry that crashed goes; its sibling under the same instanceId stays.
    BOOST_TEST(repository.deleteEndedJobRun(kAccount, kNamespace, "export", crashed));
    BOOST_TEST(!repository.deleteEndedJobRun(kAccount, kNamespace, "export", crashed));

    // A running one is kept.
    BOOST_TEST(!repository.deleteEndedJobRun(kAccount, kNamespace, "export", running));

    runs = repository.listJobRuns(kAccount, kNamespace, "export", 0, 0);
    BOOST_REQUIRE(runs.size() == 2U);
    BOOST_TEST(runs[0].oid == running);
    BOOST_TEST(runs[1].oid == completed);
}

BOOST_AUTO_TEST_CASE(AWorkerStartClosesItsNodesOpenRunsAsLost) {

    auto repository = freshRepository();
    BOOST_REQUIRE(repository.startJobRun(runOf("export", "export-1", at(0))));
    BOOST_REQUIRE(repository.startJobRun(runOf("import", "import-1", at(1))));
    BOOST_REQUIRE(repository.startJobRun(runOf("report", "report-1", at(2))));
    BOOST_REQUIRE(repository.finishJobRun("report-1", "COMPLETED", "exit code 0", at(3)));
    auto elsewhere = runOf("export", "export-2", at(4));
    elsewhere.node = "raspberrypi";
    BOOST_REQUIRE(repository.startJobRun(elsewhere));

    BOOST_TEST(repository.abandonJobRunsOnNode({.region = "eu-central-1", .accountId = kAccount, .name = "vogje01-desktop"}, at(10), "the worker restarted") == 2L);

    const auto exported = repository.listJobRuns(kAccount, kNamespace, "export", 0, 0);
    BOOST_REQUIRE(exported.size() == 2U);
    // Another node's run is still running; this node's is LOST, ended when the worker started.
    BOOST_TEST(exported[0].node == "raspberrypi");
    BOOST_TEST(exported[0].state == "RUNNING");
    BOOST_TEST(exported[1].state == "LOST");
    BOOST_TEST(exported[1].exit == "the worker restarted");
    BOOST_REQUIRE(exported[1].endedAt.has_value());
    BOOST_TEST((*exported[1].endedAt == at(10)));

    // An ended run keeps how it ended.
    BOOST_TEST(repository.listJobRuns(kAccount, kNamespace, "report", 0, 0)[0].state == "COMPLETED");
    // And a second start finds nothing left to close.
    BOOST_TEST(repository.abandonJobRunsOnNode({.region = "eu-central-1", .accountId = kAccount, .name = "vogje01-desktop"}, at(20), "again") == 0L);
}

BOOST_AUTO_TEST_CASE(OnlyTerminalStatesEndARun) {
    BOOST_TEST(EndsJobRun("COMPLETED"));
    BOOST_TEST(EndsJobRun("CRASHED"));
    BOOST_TEST(EndsJobRun("OOM_KILLED"));
    BOOST_TEST(EndsJobRun("STOPPED"));
    BOOST_TEST(!EndsJobRun("RUNNING"));
    BOOST_TEST(!EndsJobRun("STARTING"));
}
