// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//
// Created by vogje01 on 9/1/26.
//

#pragma once

// Euclid includes
#include <euclid/core/LogStream.h>
#include <euclid/database/Database.h>
#include <euclid/database/repository/eap/IEapRepository.h>
#include <euclid/database/MatchType.h>

namespace Euclid::Database {

    using namespace bsoncxx::builder::basic;

    /**
     * @brief Application MongoDB database.
     *
     * @author jensvogt47\@gmail.com
     */
    class MongoEapRepository final : public IEapRepository {

    public:

        /**
         * @brief Constructor
         */
        explicit MongoEapRepository();

        /**
         * @brief Singleton instance
         */
        static MongoEapRepository &instance() {
            static MongoEapRepository applicationDatabase;
            return applicationDatabase;
        }

        /**
         * @brief Create or update an application
         *
         * @param application application
         * @return stored application
         */
        Entity::EAP::Application upsertApplication(Entity::EAP::Application &application) override;

        /**
         * @brief Find an application by ID, within the account and namespace that owns it
         *
         * @param accountId account the application belongs to
         * @param nameSpace namespace within accountId
         * @param applicationId application ID
         * @return application, if it exists
         */
        [[nodiscard]]
        std::optional<Entity::EAP::Application> findApplicationByApplicationId(const std::string &accountId, const std::string &nameSpace,
                                                                               const std::string &applicationId) const override;

        /**
         * @brief Find an application by ERN
         *
         * @param ern Euclid resource name
         * @return application, if it exists
         */
        [[nodiscard]]
        std::optional<Entity::EAP::Application> findApplicationByErn(const std::string &ern) const override;

        /**
         * @brief Find the application running under a name, wherever it is defined
         *
         * @param runtimeName the name to look for
         * @return application, if one is running under it
         */
        [[nodiscard]]
        std::optional<Entity::EAP::Application> findApplicationByRuntimeName(const std::string &runtimeName) const override;

        /**
         * @brief Whether an application exists in that account and namespace
         *
         * @param accountId account the application would belong to
         * @param nameSpace namespace within accountId
         * @param applicationId application ID
         * @return true if it exists there
         */
        [[nodiscard]]
        bool applicationExists(const std::string &accountId, const std::string &nameSpace,
                               const std::string &applicationId) const override;

        /**
         * @brief List one namespace's applications
         *
         * @param accountId account whose applications to list
         * @param nameSpace namespace within accountId
         * @param prefix application ID prefix filter
         * @return matching applications
         */
        [[nodiscard]]
        std::vector<Entity::EAP::Application> listApplications(const std::string &accountId, const std::string &nameSpace,
                                                               const std::string &prefix, MatchType matchType = MatchType::Prefix) const override;

        /**
         * @brief Every application in the installation - for the manager only
         *
         * @param prefix application ID prefix filter
         * @return matching applications
         */
        [[nodiscard]]
        std::vector<Entity::EAP::Application> listAllApplications(const std::string &prefix, MatchType matchType = MatchType::Prefix) const override;

        /**
         * @brief Count one namespace's applications
         *
         * @return number of applications
         */
        [[nodiscard]]
        long countApplications(const std::string &accountId, const std::string &nameSpace) const override;

        /**
         * @brief Delete an application
         *
         * @param accountId account the application belongs to
         * @param nameSpace namespace within accountId
         * @param applicationId application ID
         */
        void deleteApplication(const std::string &accountId, const std::string &nameSpace,
                               const std::string &applicationId) override;

        /**
         * @brief Sets the level an application's own output is logged at, and nothing else - in
         * particular not the modification date, which the manager reads as a definition change.
         *
         * @param accountId account the application belongs to
         * @param nameSpace namespace within accountId
         * @param applicationId application to change
         * @param logLevel level name, or empty to leave the level to the configuration
         * @return true if an application of that name was changed
         */
        bool setApplicationLogLevel(const std::string &accountId, const std::string &nameSpace,
                                    const std::string &applicationId, const std::string &logLevel) override;


        bool setApplicationInstances(const std::string &accountId, const std::string &nameSpace,
                                     const std::string &applicationId, long minInstances, long maxInstances) override;

        /**
         * @brief See IEapRepository::setApplicationLimits.
         */
        bool setApplicationLimits(const std::string &accountId, const std::string &nameSpace,
                                  const std::string &applicationId, long memoryLimitMb, double cpuLimit) override;

