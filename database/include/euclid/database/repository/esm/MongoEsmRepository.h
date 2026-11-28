// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//
// Created by vogje01 on 8/20/26.
//

#pragma once

// C++ standard includes
#include <string>

// Euclid includes
#include <euclid/core/LogStream.h>
#include <euclid/database/Database.h>
#include <euclid/database/MatchType.h>
#include <euclid/database/repository/esm/IEsmRepository.h>

namespace Euclid::Database {

    using namespace bsoncxx::builder::basic;

    /**
     * @brief Storage MongoDB database.
     *
     * @author jensvogt47\@gmail.com
     */
    class MongoEsmRepository final : public IEsmRepository {

    public:

        /**
         * @brief Constructor
         */
        explicit MongoEsmRepository();

        /**
         * @brief Singleton instance
         */
        static MongoEsmRepository &instance() {
            static MongoEsmRepository storageDatabase;
            return storageDatabase;
        }

        /**
         * @brief Update or insert a bucket
         *
         * @param bucket bucket entity
         */
        Entity::ESM::Bucket upsertBucket(Entity::ESM::Bucket &bucket) override;

        void adjustBucketCounters(const std::string &bucketErn, long sizeDelta, long objectDelta,
                                  long directoryDelta = 0) override;

        Entity::ESM::PurgeJob upsertPurgeJob(Entity::ESM::PurgeJob &job) override;

        std::optional<Entity::ESM::PurgeJob> claimPurgeJob(const std::string &instanceId, std::chrono::seconds staleAfter) override;

        bool heartbeatPurgeJob(const std::string &jobId, const std::string &instanceId,
                               long removedObjects, long removedSize) override;

        void deletePurgeJob(const std::string &jobId) override;

        [[nodiscard]]
        std::vector<Entity::ESM::PurgeJob> listPurgeJobs() const override;


        Entity::ESM::CopyJob upsertCopyJob(Entity::ESM::CopyJob &job) override;


        [[nodiscard]]

        std::optional<Entity::ESM::CopyJob> findCopyJob(const std::string &jobId) const override;


        std::optional<Entity::ESM::CopyJob> claimCopyJob(const std::string &instanceId, std::chrono::seconds staleAfter) override;


        bool heartbeatCopyJob(const std::string &jobId, const std::string &instanceId, const std::string &lastKey,

                              long copiedObjects, long copiedSize, long linkedObjects, long skippedObjects) override;


        void finishCopyJob(const std::string &jobId, const std::string &error) override;


        long deleteFinishedCopyJobs(std::chrono::system_clock::time_point cutoff) override;

        /**
         * @brief Removes a bucket entity by name, within the account and namespace that owns it
         *
         * @param accountId account the bucket belongs to
         * @param nameSpace namespace within accountId; empty means the account's unscoped buckets
         * @param name bucket name
         */
        void removeBucketByName(const std::string &accountId, const std::string &nameSpace, const std::string &name) override;

        /**
         * @brief Removes a bucket entity by ERN
         *
         * @param ern bucket ERN
         */
        void deleteBucketByErn(const std::string &ern) override;

        /**
         * @brief Find by bucket name, within the account and namespace that owns it
         *
         * @param accountId account the bucket belongs to
         * @param nameSpace namespace within accountId; empty means the account's unscoped buckets
         * @param name bucket name
         * @return optional bucket
         */
        [[nodiscard]]
        std::optional<Entity::ESM::Bucket> findBucketByName(const std::string &accountId, const std::string &nameSpace, const std::string &name) const override;

        /**
         * @brief Find by bucket ID
         *
         * @param oid bucket OID
         * @return optional bucket
         */
        [[nodiscard]]
        std::optional<Entity::ESM::Bucket> findBucketById(const std::string &oid) const override;

        /**
         * @brief Find by bucket ERN
         *
         * @param ern bucket ERN
         * @return optional bucket
         */
        [[nodiscard]]
        std::optional<Entity::ESM::Bucket> findBucketByErn(const std::string &ern) const override;

        /**
         * @brief Find all buckets, optionally filtered, paged and sorted.
         *
         * @param prefix only buckets whose name starts with this prefix are returned; empty matches all buckets
         * @param pageSize maximum number of buckets to return; 0 or less means no limit
         * @param pageIndex zero-based page index, applied when pageSize is set
         * @param sortColumn field to sort by (e.g. "name", "ern"); empty means unsorted
         * @return list of matching bucket entities.
         */
        [[nodiscard]]
        std::vector<Entity::ESM::Bucket> listBuckets(const std::string &accountId, const std::string &namespaceName, const std::string &prefix, long pageSize, long pageIndex, const std::string &sortColumn, const std::string &sortDirection, bool includeInternal = false, MatchType matchType = MatchType::Prefix) const override;

