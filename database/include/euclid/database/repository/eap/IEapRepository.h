// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//
// Created by vogje01 on 9/1/26.
//

#pragma once

// C++ includes
#include <functional>
#include <optional>
#include <string>
#include <vector>

// Euclid includes
#include <euclid/database/entity/eap/Application.h>
#include <euclid/database/entity/eap/JobRun.h>
#include <euclid/database/entity/eap/Node.h>
#include <euclid/database/MatchType.h>

namespace Euclid::Database {

    /**
     * @brief Interface for application repository operations.
     *
     * @par
     * Read by two processes with different needs: the EAP module (the only writer) and
     * euclid-mgr's reconciler, which lists everything to decide which application processes
     * should be running. Unlike a transfer server, an application never reads its own definition
     * back - it is handed what it needs through its environment, so it needs no database access
     * of its own and can be written in any language.
     *
     * @author jensvogt47\@gmail.com
     */
    class IEapRepository {

    public:

        virtual ~IEapRepository() = default;

        /**
         * @brief Creates or updates an application, keyed on applicationId.
         *
         * @param application application to store.
         * @return the stored application.
         */
        virtual Entity::EAP::Application upsertApplication(Entity::EAP::Application &application) = 0;

        /**
         * @brief Finds an application by its ID, within the account and namespace that owns it.
         *
         * @par
         * An applicationId is unique only within (accountId, nameSpace) - the same three fields
         * the unique index is built on - so all three are needed to name one application.
         * Throughout this interface an empty nameSpace means the account's unscoped applications,
         * not "any namespace".
         *
         * @param accountId account the application belongs to.
         * @param nameSpace namespace within accountId the application belongs to.
         * @param applicationId application ID.
         * @return the application, or std::nullopt if no application has that ID there.
         */
        [[nodiscard]]
        virtual std::optional<Entity::EAP::Application> findApplicationByApplicationId(const std::string &accountId, const std::string &nameSpace,
                                                                                       const std::string &applicationId) const = 0;

        /**
         * @brief Finds an application by its ERN.
         *
         * @param ern Euclid resource name.
         * @return the application, or std::nullopt if no application has that ERN.
         */
        [[nodiscard]]
        virtual std::optional<Entity::EAP::Application> findApplicationByErn(const std::string &ern) const = 0;

        /**
         * @brief Finds the application running under a name, wherever it is defined.
         *
         * @par
         * The one lookup that spans the installation, because the name it takes does too: a
         * process pool, a data directory and a unix socket are not partitioned by account or
         * namespace. Used to check a newly issued runtime name is free, and answers for
         * applications from before the field existed as well, which run under their bare id.
         *
         * @param runtimeName the name to look for - see Entity::EAP::RuntimeName().
         * @return the application running under it, or std::nullopt if none is.
         */
        [[nodiscard]]
        virtual std::optional<Entity::EAP::Application> findApplicationByRuntimeName(const std::string &runtimeName) const = 0;

        /**
         * @brief Whether an application with this ID exists in that account and namespace.
         *
         * @param accountId account the application would belong to.
         * @param nameSpace namespace within accountId.
         * @param applicationId application ID.
         * @return true if it exists there.
         */
        [[nodiscard]]
        virtual bool applicationExists(const std::string &accountId, const std::string &nameSpace,
                                       const std::string &applicationId) const = 0;

        /**
         * @brief Lists one namespace's applications, optionally filtered by an ID prefix.
         *
         * @param accountId account whose applications to list.
         * @param nameSpace namespace within accountId whose applications to list.
         * @param prefix only applications whose ID starts with this are returned; empty matches all.
         * @param matchType how prefix is matched against the ID; see MatchType
         * @return matching applications, sorted by ID.
         */
        [[nodiscard]]
        virtual std::vector<Entity::EAP::Application> listApplications(const std::string &accountId, const std::string &nameSpace,
                                                                       const std::string &prefix, MatchType matchType = MatchType::Prefix) const = 0;

        /**
         * @brief Every application in the installation, whatever account or namespace it belongs to.
         *
         * @par
         * For the manager, which runs them all: the processes on a host are not partitioned by
         * account or namespace, and a reconciler that only saw one namespace's applications would
         * tear down every other namespace's as undefined. Nothing serving a request should use
         * this - a caller sees their own namespace, through listApplications() above.
         *
         * @param prefix only applications whose ID starts with this are returned; empty matches all.
         * @param matchType how prefix is matched against the ID; see MatchType
         * @return matching applications, sorted by ID.
         */
        [[nodiscard]]
        virtual std::vector<Entity::EAP::Application> listAllApplications(const std::string &prefix, MatchType matchType = MatchType::Prefix) const = 0;