        long repointApplicationResources(const std::function<std::optional<std::string>(const std::string &)> &rewrite) override;


        bool setApplicationInfrastructure(const std::string &accountId, const std::string &nameSpace,
                                          const std::string &applicationId,
                                          const std::vector<std::string> &infrastructure) override;

        /**
         * @brief Stamps the modification date, and nothing else - which the manager reads as a
         * definition change and answers by starting the instances again.
         *
         * @param accountId account the application belongs to
         * @param nameSpace namespace within accountId
         * @param applicationId application to restart
         * @return true if an application of that name was stamped
         */
        bool touchApplication(const std::string &accountId, const std::string &nameSpace,
                              const std::string &applicationId) override;

        /**
         * @brief Stamps "rebalanceRequested" with the database's clock - see the interface.
         */
        bool requestRebalance(const std::string &accountId, const std::string &nameSpace,
                              const std::string &applicationId) override;

        // ── Worker nodes ────────────────────────────────────────────────────────────────────────

        Entity::EAP::Node upsertNode(Entity::EAP::Node &node) override;

        [[nodiscard]]
        std::optional<Entity::EAP::Node> findNodeByName(const std::string &accountId, const std::string &name) const override;

        [[nodiscard]]
        std::vector<Entity::EAP::Node> listNodes(const std::string &accountId) const override;

        bool touchNode(const std::string &accountId, const std::string &name,
                       std::chrono::system_clock::time_point seenAt, double loadAverage,
                       std::optional<long> memoryTotalMb, std::optional<long> memoryUsedMb) override;

        bool setNodeDrained(const std::string &accountId, const std::string &name, bool drained) override;

        bool deleteNode(const std::string &accountId, const std::string &name) override;

        // ── Job history ─────────────────────────────────────────────────────────────────────────

        bool startJobRun(const Entity::EAP::JobRun &run) override;

        bool finishJobRun(const std::string &instanceId, const std::string &state, const std::string &exit,
                          std::chrono::system_clock::time_point endedAt) override;

        [[nodiscard]]
        std::vector<Entity::EAP::JobRun> listJobRuns(const std::string &accountId, const std::string &nameSpace,
                                                     const std::string &applicationId, long pageSize, long pageIndex) const override;

        [[nodiscard]]
        long countJobRuns(const std::string &accountId, const std::string &nameSpace, const std::string &applicationId) const override;

        long deleteJobRuns(const std::string &accountId, const std::string &nameSpace, const std::string &applicationId) override;

        long deleteEndedJobRuns(const std::string &accountId, const std::string &nameSpace, const std::string &applicationId) override;

        [[nodiscard]]
        std::optional<Entity::EAP::JobRun> findJobRun(const std::string &accountId, const std::string &nameSpace,
                                                      const std::string &applicationId, const std::string &runId) const override;

        bool deleteEndedJobRun(const std::string &accountId, const std::string &nameSpace,
                               const std::string &applicationId, const std::string &runId) override;

        long abandonJobRunsOnNode(const std::string &accountId, const std::string &node,
                                  std::chrono::system_clock::time_point endedAt, const std::string &exit) override;

    private:

        /**
         * @brief Collection name for job runs.
         *
         * @par
         * Its own collection, expired by a TTL index on expiresAt: a nightly job adds a row a day
         * for ever, which on the application document would grow it without bound.
         */
        static constexpr auto JOB_RUN_COLLECTION = "eap_job_run";

        /**
         * @brief The filter that picks exactly one node.
         */
        [[nodiscard]]
        static bsoncxx::document::value nodeFilter(const std::string &accountId, const std::string &name);

        /**
         * @brief Collection name for worker nodes.
         *
         * @par
         * Its own collection rather than a field on the application: a node outlives every
         * application placed on it, and is registered before any of them exists.
         */
        static constexpr auto NODE_COLLECTION = "eap_node";

        /**
         * @brief The filter that picks exactly one application.
         */
        [[nodiscard]]
        static bsoncxx::document::value applicationFilter(const std::string &accountId, const std::string &nameSpace,
                                                          const std::string &applicationId);

        /**
         * @brief Collection name
         */
        static constexpr auto COLLECTION = "eap_application";

        /**
         * @brief Creates the indexes required for efficient application queries, if they do not already exist.
         */
        static void ensureIndexes();
    };

}// namespace Euclid::Database
