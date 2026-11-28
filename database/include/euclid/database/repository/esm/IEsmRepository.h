// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//
// Created by vogje01 on 8/20/26.
//

#pragma once

// C++ includes
#include <chrono>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// Euclid includes
#include <euclid/database/MatchType.h>
#include <euclid/database/entity/esm/Bucket.h>
#include <euclid/database/entity/esm/Object.h>
#include <euclid/database/entity/esm/CopyJob.h>
#include <euclid/database/entity/esm/PurgeJob.h>
#include <euclid/database/entity/esm/Subscription.h>

namespace Euclid::Database {

    /**
     * @brief Interface for storage (bucket) repository operations.
     *
     * Provides an abstraction for storing, retrieving, and managing bucket data.
     */
    class IEsmRepository {

    public:

        virtual ~IEsmRepository() = default;

        /**
         * @brief Inserts a new bucket or updates an existing one in the repository.
         *
         * @param bucket The bucket to be inserted or updated in the repository.
         * @return the persisted bucket entity.
         */
        virtual Entity::ESM::Bucket upsertBucket(Entity::ESM::Bucket &bucket) = 0;

        /**
         * @brief Moves a bucket's object count and byte total by the given amounts.
         *
         * @par
         * The arithmetic happens in the database, which is the whole point. The alternative -
         * read the bucket, subtract, write it back - loses one of two concurrent adjustments
         * whenever they overlap, and two things make that easy to hit: purge, delete-objects and
         * delete-bucket all run on a detached thread when asked with `--async`, and put-object
         * adjusts the same two fields on every upload. A bucket being emptied while it is being
         * written to is exactly the case this has to survive.
         *
         * @par
         * It is also narrower than upsertBucket() in a way that matters beyond the counters:
         * upsert writes the *whole* document from the caller's copy, so a stale copy silently
         * reverts every other field - a tag added, encryption enabled - while it is adjusting a
         * number.
         *
         * @par
         * Neither counter is allowed below zero. With atomic arithmetic that can only happen if
         * something was counted twice, which is a defect rather than a race, so it is clamped
         * where it is found rather than hidden when read - the next adjustment then starts from a
         * sane figure instead of compounding. `esm recount-buckets` restores the truth.
         *
         * @param bucketErn the bucket to adjust.
         * @param sizeDelta bytes to add, negative to subtract.
         * @param objectDelta objects to add, negative to subtract; directory markers are not
         * objects and belong in directoryDelta instead.
         * @param directoryDelta directory markers to add, negative to subtract.
         */
        virtual void adjustBucketCounters(const std::string &bucketErn, long sizeDelta, long objectDelta,
                                          long directoryDelta = 0) = 0;

        // ── Background removals ──────────────────────────────────────────────
        //
        // An --async purge is answered before it is done and carried out on a thread, which nothing
        // outside the process knows about: the autoscaler stops an instance it sees no requests on,
        // and a crash or a restart takes the thread with it. Writing the request down is what makes
        // "stopped halfway" recoverable rather than silent - see Entity::ESM::PurgeJob.

        /**
         * @brief Writes a job, or updates the one with the same jobId.
         *
         * @param job the job to store.
         * @return the stored job.
         */
        virtual Entity::ESM::PurgeJob upsertPurgeJob(Entity::ESM::PurgeJob &job) = 0;

        /**
         * @brief Takes ownership of one job nobody is working on, if there is one.
         *
         * @par
         * Atomic, because two instances sweeping at the same second would otherwise both take the
         * same job and remove the same objects twice - harmless for the objects, which are already
         * gone, and not harmless for the counters, which would be moved twice for one removal.
         *
         * @par
         * A job counts as free when it has never been claimed, or when its claim has not been
         * refreshed within staleAfter. The worker refreshes on every page, so that reads as "no
         * page has finished recently" rather than "this has been running a while" - a large bucket
         * is legitimately slow and must not be taken from a worker that is getting on with it.
         *
         * @param instanceId who is claiming it, for the log and so a worker can tell its own job.
         * @param staleAfter how long without a heartbeat before a claim counts as abandoned.
         * @return the claimed job, or nullopt when there is nothing free.
         */
        virtual std::optional<Entity::ESM::PurgeJob> claimPurgeJob(const std::string &instanceId, std::chrono::seconds staleAfter) = 0;