        /**
         * @brief Number of applications in one namespace of an account.
         *
         * @return the count.
         */
        [[nodiscard]]
        virtual long countApplications(const std::string &accountId, const std::string &nameSpace) const = 0;

        /**
         * @brief Removes an application by its ID.
         *
         * @param accountId account the application belongs to.
         * @param nameSpace namespace within accountId.
         * @param applicationId application ID.
         */
        virtual void deleteApplication(const std::string &accountId, const std::string &nameSpace,
                                       const std::string &applicationId) = 0;

        /**
         * @brief Sets the level an application's own output is logged at.
         *
         * @par
         * Its own method rather than a field set through upsertApplication(), because that stamps
         * the modification date - and the manager restarts an application whose definition changed
         * since it started it. Turning a log down is not a change of definition, and restarting a
         * running application to do it would be a worse cure than the noise.
         *
         * @param accountId account the application belongs to
         * @param nameSpace namespace within accountId
         * @param applicationId application to change
         * @param logLevel level name, or empty to leave the level to the configuration
         * @return true if an application of that name was changed
         */
        virtual bool setApplicationLogLevel(const std::string &accountId, const std::string &nameSpace,
                                            const std::string &applicationId, const std::string &logLevel) = 0;

        /**
         * @brief Changes the instance bounds the autoscaler works within, without restarting.
         *
         * @par
         * Its own method for the reason setApplicationLogLevel() gives, and the consequence is
         * larger here: upsertApplication() stamps the modification date, so scaling an application
         * through it would restart every instance the pool already has. Adding capacity by first
         * taking away what is running is not what anybody asking for more of it wants, and under
         * load it is the worst possible moment for it.
         *
         * @par
         * -1 leaves a bound alone, so a ceiling can be raised without disturbing the floor and the
         * two can be set independently. The manager picks the change up on its next reconcile and
         * scales toward it; nothing is started or stopped here.
         *
         * @param accountId account the application belongs to
         * @param nameSpace namespace within accountId
         * @param applicationId application to scale
         * @param minInstances smallest number of instances to keep running, or -1 to leave it
         * @param maxInstances largest number the autoscaler may run, or -1 to leave it
         * @return true if an application of that name was changed
         */
        virtual bool setApplicationInstances(const std::string &accountId, const std::string &nameSpace,
                                             const std::string &applicationId, long minInstances, long maxInstances) = 0;

        /**
         * @brief Sets an application's per-instance memory limit, without restarting anything.
         *
         * @par
         * By hand rather than through upsertApplication(), which stamps the modification date the
         * manager restarts a pool on - for the reason setApplicationInstances() gives. Instances
         * started from now on get the new limit; restart-application is how running ones do.
         *
         * @param accountId account the application belongs to
         * @param nameSpace namespace within accountId
         * @param applicationId application to change
         * @param memoryLimitMb the limit in MiB, 0 for none, -1 to leave it; already checked by
         * LimitRefusal()
         * @param cpuLimit the limit in cores, 0 for none, negative to leave it; already checked by
         * CpuLimitRefusal()
         * @return true if an application of that name was changed
         */
        virtual bool setApplicationLimits(const std::string &accountId, const std::string &nameSpace,
                                          const std::string &applicationId, long memoryLimitMb, double cpuLimit) = 0;

        /**
         * @brief Rewrites the ERNs applications refer to, for a resource that changed its ERN - a renamed
         * bucket. Only the fields that hold ERNs are written; "modified" is not, since an application whose modification date moves is restarted, and an ERN that names the same bucket under a new name is not a reason to restart anything.
         *
         * @param rewrite given one ERN, returns what it becomes, or std::nullopt to leave it.
         * @return how many applications were changed.
         */
        virtual long repointApplicationResources(const std::function<std::optional<std::string>(const std::string &)> &rewrite) = 0;

        /**
         * @brief Records the resources an application's declaration created.
         *
         * @par
         * The list a full reconcile diffs the next declaration against - see
         * Entity::EAP::Application::infrastructure. Written by hand rather than through
         * upsertApplication(), which stamps "modified" and so restarts the pool: applying a
         * declaration changes nothing about the running processes, and must not look as though it
         * had.
         *
         * @param accountId      account the application belongs to
         * @param nameSpace      namespace within accountId
         * @param applicationId  application to record against
         * @param infrastructure ERNs of what it now owns
         * @return true if an application of that name was changed
         */
        virtual bool setApplicationInfrastructure(const std::string &accountId, const std::string &nameSpace,
                                                  const std::string &applicationId,
                                                  const std::vector<std::string> &infrastructure) = 0;