        /**
         * @brief Check the existence of a bucket by name, within an account and namespace
         *
         * @param accountId account the bucket would belong to
         * @param nameSpace namespace within accountId; empty means the account's unscoped buckets
         * @param name bucket name to check existence of
         * @return true if the bucket exists there
         */
        [[nodiscard]]
        bool bucketExists(const std::string &accountId, const std::string &nameSpace, const std::string &name) const override;

        /**
         * @brief Get the total number of buckets
         *
         * @return total number of buckets
         */
        [[nodiscard]]
        long countBuckets(const std::string &accountId, const std::string &namespaceName, const std::string &prefix, bool includeInternal = false, MatchType matchType = MatchType::Prefix) const override;

        /**
         * @brief Delete all buckets
         */
        void clearBuckets() override;

        /**
         * @brief Update or insert an object, keyed by bucketErn+key
         *
         * @param object object entity
         */
        Entity::ESM::Object upsertObject(Entity::ESM::Object &object) override;

        /**
         * @brief Find an object by its bucket and key
         *
         * @param bucketErn ERN of the bucket the object belongs to
         * @param key object key within the bucket
         * @return optional object
         */
        [[nodiscard]]
        std::optional<Entity::ESM::Object> findObjectByBucketAndKey(const std::string &bucketErn, const std::string &key) const override;

        /**
         * @brief Find an object by its ERN
         *
         * @param ern ERN of the object
         * @return optional object
         */
        [[nodiscard]]
        std::optional<Entity::ESM::Object> findObjectByErn(const std::string &ern) const override;

        /**
         * @brief Retrieves the total number of objects in the repository.
         *
         * @return The total number of objects as a long integer.
         */
        [[nodiscard]]
        long countObjects() const override;

        /**
         * @brief Retrieves the total number of objects in a bucket, optionally filtered by object key prefix.
         *
         * @param bucketErn bucket ERN
         * @param prefix object key prefix
         * @return The total number of messages as a long integer.
         */
        [[nodiscard]]
        long countObjects(const std::string &bucketErn, const std::string &prefix, bool includeDirectories, MatchType matchType = MatchType::Prefix) const override;

        /**
         * @brief Retrieves the number of objects in a bucket whose bytes are stored encrypted.
         *
         * @param bucketErn bucket ERN
         * @return the number of encrypted objects.
         */
        [[nodiscard]]
        long countEncryptedObjects(const std::string &bucketErn) const override;

        /**
         * @brief Find all buckets, optionally filtered, paged and sorted.
         *
         * @param bucketErn ERN of the bucket the object belongs to
         * @param prefix only buckets whose name starts with this prefix are returned; empty matches all buckets
         * @param pageSize maximum number of buckets to return; 0 or less means no limit
         * @param pageIndex zero-based page index, applied when pageSize is set
         * @param sortColumn field to sort by (e.g. "name", "ern"); empty means unsorted
         * @return list of matching bucket entities.
         */
        [[nodiscard]]
        std::vector<Entity::ESM::Object> listObjects(const std::string &bucketErn, const std::string &prefix, long pageSize, long pageIndex, const std::string &sortColumn, const std::string &sortDirection, bool includeDirectories, MatchType matchType = MatchType::Prefix) const override;

        std::vector<Entity::ESM::Object> listLevel(const std::string &bucketErn, const std::string &parent, long pageSize, long pageIndex, const std::string &sortDirection, bool includeDirectories) const override;

        long countLevel(const std::string &bucketErn, const std::string &parent, bool includeDirectories) const override;

        std::vector<std::string> listSubdirectories(const std::string &bucketErn, const std::string &parent) const override;

        /**
         * @brief Removes a object entity by ERN
         *
         * @param ern object ERN
         */
        void deleteObjectByErn(const std::string &ern) override;

        bool recordObjectAccess(const std::string &ern, std::chrono::system_clock::time_point when) override;

        bool setObjectLifecycle(const Entity::ESM::Object &object, Entity::ESM::LifecycleState from) override;

        bool clearObjectLifecycle(const Entity::ESM::Object &object) override;

        [[nodiscard]]
        bool archiveInUse(const std::string &archiveFile) const override;

        [[nodiscard]]
        std::vector<Entity::ESM::Bucket> listBucketsWithLifecycleRules() const override;

        [[nodiscard]]
        std::optional<std::pair<std::string, std::string> > lifecycleCursor() const override;

        void setLifecycleCursor(const std::string &bucketErn, const std::string &afterKey) override;

        [[nodiscard]]
        std::vector<Entity::ESM::Object> listObjectsAfter(const std::string &bucketErn, const std::string &afterKey, long limit) const override;

        long deleteObjectsByErns(const std::vector<std::string> &erns) override;

        void insertObjectVersion(const Entity::ESM::Object &version) override;

