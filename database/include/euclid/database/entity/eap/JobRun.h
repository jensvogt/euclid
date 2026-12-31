// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef EUCLID_DATABASE_ENTITY_EAP_JOB_RUN_H
#define EUCLID_DATABASE_ENTITY_EAP_JOB_RUN_H

// C++ includes
#include <chrono>
#include <optional>
#include <string>

// MongoDB includes
#include <bsoncxx/document/value.hpp>
#include <bsoncxx/document/view.hpp>

namespace Euclid::Database::Entity::EAP {

    /**
     * @brief One execution of a JOB application: one process, from its start to its end.
     *
     * @par
     * A process, not a firing of the schedule. A job that crashes is started again in the same
     * slot on the worker's backoff, and each of those attempts is a row of its own - with how it
     * ended - so a run that took three tries reads as two failures and a success, which is what
     * somebody asking "why did last night's export take an hour" needs to see.
     *
     * @par
     * Written by EAP from what the worker reports for the slot (report-node-instance): a start
     * opens a row, the terminal report closes it. The manager decides when a job fires, but only
     * the worker knows when its process started and ended.
     */
    struct JobRun {

        /**
         * @brief Database id, empty until it has been written.
         */
        std::string oid;

        /**
         * @brief Account, namespace and id of the application, which is what the history is
         * listed by.
         */
        std::string accountId;
        std::string nameSpace;
        std::string applicationId;

        /**
         * @brief The name the application runs under: its pool, log channel and data directory.
         */
        std::string runtimeName;

        /**
         * @brief The slot the process ran in. Shared by the attempts of one firing.
         */
        std::string instanceId;

        /**
         * @brief Where it ran: the worker node's name and the address it registered with.
         */
        std::string node;

        /**
         * @brief Which node that was, in full - NodeId::key() - since @ref node, which is what is
         * shown, may be the name of several. Empty on a run from before nodes had a scope.
         */
        std::string nodeKey;

        std::string host;

        /**
         * @brief The process id on that node, -1 if the worker did not say.
         */
        long pid{-1};

        /**
         * @brief When the process was started, as the worker saw it spawn.
         */
        std::chrono::system_clock::time_point startedAt;

        /**
         * @brief When it ended; empty while it is still running.
         */
        std::optional<std::chrono::system_clock::time_point> endedAt;

        /**
         * @brief How it stands: RUNNING, then one of COMPLETED (exited 0), CRASHED (exited
         * otherwise), OOM_KILLED, STOPPED (stopped on request), or LOST - a row still open when the
         * same slot reported a new start, so its end was never heard of.
         */
        std::string state{"RUNNING"};

        /**
         * @brief How the process ended, in the worker's words: "exit code 0", "signal 9 - the
         * kernel's OOM killer (...)". Empty while running, and from a worker too old to send it.
         */
        std::string exit;

        /**
         * @brief When the row is removed by the TTL index.
         */
        std::chrono::system_clock::time_point expiresAt;

        /**
         * @brief Milliseconds from start to end, or to @p now while it is still running.
         *
         * @param now the time to measure an unfinished run to
         * @return the elapsed time, never negative
         */
        [[nodiscard]]
        long elapsedMs(std::chrono::system_clock::time_point now) const;

        [[nodiscard]]
        bsoncxx::document::value toDocument() const;

        [[nodiscard]]
        static JobRun fromDocument(const bsoncxx::document::view &doc);
    };

    /**
     * @brief Whether a reported instance state ends a run, and so closes its row.
     *
     * @param state a state from report-node-instance
     * @return true for COMPLETED, CRASHED, OOM_KILLED and STOPPED
     */
    [[nodiscard]]
    bool EndsJobRun(const std::string &state);

}// namespace Euclid::Database::Entity::EAP

#endif// EUCLID_DATABASE_ENTITY_EAP_JOB_RUN_H