        /**
         * @brief Stamps an application's modification date, so the manager starts its instances
         * again.
         *
         * @par
         * The whole of what a restart is. The manager records the revision each instance was
         * started with - the modification date as it stood then - and on every reconcile stops a
         * pool whose application has been modified since, then starts it back up from the current
         * definition. That is how a redeploy takes effect, and it is the same mechanism here with
         * nothing to pick up: the definition is untouched, so what comes back is what was running.
         *
         * @par
         * Only that one field, and written by the server rather than sent by it, for the reason
         * setApplicationLogLevel() gives: upsertApplication() writes the whole document from the
         * caller's copy, so restarting through it would also revert anything changed since that
         * copy was read.
         *
         * @param accountId account the application belongs to
         * @param nameSpace namespace within accountId
         * @param applicationId application to restart
         * @return true if an application of that name was stamped
         */
        virtual bool touchApplication(const std::string &accountId, const std::string &nameSpace,
                                      const std::string &applicationId) = 0;

        /**
         * @brief Asks the manager to rebalance an application's instances across the nodes.
         *
         * @par
         * Stamps "rebalanceRequested" with the database's clock, and nothing else: the manager
         * compares it with the last request it acted on - the same way touchApplication() asks for a
         * restart through "modified", but without being a change of definition, so nothing restarts
         * because it was asked.
         *
         * @param accountId account the application belongs to
         * @param nameSpace namespace within accountId
         * @param applicationId application to rebalance
         * @return true if an application of that name was stamped
         */
        virtual bool requestRebalance(const std::string &accountId, const std::string &nameSpace,
                                      const std::string &applicationId) = 0;

        // ── Worker nodes ────────────────────────────────────────────────────────────────────────
        //
        // A node is a host that runs applications euclid placed there and is not the manager's
        // own. These live on the EAP repository because a worker only ever runs EAP applications -
        // see docs/worker-nodes.md §12, which leaves open whether the instance-level half belongs
        // to EMM instead, and says that splitting them later is a rename.

        /**
         * @brief Records a node, or updates the one already registered under that name.
         *
         * @par
         * Idempotent, because registration is what a worker does every time it starts and there is
         * nothing to be gained from a restarted worker being a different node. Its name is what
         * every assignment is written against, so a worker that came back under a new identity
         * would abandon the instances it is still running.
         *
         * @param node the node, identified by its id().
         * @return the node as stored.
         */
        virtual Entity::EAP::Node upsertNode(Entity::EAP::Node &node) = 0;

        /**
         * @brief One node: its name, within its region, account and namespace.
         */
        [[nodiscard]]
        virtual std::optional<Entity::EAP::Node> findNode(const Entity::EAP::NodeId &id) const = 0;

        /**
         * @brief Gives a registration from before nodes had a region and a namespace its scope,
         * so a worker that was running through the upgrade stays the node it was.
         *
         * @par
         * Only the registration of the same account, name and principal, and only while it has no
         * region. Its slots still name it the old way and are the caller's to rewrite.
         *
         * @param id        what the node is from now on.
         * @param principal who is asking; a registration bound to somebody else is left alone.
         * @return true if there was one and it now carries @p id.
         */
        virtual bool adoptNode(const Entity::EAP::NodeId &id, const std::string &principal) = 0;

        /**
         * @brief Every node of an account, for `eap list-nodes` and for placement.
         */
        [[nodiscard]]
        virtual std::vector<Entity::EAP::Node> listNodes(const std::string &accountId) const = 0;

        /**
         * @brief Stamps a node as having been heard from, without rewriting the rest of it.
         *
         * @par
         * The heartbeat half of a renewal. Separate from upsertNode() because it happens on every
         * tick of every worker and must not be a read-modify-write of a document an operator may
         * be draining at the same moment.
         *
         * @param id the node.
         * @param seenAt when it was heard from.
         * @param loadAverage the one-minute load average the node reported, which placement's
         * third tie-break reads. Travels with the heartbeat because it is the same call and the
         * same tick; a separate action for it would be a second request per tick per node for one
         * number.
         * @param memoryTotalMb the machine's installed memory, in MiB. Written only when given.
         * @param memoryUsedMb how much of it is in use, in MiB. Written only when given; a
         * renewal without it clears the stored figure rather than leave a stale one showing.
         * @return false if no node of that name is registered, which is a worker that must
         * register before it renews.
         */
        virtual bool touchNode(const Entity::EAP::NodeId &id,
                               std::chrono::system_clock::time_point seenAt, double loadAverage,
                               std::optional<long> memoryTotalMb, std::optional<long> memoryUsedMb) = 0;