        /**
         * @brief Refreshes a claim and adds what the last page removed.
         *
         * @param jobId the job.
         * @param removedObjects objects removed since the last call.
         * @param removedSize bytes removed since the last call.
         * @return false when the job is gone or was taken by somebody else, which is a worker's
         * signal to stop rather than carry on removing objects nobody is accounting for.
         */
        virtual bool heartbeatPurgeJob(const std::string &jobId, const std::string &instanceId,
                                       long removedObjects, long removedSize) = 0;

        /**
         * @brief Removes a finished job.
         *
         * @param jobId the job.
         */
        virtual void deletePurgeJob(const std::string &jobId) = 0;

        /**
         * @brief Every outstanding job, newest claim first.
         */
        [[nodiscard]]
        virtual std::vector<Entity::ESM::PurgeJob> listPurgeJobs() const = 0;

        // ── Bucket copies ── see Entity::ESM::CopyJob ─────────────────────────

        /**
         * @brief Writes a copy job, or updates the one with the same jobId.
         */
        virtual Entity::ESM::CopyJob upsertCopyJob(Entity::ESM::CopyJob &job) = 0;

        /**
         * @brief One copy job, running or finished.
         */
        [[nodiscard]]
        virtual std::optional<Entity::ESM::CopyJob> findCopyJob(const std::string &jobId) const = 0;

        /**
         * @brief Takes one unfinished copy nobody is working on, or whose worker has not refreshed
         * its claim within staleAfter. Atomic, as claimPurgeJob() is.
         */
        virtual std::optional<Entity::ESM::CopyJob> claimCopyJob(const std::string &instanceId, std::chrono::seconds staleAfter) = 0;

        /**
         * @brief Refreshes a claim, moves the cursor to lastKey and adds what the last page did.
         *
         * @return false when the claim is no longer this instance's, which tells the worker to stop.
         */
        virtual bool heartbeatCopyJob(const std::string &jobId, const std::string &instanceId, const std::string &lastKey,
                                      long copiedObjects, long copiedSize, long linkedObjects, long skippedObjects) = 0;

        /**
         * @brief Marks a copy finished, with why it stopped if it did not simply run out of objects.
         */
        virtual void finishCopyJob(const std::string &jobId, const std::string &error) = 0;

        /**
         * @brief Removes the copies that finished before cutoff.
         *
         * @return how many went.
         */
        virtual long deleteFinishedCopyJobs(std::chrono::system_clock::time_point cutoff) = 0;

        /**
         * @brief Removes a bucket by its name, within the account and namespace that owns it.
         *
         * @param accountId account the bucket belongs to.
         * @param nameSpace namespace within accountId; empty means the account's unscoped buckets.
         * @param name The name of the bucket to be removed.
         */
        virtual void removeBucketByName(const std::string &accountId, const std::string &nameSpace, const std::string &name) = 0;

        /**
         * @brief Removes a bucket by its ERN.
         *
         * @param ern The Euclid resource name (ERN) of the bucket to be removed.
         */
        virtual void deleteBucketByErn(const std::string &ern) = 0;

        /**
         * @brief Searches for a bucket by its name within the account and namespace that owns it.
         *
         * @par
         * A bucket name is unique only within (accountId, nameSpace) - the same three fields the
         * unique index is built on - so all three are needed to name one bucket.
         *
         * @param accountId account the bucket belongs to.
         * @param nameSpace namespace within accountId the bucket belongs to; empty means the
         * account's unscoped buckets, not "any namespace".
         * @param name The name of the bucket to search for.
         * @return The matching bucket, or an empty optional if no match is found.
         */
        [[nodiscard]]
        virtual std::optional<Entity::ESM::Bucket> findBucketByName(const std::string &accountId, const std::string &nameSpace, const std::string &name) const = 0;