        std::vector<Entity::ESM::Object> listObjectVersions(const std::string &ern) const override;

        std::optional<Entity::ESM::Object> findObjectVersion(const std::string &ern, const std::string &versionId) const override;

        bool deleteObjectVersion(const std::string &ern, const std::string &versionId) override;

        std::vector<Entity::ESM::Object> listObjectVersionsByErns(const std::vector<std::string> &erns) const override;

        long deleteObjectVersionsByErns(const std::vector<std::string> &erns) override;

        long moveObjectVersions(const std::string &oldErn, const std::string &newBucketErn,
                                const std::string &newKey, const std::string &newErn) override;

        std::optional<Entity::ESM::Bucket> renameBucket(const std::string &ern, const std::string &newName, const std::string &newErn) override;

        long repointSubscriptions(const std::string &oldSourceErn, const std::string &newSourceErn) override;

        long renameBucketObjects(const std::string &oldBucketErn, const std::string &newBucketErn,
                                 const std::string &oldName, const std::string &newName) override;

        /**
         * @brief Creates or refreshes a subscription (upsert keyed on sourceErn/type/targetErn)
         *
         * @param subscription subscription entity
         */
        Entity::ESM::Subscription upsertSubscription(Entity::ESM::Subscription &subscription) override;

        /**
         * @brief Lists every subscription fanning out from a bucket.
         *
         * @param sourceErn bucket ERN
         */
        [[nodiscard]]
        std::vector<Entity::ESM::Subscription> listSubscriptionsBySourceErn(const std::string &sourceErn) const override;

        /**
         * @brief See IEsmRepository::listSubscriptionsBySourceErnCached. Held for
         * euclid.modules.esm.subscription-cache-seconds (default 5, zero disables) and cleared in
         * this process whenever a subscription is written here. A subscription created through
         * another ESM instance reaches this one's events once the entry expires.
         */
        std::vector<Entity::ESM::Subscription> listSubscriptionsBySourceErnCached(const std::string &sourceErn) const override;

        /**
         * @brief Deletes a subscription by its ERN.
         *
         * @param ern subscription ERN
         */
        void deleteSubscriptionByErn(const std::string &ern) override;

        /**
         * @brief Recounts every bucket's objects in one grouped scan and stores the totals.
         *
         * @par
         * One aggregation for the whole installation rather than a count per bucket: grouping the
         * object collection by (bucketErn) is a single index scan, and at any bucket count
         * above one that beats counting each bucket separately. Summing the bytes is the expensive
         * half - "size" is not in the index, so that part fetches documents - which is why this
         * runs on a timer rather than on a read.
         */
        void recountBuckets() override;

    private:

        /**
         * @brief Bucket collection name
         */
        static constexpr auto BUCKET_COLLECTION = "esm_bucket";

        /**
         * @brief Objects collection name
         */
        static constexpr auto OBJECT_COLLECTION = "esm_object";

        /**
         * @brief Non-current object versions collection name - see insertObjectVersion().
         */
        static constexpr auto OBJECT_VERSION_COLLECTION = "esm_object_version";

        /**
         * @brief Subscriptions collection name
         */
        static constexpr auto SUBSCRIPTION_COLLECTION = "esm_subscription";

        /**
         * @brief A bucket's subscriptions, or nothing when they could not be read - which the cache
         * must not mistake for "none" and remember, or a database hiccup silences a bucket's
         * deliveries for a whole TTL.
         */
        static std::optional<std::vector<Entity::ESM::Subscription> > loadSubscriptions(const std::string &sourceErn);

        /**
         * @brief Outstanding background removals - see Entity::ESM::PurgeJob.
         */
        static constexpr auto PURGE_JOB_COLLECTION = "esm_purge_job";
        static constexpr auto COPY_JOB_COLLECTION = "esm_copy_job";

        /**
         * @brief The lifecycle sweep's one cursor document - see lifecycleCursor().
         */
        static constexpr auto LIFECYCLE_CURSOR_COLLECTION = "esm_lifecycle_cursor";

        /**
         * @brief Creates the indexes required for efficient bucket lookup, if they do not already exist.
         */
        static void ensureIndexes();

        /**
         * @brief Builds the (bucketErn, parent, directory, key) index that one-level listings run
         * on, in the background, and drops the (bucketErn, parent, key) index it replaces once it
         * exists.
         */
        static void ensureLevelIndex();

        /**
         * @brief Builds the sparse (archiveFile) index archiveInUse() runs on, in the background.
         */
        static void ensureArchiveIndex();

        /**
         * @brief Builds the partial (directory, bucketErn) index recountBuckets() counts directory
         * markers on, in the background.
         */
        static void ensureDirectoryCountIndex();
    };

}// namespace Euclid::Database