        /**
         * @brief Takes a node out of, or back into, the set new instances may be placed on.
         *
         * @par
         * Draining is not stopping: the node keeps running what it has and keeps renewing, and its
         * instances leave as they are replaced. A node that stopped its work the moment it was
         * drained would make draining an outage, which is the thing it exists to avoid.
         *
         * @return false if no node of that name is registered.
         */
        virtual bool setNodeDrained(const Entity::EAP::NodeId &id, bool drained) = 0;

        /**
         * @brief Removes a node's registration.
         *
         * @par
         * Does not touch the instances assigned to it. They are the lease's business: a node whose
         * record is gone still holds whatever leases it holds until they expire, and removing the
         * registration must not be a way to re-place work on top of processes that are still
         * running. See worker-nodes.md §5.
         */
        virtual bool deleteNode(const Entity::EAP::NodeId &id) = 0;

        // ── Job history ─────────────────────────────────────────────────────────────────────────

        /**
         * @brief Records the start of one job process.
         *
         * @par
         * Idempotent on (instanceId, startedAt): a start reported twice is one run. A run of the
         * same slot that is still open is closed as LOST first, at this start - the slot cannot
         * have two processes, so its end was never reported and this is the latest it can have been.
         *
         * @param run the run, with startedAt, instanceId and the application set
         * @return true if it was written
         */
        virtual bool startJobRun(const Entity::EAP::JobRun &run) = 0;

        /**
         * @brief Closes the open run of a slot: the newest one without an end.
         *
         * @param instanceId the slot
         * @param state      how it ended - see Entity::EAP::JobRun::state
         * @param exit       the worker's words for it, possibly empty
         * @param endedAt    when
         * @return false if the slot had no open run (one that started before history was kept)
         */
        virtual bool finishJobRun(const std::string &instanceId, const std::string &state, const std::string &exit,
                                  std::chrono::system_clock::time_point endedAt) = 0;

        /**
         * @brief One page of an application's runs, newest first.
         *
         * @param pageSize  rows per page; 0 or less is every row
         * @param pageIndex zero-based page
         */
        [[nodiscard]]
        virtual std::vector<Entity::EAP::JobRun> listJobRuns(const std::string &accountId, const std::string &nameSpace,
                                                             const std::string &applicationId, long pageSize, long pageIndex) const = 0;

        /**
         * @brief How many runs an application has on record.
         */
        [[nodiscard]]
        virtual long countJobRuns(const std::string &accountId, const std::string &nameSpace, const std::string &applicationId) const = 0;

        /**
         * @brief Removes an application's runs, for when the application itself is deleted.
         *
         * @return how many were removed
         */
        virtual long deleteJobRuns(const std::string &accountId, const std::string &nameSpace, const std::string &applicationId) = 0;

        /**
         * @brief Removes an application's runs that have ended - COMPLETED, CRASHED, OOM_KILLED,
         *        STOPPED or LOST - and keeps any still RUNNING, for eap clear-job-history.
         *
         * @par
         * A running row is kept so that its end, when the worker reports it, still has a row to
         * close: removed, the run would vanish from the history as if it had never happened.
         *
         * @return how many were removed
         */
        virtual long deleteEndedJobRuns(const std::string &accountId, const std::string &nameSpace, const std::string &applicationId) = 0;

        /**
         * @brief One run of an application, by the runId list-job-runs shows.
         *
         * @return the run, or nothing when there is no such run for this application - including
         *         when runId is not an object id at all
         */
        [[nodiscard]]
        virtual std::optional<Entity::EAP::JobRun> findJobRun(const std::string &accountId, const std::string &nameSpace,
                                                              const std::string &applicationId, const std::string &runId) const = 0;

        /**
         * @brief Removes one run of an application, for eap delete-job-run - only once it has
         *        ended, for the reason deleteEndedJobRuns() keeps a running one.
         *
         * @return whether a run was removed
         */
        virtual bool deleteEndedJobRun(const std::string &accountId, const std::string &nameSpace,
                                       const std::string &applicationId, const std::string &runId) = 0;

        /**
         * @brief Closes every run still open on a node as LOST, for a worker that has just started.
         *
         * @par
         * A worker that starts runs nothing: whatever its previous process ran went with it - its
         * unit's cgroup is stopped with it - or is no longer supervised by anything. Without this a
         * run that was in flight when the worker went down stayed RUNNING until its slot happened to
         * report a new start, and for ever if it never did.
         *
         * @param id        the node
         * @param endedAt   the latest the runs can have ended: now
         * @param exit      what to say about how they ended
         * @return how many runs were closed
         */
        virtual long abandonJobRunsOnNode(const Entity::EAP::NodeId &id,
                                          std::chrono::system_clock::time_point endedAt, const std::string &exit) = 0;
    };

}// namespace Euclid::Database