        /**
         * @brief Locates a bucket in the repository by its unique identifier.
         *
         * @param oid The unique identifier of the bucket to search for.
         * @return An optional containing the found bucket, or an empty optional
         *         if no bucket with the given identifier exists.
         */
        [[nodiscard]]
        virtual std::optional<Entity::ESM::Bucket> findBucketById(const std::string &oid) const = 0;

        /**
         * @brief Searches for a bucket by its ERN.
         *
         * @param ern The Euclid resource name (ERN) of the bucket to search for.
         * @return The matching bucket, or an empty optional if no match is found.
         */
        [[nodiscard]]
        virtual std::optional<Entity::ESM::Bucket> findBucketByErn(const std::string &ern) const = 0;

        /**
         * @brief Finds and retrieves all buckets, optionally filtered, paged and sorted.
         *
         * @param accountId only buckets belonging to this account are returned
         * @param namespaceName only buckets in this namespace are returned; empty means don't filter by namespace
         * @param prefix only buckets whose name starts with this prefix are returned; empty matches all buckets
         * @param pageSize maximum number of buckets to return; 0 or less means no limit
         * @param pageIndex zero-based page index, applied when pageSize is set
         * @param sortColumn field to sort by (e.g. "name", "ern"); empty means unsorted
         * @param sortDirection "asc" or "desc"; anything else is treated as "desc"
         * @param matchType how prefix is matched against the name; see MatchType
         * @return matching, paged and sorted list of buckets
         */
        [[nodiscard]]
        virtual std::vector<Entity::ESM::Bucket> listBuckets(const std::string &accountId, const std::string &namespaceName, const std::string &prefix, long pageSize, long pageIndex, const std::string &sortColumn, const std::string &sortDirection = "asc", bool includeInternal = false, MatchType matchType = MatchType::Prefix) const = 0;

        /**
         * @brief Checks if a bucket with the specified name exists in the given account and
         * namespace.
         *
         * @param accountId account the bucket would belong to.
         * @param nameSpace namespace within accountId; empty means the account's unscoped buckets.
         * @param name The name of the bucket to check for existence.
         * @return True if a bucket with the given name exists there, otherwise false.
         */
        [[nodiscard]]
        virtual bool bucketExists(const std::string &accountId, const std::string &nameSpace, const std::string &name) const = 0;

        /**
         * @brief Retrieves the total count of buckets in the repository.
         *
         * @param accountId only buckets belonging to this account are counted
         * @param namespaceName only buckets in this namespace are counted; empty means don't filter by namespace
         * @param prefix only buckets whose name starts with this prefix are counted; empty means don't filter by name
         * @param matchType how prefix is matched against the name; see MatchType
         * @return The total number of buckets as a long integer.
         */
        [[nodiscard]]
        virtual long countBuckets(const std::string &accountId, const std::string &namespaceName, const std::string &prefix = "", bool includeInternal = false, MatchType matchType = MatchType::Prefix) const = 0;

        /**
         * @brief Removes all entries from the bucket repository, leaving it in an empty state.
         */
        virtual void clearBuckets() = 0;

        /**
         * @brief Inserts a new object or updates the existing one for the same bucket/key.
         *
         * The object's bytes live in a flat file on disk named after its internalName (a UUID);
         * this is the only place the key-to-internalName mapping is recorded, so this call is
         * what makes an uploaded object resolvable by key afterwards.
         *
         * @param object The object to be inserted or updated in the repository.
         * @return the persisted object entity.
         */
        virtual Entity::ESM::Object upsertObject(Entity::ESM::Object &object) = 0;

        /**
         * @brief Searches for an object by its bucket and key.
         *
         * @param bucketErn The ERN of the bucket the object belongs to.
         * @param key The object's key (path) within the bucket.
         * @return The matching object, or an empty optional if no match is found.
         */
        [[nodiscard]]
        virtual std::optional<Entity::ESM::Object> findObjectByBucketAndKey(const std::string &bucketErn, const std::string &key) const = 0;

        /**
         * @brief Searches for an object by its ERN.
         *
         * @param ern The Euclid resource name (ERN) of the object to search for.
         * @return The matching object, or an empty optional if no match is found.
         */
        [[nodiscard]]
        virtual std::optional<Entity::ESM::Object> findObjectByErn(const std::string &ern) const = 0;

        /**
         * @brief Retrieves the total number of objects in the repository.
         *
         * @return The total number of objects as a long integer.
         */
        [[nodiscard]]
        virtual long countObjects() const = 0;

        /**
         * @brief Retrieves the total number og objects in a bucket, optionally filtered by object key prefix.
         *
         * @param bucketErn bucket ERN
         * @param prefix object key prefix
         * @param includeDirectories whether directory keys (see Entity::ESM::IsDirectoryKey())
         * are counted; they are left out by default, so a bucket counts the files it holds
         * @param matchType how prefix is matched against the name; see MatchType
         * @return The total number of messages as a long integer.
         */
        [[nodiscard]]
        virtual long countObjects(const std::string &bucketErn, const std::string &prefix, bool includeDirectories = false, MatchType matchType = MatchType::Prefix) const = 0;

        /**
         * @brief Retrieves the number of objects in a bucket whose bytes are stored encrypted.
         *
         * @par
         * An object is encrypted if it names the key it was written under, so this counts the
         * objects that still need that key to be readable - which is what makes it worth asking:
         * turning encryption off for a bucket does not decrypt anything, and this is the number
         * that says whether the key can be retired yet.
         *
         * @param bucketErn bucket ERN
         * @return the number of encrypted objects.
         */
        [[nodiscard]]
        virtual long countEncryptedObjects(const std::string &bucketErn) const = 0;

        /**
         * @brief Finds and retrieves all objects of a bucket, optionally filtered, paged and sorted.
         *
         * @param bucketErn The ERN of the bucket the object belongs to.
         * @param prefix only buckets whose name starts with this prefix are returned; empty matches all buckets
         * @param pageSize maximum number of buckets to return; 0 or less means no limit
         * @param pageIndex zero-based page index, applied when pageSize is set
         * @param sortColumn field to sort by (e.g. "name", "ern"); empty means unsorted
         * @param sortDirection "asc" or "desc"; anything else is treated as "desc"
         * @param includeDirectories whether directory keys (see Entity::ESM::IsDirectoryKey())
         * are returned; they are left out by default, so a listing shows the files a bucket holds
         * @param matchType how prefix is matched against the key; see MatchType
         * @return matching, paged and sorted list of buckets
         */
        [[nodiscard]]
        virtual std::vector<Entity::ESM::Object> listObjects(const std::string &bucketErn, const std::string &prefix, long pageSize, long pageIndex, const std::string &sortColumn, const std::string &sortDirection = "asc", bool includeDirectories = false, MatchType matchType = MatchType::Prefix) const = 0;

        /**
         * @brief The objects that sit directly in one level of a bucket, not those beneath it.
         *
         * @par
         * An equality on Entity::ESM::Object::parent, served by the index (bucketErn, parent,
         * key) - as opposed to listObjects(), which matches a prefix against every key in the
         * bucket and therefore returns the whole subtree. The difference is what lets a client
         * page one folder without paging everything inside it.
         *
         * @param bucketErn          the bucket.
         * @param parent             the level, ending in "/", or empty for the bucket's root.
         * @param pageSize           rows per page, 0 for all of them.
         * @param pageIndex          which page.
         * @param sortDirection      "asc" or "desc", by key.
         * @param includeDirectories whether directory markers of this level are listed with it.
         * @return the objects in that level.
         */
        virtual std::vector<Entity::ESM::Object> listLevel(const std::string &bucketErn, const std::string &parent, long pageSize, long pageIndex, const std::string &sortDirection = "asc", bool includeDirectories = false) const = 0;

        /**
         * @brief How many objects sit directly in one level.
         *
         * @param bucketErn          the bucket.
         * @param parent             the level, ending in "/", or empty for the bucket's root.
         * @param includeDirectories whether directory markers of this level are counted.
         * @return the count.
         */
        virtual long countLevel(const std::string &bucketErn, const std::string &parent, bool includeDirectories = false) const = 0;

        /**
         * @brief The directories one level below @p parent, whether or not anything sits directly
         * in them.
         *
         * @par
         * Derived from the parents of everything below, not from the parents themselves: a folder
         * that holds only other folders is nobody's parent, and listing the distinct parent values
         * would leave it out. So the index range under @p parent is scanned and the first segment
         * after it is grouped - index-only work, with no document fetched.
         *
         * @param bucketErn the bucket.
         * @param parent    the level, ending in "/", or empty for the bucket's root.
         * @return the full paths of the directories, each ending in "/", in key order.
         */
        virtual std::vector<std::string> listSubdirectories(const std::string &bucketErn, const std::string &parent) const = 0;

        /**
         * @brief Removes a object by its ERN.
         *
         * @param ern The Euclid resource name (ERN) of the object to be removed.
         */
        virtual void deleteObjectByErn(const std::string &ern) = 0;

        /**
         * @brief Records that an object was used - see Object::lastAccessed. That one field and
         * nothing else, so it cannot race the object's other writes.
         *
         * @return false when there is no such object, or it could not be written.
         */
        virtual bool recordObjectAccess(const std::string &ern, std::chrono::system_clock::time_point when) = 0;

        /**
         * @brief Moves an object from one lifecycle state to another - the only write of
         * Object::lifecycleState, archivedAt, restoredAt and restoredUntil, which are taken from
         * @p object (an absent time is removed).
         *
         * @par
         * Conditional on the object still being in @p from and still stored under
         * object.internalName: an object re-uploaded, deleted or moved by someone else since it was
         * read is not changed, and the caller - who has just moved a file on that understanding -
         * learns so and can put the file back.
         *
         * @return true when the object was changed.
         */
        virtual bool setObjectLifecycle(const Entity::ESM::Object &object, Entity::ESM::LifecycleState from) = 0;

        /**
         * @brief Puts a rewritten object back to STANDARD with no archive or restore times - what
         * new bytes under a new internalName are, whatever the key held before. Unconditional on
         * the state it finds, because the sweep may archive the old bytes between the writer
         * reading the object and replacing it, and that state would otherwise stay on the row and
         * describe the new bytes. Conditional on object.internalName, so it never touches a newer
         * write than the caller's.
         *
         * @return true when there was something to clear.
         */
        virtual bool clearObjectLifecycle(const Entity::ESM::Object &object) = 0;

        /**
         * @brief Whether any object is still archived in a zip - see Object::archiveFile. True
         * as well when that could not be found out, since the caller deletes the zip on false.
         */
        [[nodiscard]]
        virtual bool archiveInUse(const std::string &archiveFile) const = 0;

        /**
         * @brief Every bucket that has at least one lifecycle rule, in ERN order - what the
         * lifecycle sweep walks.
         */
        [[nodiscard]]
        virtual std::vector<Entity::ESM::Bucket> listBucketsWithLifecycleRules() const = 0;

        /**
         * @brief Where the lifecycle sweep stopped: the bucket it was in and the last key it
         * looked at. Nothing when it has not run, or has just finished a pass.
         */
        [[nodiscard]]
        virtual std::optional<std::pair<std::string, std::string> > lifecycleCursor() const = 0;

        /**
         * @brief Records where the lifecycle sweep stopped; an empty bucket ERN starts the next run
         * from the beginning.
         */
        virtual void setLifecycleCursor(const std::string &bucketErn, const std::string &afterKey) = 0;

        /**
         * @brief Up to @p limit objects of a bucket whose key sorts after @p afterKey, in key
         * order - a walk through a bucket of any size that can stop and pick up where it left off.
         * Directory markers included.
         */
        [[nodiscard]]
        virtual std::vector<Entity::ESM::Object> listObjectsAfter(const std::string &bucketErn, const std::string &afterKey, long limit) const = 0;

        /**
         * @brief Deletes many objects by ERN in a single statement.
         *
         * @par
         * A purge removes objects a page at a time and already holds the page, so the only reason
         * to send a thousand deletes was that nothing offered to take them together. Each one is a
         * synchronous round trip, and on this installation under load a round trip is about 13.6
         * ms: 1,000 rows measured 13,714 ms one at a time against 19 ms in one statement. The
         * removal is round-trip bound and nothing else about it is close - the file unlinks that
         * accompany these run at 78,783 a second.
         *
         * @par
         * An ERN that matches nothing is not an error. A page is re-listed after it is removed, so
         * two workers racing the same bucket both ask for rows one of them has already taken, and
         * the honest answer is how many actually went.
         *
         * @param erns the objects to remove; an empty list removes nothing.
         * @return how many rows were deleted.
         */
        virtual long deleteObjectsByErns(const std::vector<std::string> &erns) = 0;

        /**
         * @brief Keeps an object that has just been superseded, as a non-current version.
         *
         * @par
         * The whole row as it was, lifecycle and archive fields included, so a version that was
         * archived when it was superseded can still be found in its zip. Versions are addressed by
         * the ERN of the key they belong to and their versionId, which is unique within it.
         *
         * @param version the superseded object; its versionId must be set
         */
        virtual void insertObjectVersion(const Entity::ESM::Object &version) = 0;

        /**
         * @brief The non-current versions of one key, newest first. The current object is not
         * among them - it is the row findObjectByErn() answers with.
         *
         * @param ern ERN of the key
         * @return its non-current versions, the most recently superseded first
         */
        virtual std::vector<Entity::ESM::Object> listObjectVersions(const std::string &ern) const = 0;

        /**
         * @brief One non-current version of a key.
         *
         * @param ern ERN of the key
         * @param versionId the version
         * @return the version, or nothing if the key has no non-current version of that ID
         */
        virtual std::optional<Entity::ESM::Object> findObjectVersion(const std::string &ern, const std::string &versionId) const = 0;

        /**
         * @brief Removes one non-current version's row. Its file is the caller's to remove.
         *
         * @return whether a row was deleted
         */
        virtual bool deleteObjectVersion(const std::string &ern, const std::string &versionId) = 0;

        /**
         * @brief Every non-current version of the given keys, for removing them with their keys.
         *
         * @par
         * One statement for a page of keys, which is how removeObjects() takes them: a purge of a
         * bucket that never had versioning asks once per page and gets nothing back.
         */
        virtual std::vector<Entity::ESM::Object> listObjectVersionsByErns(const std::vector<std::string> &erns) const = 0;

        /**
         * @brief Removes the rows of every non-current version of the given keys.
         *
         * @return how many rows were deleted
         */
        virtual long deleteObjectVersionsByErns(const std::vector<std::string> &erns) = 0;

        /**
         * @brief Moves a key's non-current versions to another key, for move-object and
         * rename-object, so the history goes where the object goes.
         *
         * @return how many versions were moved
         */
        virtual long moveObjectVersions(const std::string &oldErn, const std::string &newBucketErn,
                                        const std::string &newKey, const std::string &newErn) = 0;

        /**
         * @brief Gives an existing bucket another name and ERN, in place.
         *
         * @par
         * Not upsertBucket(): that one identifies a bucket by its account, namespace and name, so
         * handing it a changed name inserts a second bucket rather than renaming the first. A
         * rename has to address the document that already exists, which is what this does.
         *
         * @param ern the bucket's current ERN
         * @param newName the name it should have
         * @param newErn the ERN that name gives it
         * @return the bucket as it now is, or nothing if no bucket has that ERN
         */
        virtual std::optional<Entity::ESM::Bucket> renameBucket(const std::string &ern, const std::string &newName, const std::string &newErn) = 0;

        /**
         * @brief Points every subscription of a bucket at its new ERN.
         *
         * @par
         * Also not an upsert, and for the same reason: a subscription is identified by what it
         * watches, which is exactly what a rename changes.
         *
         * @param oldSourceErn the bucket's ERN before the rename
         * @param newSourceErn the bucket's ERN after it
         * @return number of subscriptions repointed
         */
        virtual long repointSubscriptions(const std::string &oldSourceErn, const std::string &newSourceErn) = 0;

        /**
         * @brief Repoints every object of a renamed bucket at its new name.
         *
         * @par
         * A bucket's name is in its ERN, and an object's ERN carries the bucket's name as well
         * ("...:object:<bucket>/<key>"), so renaming a bucket is not a change to one document but
         * to every object in it. Done here rather than by reading each object and writing it back
         * because it is one edit repeated, and a bucket can hold a lot of objects.
         *
         * @param oldBucketErn the bucket's ERN before the rename
         * @param newBucketErn the bucket's ERN after it
         * @param oldName the bucket's name before the rename
         * @param newName the bucket's name after it
         * @return number of objects rewritten
         */
        virtual long renameBucketObjects(const std::string &oldBucketErn, const std::string &newBucketErn,
                                         const std::string &oldName, const std::string &newName) = 0;

        /**
         * @brief Creates (or, for a matching existing sourceErn/type/targetErn, refreshes) a
         * subscription that fans out object-created notifications from sourceErn to targetErn.
         *
         * @param subscription the subscription to be inserted or updated in the repository.
         */
        virtual Entity::ESM::Subscription upsertSubscription(Entity::ESM::Subscription &subscription) = 0;

        /**
         * @brief Lists every subscription fanning out from a bucket.
         *
         * @param sourceErn ERN of the bucket whose subscriptions are listed.
         * @return the bucket's subscriptions; empty if it has none.
         */
        [[nodiscard]]
        virtual std::vector<Entity::ESM::Subscription> listSubscriptionsBySourceErn(const std::string &sourceErn) const = 0;

        /**
         * @brief listSubscriptionsBySourceErn() for the path that runs once per object event,
         * answered from a short-lived cache - "no subscriptions" included, which is the answer for
         * most buckets and the one most worth not asking again.
         *
         * @par
         * Only for fanning an event out. Anything that shows or edits subscriptions - list-subscriptions,
         * a sweep deciding what to remove - reads listSubscriptionsBySourceErn() instead. The default
         * is the uncached read.
         */
        [[nodiscard]]
        virtual std::vector<Entity::ESM::Subscription> listSubscriptionsBySourceErnCached(const std::string &sourceErn) const {
            return listSubscriptionsBySourceErn(sourceErn);
        }

        /**
         * @brief Deletes a subscription by its ERN. Deleting an ERN with no matching subscription
         * is not an error.
         *
         * @param ern subscription ERN
         */
        virtual void deleteSubscriptionByErn(const std::string &ern) = 0;

        /**
         * @brief Recounts every buckets's objects and stores the result on the buckets.
         *
         * @par
         * The counters a bucket reports - available, delayed, invisible and the byte total - are
         * measured periodically rather than maintained per message. Incrementing them on every
         * send, receive and delete made each of those write to the bucket document, so every
         * producer and consumer of a bucket serialised on one row; and a process that died between
         * writing a message and counting it left the counters permanently wrong, with nothing able
         * to correct them. They are approximate in the sense SQS means it: right as of the last
         * pass, and self-correcting on the next.
         *
         * @par
         * Called by EMO, which runs as a single instance and already owns the installation's
         * periodic measurement. Deliberately not called by the bucketing module itself: that runs
         * many instances, and each would repeat the same scan.
         */
        virtual void recountBuckets() = 0;

    };

}// namespace Euclid::Database