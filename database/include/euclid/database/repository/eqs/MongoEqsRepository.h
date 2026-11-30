// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//
// Created by vogje01 on 29/05/2023.
//

#pragma once

// C++ includes
#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <unordered_map>

// Euclid includes
#include <euclid/core/LogStream.h>
#include <euclid/database/ChangeWaiters.h>
#include <euclid/database/Database.h>
#include <euclid/database/entity/emm/Module.h>
#include <euclid/database/entity/eqs/PriorityWeights.h>
#include <euclid/database/repository/eqs/IEqsRepository.h>
#include <euclid/database/MatchType.h>

namespace Euclid::Database {

    using namespace bsoncxx::builder::basic;

    /**
     * @brief Queueing MongoDB database.
     *
     * Controls all the Euclid queueing modules.
     *
     * @author jensvogt47\@gmail.com
     */
    class MongoEqsRepository final : public IEqsRepository {

    public:

        /**
         * @brief Constructor
         */
        explicit MongoEqsRepository();

        /**
         * @brief Singleton instance
         */
        static MongoEqsRepository &instance() {
            static MongoEqsRepository eqsDatabase;
            return eqsDatabase;
        }

        /**
         * @brief Update or insert a queue
         *
         * @param queue queue entity
         */
        Entity::EQS::Queue upsertQueue(Entity::EQS::Queue &queue) override;

        /**
         * @brief Removes a queue entity by name, within the account and namespace that owns it
         *
         * @param accountId account the queue belongs to
         * @param nameSpace namespace within accountId; empty means the account's unscoped queues
         * @param name queue name
         */
        void removeQueueByName(const std::string &accountId, const std::string &nameSpace, const std::string &name) override;

        /**
         * @brief Removes a queue entity by ERN
         *
         * @param ern queue ERN
         */
        void deleteQueueByErn(const std::string &ern) override;

        /**
         * @brief Find by queue name, within the account and namespace that owns it
         *
         * @param accountId account the queue belongs to
         * @param nameSpace namespace within accountId; empty means the account's unscoped queues
         * @param name queue name
         * @return optional queue
         */
        [[nodiscard]]
        std::optional<Entity::EQS::Queue> findQueueByName(const std::string &accountId, const std::string &nameSpace, const std::string &name) const override;

        /**
         * @brief Find by queue ID
         *
         * @param oid queue OID
         * @return optional queue
         */
        [[nodiscard]]
        std::optional<Entity::EQS::Queue> findQueueById(const std::string &oid) const override;

        /**
         * @brief Find by queue ERN
         *
         * @param ern queue ERN
         * @return optional queue
         */
        [[nodiscard]]
        std::optional<Entity::EQS::Queue> findQueueByErn(const std::string &ern) const override;

        /**
         * @brief See IEqsRepository::findQueueByErnCached. Held for
         * euclid.modules.eqs.queue-cache-seconds (default 5, zero disables), and forgotten in this
         * process whenever a queue is written or deleted here. Another EQS instance's change is
         * seen once the entry expires - so a queue stopped through one instance is still served by
         * the others for up to that long.
         */
        std::optional<Entity::EQS::Queue> findQueueByErnCached(const std::string &ern) const override;

        /**
         * @brief Find all queues
         *
         * @param prefix only queues whose name starts with this prefix are returned; empty matches all queues
         * @param pageSize maximum number of queues to return; 0 or less means no limit
         * @param pageIndex zero-based page index, applied when pageSize is set
         * @param sortColumn field to sort by (e.g. "name", "arn"); empty means unsorted
         * @param sortDirection direction of sort by (e.g. "asc", "desc"); empty means unsorted
         * @return list of all queue entities.
         */
        [[nodiscard]]
        std::vector<Entity::EQS::Queue> listQueues(const std::string &accountId, const std::string &namespaceName, const std::string &prefix, long pageSize, long pageIndex, const std::string &sortColumn, const std::string &sortDirection, bool includeInternal = false, MatchType matchType = MatchType::Prefix) const override;

        [[nodiscard]]
        std::vector<Entity::EQS::Queue> listSourceQueues(const std::string &deadLetterQueueErn) const override;

        long redriveMessages(const std::string &deadLetterQueueErn, const std::string &targetQueueErn,
                             const std::string &sourceQueueErn) override;

        /**
         * @brief Check the existence of a queue by name, within an account and namespace
         *
         * @param accountId account the queue would belong to
         * @param nameSpace namespace within accountId; empty means the account's unscoped queues
         * @param name queue name to check existence of
         * @return true if the queue exists there
         */
        [[nodiscard]]
        bool queueExists(const std::string &accountId, const std::string &nameSpace, const std::string &name) const override;

        /**
         * @brief Get the total number of modules
         *
         * @param accountId account ID owning the queues
         * @param namespaceName namespace to count queues in
         * @param prefix only count queues whose name starts with this prefix; empty means no filter
         * @return total number of modules
         */
        [[nodiscard]]
        long countQueues(const std::string &accountId, const std::string &namespaceName, const std::string &prefix, bool includeInternal = false, MatchType matchType = MatchType::Prefix) const override;

        /**
         * @brief Delete all modules
         */
        void clearQueues() override;

        /**
         * @brief Update or insert a message
         *
         * @param message message entity
         */
        void upsertMessage(const Entity::EQS::Message &message) override;

        std::optional<Entity::EQS::Message> updateMessageBody(const std::string &messageId, const std::string &body) override;

        /**
         * @brief Sends a message to a queue
         *
         * @param messageId messageId
         * @param ern message ERN
         * @param queueErn queue ERN
         * @param body message body
         * @param attributes message attributes
         * @param priority message priority; defaults to MEDIUM
         * @return the newly created message entity
         */
        Entity::EQS::Message sendMessage(const std::string &messageId, const std::string &ern, const std::string &queueErn, const std::string &body, const std::map<std::string, Entity::COM::Variant> &attributes, const std::map<std::string, Entity::COM::Variant> &systemAttributes, Entity::EQS::MessagePriority priority) override;

        std::vector<Entity::EQS::Message> sendMessages(const std::string &queueErn, const std::vector<MessageDraft> &drafts) override;

        /**
         * @brief Receives up to maxCount available messages from a queue, long-polling for up to waitTime seconds
         *
         * @param queueErn queue ERN
         * @param maxCount maximal number of messages to return
         * @param waitTime maximal number of seconds to wait for messages to become available
         * @return up to maxCount messages; empty if none became available within waitTime
         */
        std::vector<Entity::EQS::Message> receiveMessages(const std::string &queueErn, long maxCount, long waitTime) override;

        /**
         * @brief Opens the change stream that wakes waiting receives when a message is sent to
         * their queue from any process - see ChangeWaiters.
         */
        void startReceiveWatch() override;

        /**
         * @brief Deletes a message entity
         *
         * @param receiptHandle receipt handle of the message
         */
        void deleteMessage(const std::string &receiptHandle) override;

        /**
         * @brief Deletes a message entity by message ID, regardless of its current status
         *
         * @param messageId message ID of the message
         */
        void deleteMessageById(const std::string &messageId) override;

        /**
         * @brief Deletes all messages of a queue
         *
         * @param queueErn queue ERN
         */
        void purgeQueue(const std::string &queueErn) override;

        /**
         * @brief Deletes all messages of every queue in a region/account/nameSpace
         *
         * @param region region of the queues to purge
         * @param accountId account ID of the queues to purge
         * @param nameSpace namespace of the queues to purge; empty purges every namespace
         */
        void purgeAllQueues(const std::string &region, const std::string &accountId, const std::string &nameSpace) override;

        /**
         * @brief Find by message name
         *
         * @param name message name
         * @return optional message
         */
        [[nodiscard]]
        std::optional<Entity::EQS::Message> findMessageByName(const std::string &name) const override;

        /**
         * @brief Find by message ID
         *
         * @param oid message OID
         * @return optional message
         */
        [[nodiscard]]
        std::optional<Entity::EQS::Message> findMessageById(const std::string &oid) const override;

        /**
         * @brief Find all messages
         *
         * @return list of all message entities.
         */
        [[nodiscard]]
        std::vector<Entity::EQS::Message> findAllMessages() const override;

        /**
         * @brief Lists a queue's messages without receiving them, paginated and sorted.
         *
         * @param queueErn ERN of the queue whose messages are listed.
         * @param pageSize maximum number of messages to return, or <= 0 for no limit.
         * @param pageIndex zero-based page index.
         * @param sortColumn message field to sort ascending by; empty leaves the order unspecified.
         * @param sortDirection direction of sort by (e.g. "asc", "desc"); empty means unsorted
         * @param bodyMatch only messages whose body matches this text, per matchType; empty lists all.
         * @param matchType how bodyMatch is matched against the body.
         * @return the requested page of messages.
         */
        [[nodiscard]]
        std::vector<Entity::EQS::Message> listMessages(const std::string &queueErn, long pageSize, long pageIndex, const std::string &sortColumn, const std::string &sortDirection,
                                                       const std::string &bodyMatch = {}, MatchType matchType = MatchType::Prefix) const override;

        /**
         * @brief Check the existence of the module by name
         *
         * @param messageId module name check existence
         * @return true if module exists
         */
        [[nodiscard]]
        bool messageExists(const std::string &messageId) const override;

        /**
         * @brief Get the total number of modules
         *
         * @return total number of modules
         */
        [[nodiscard]]
        long countMessages() const override;

        /**
         * @brief Get the total number of messages of a queue
         *
         * @param queueErn queue ERN
         * @param bodyMatch only messages whose body matches this text, per matchType; empty counts all.
         * @param matchType how bodyMatch is matched against the body.
         * @return total number of messages of the queue
         */
        [[nodiscard]]
        long countMessages(const std::string &queueErn, const std::string &bodyMatch = {}, MatchType matchType = MatchType::Prefix) const override;

        /**
         * @brief Delete all modules
         */
        void clearMessages() override;

        /**
         * @brief Makes messages visible again once their visibility timeout has elapsed
         *
         * @return number of messages that were reset to status "INITIAL"
         */
        long resetExpiredMessages() override;

        /**
         * @brief Recounts every queue's messages in one grouped scan and stores the totals.
         *
         * @par
         * One aggregation for the whole installation rather than a count per queue: grouping the
         * message collection by (queueErn, status) is a single index scan, and at any queue count
         * above one that beats counting each queue separately. Summing the bytes is the expensive
         * half - "size" is not in the index, so that part fetches documents - which is why this
         * runs on a timer rather than on a read.
         */
        void recountQueues() override;

        /**
         * @brief Adds to a queue's counters with one `$inc`, coalesced over a short interval.
         *
         * @par
         * The adjustment is added to what this process is already holding for that queue and
         * written out once the oldest pending adjustment is older than kCounterFlushInterval.
         * Every producer and consumer of a queue shares its one row, so writing that row per
         * message is what made maintaining these counters unaffordable before: it turns a queue
         * into a serialisation point, and the database spends its time on write conflicts. Held
         * for a quarter of a second, a thousand messages cost one write instead of a thousand.
         *
         * @par
         * What this costs is that the last fraction of a second of traffic is in memory rather
         * than in the database, and a process killed in that window takes its pending adjustment
         * with it. That is the same drift the TTL index causes, and the same thing corrects it -
         * see recountQueues().
         */
        void adjustQueueCounters(const std::string &queueErn, long availableDelta, long invisibleDelta,
                                 long delayedDelta, long sizeDelta) override;

        void flushQueueCounters() override;

    private:

        static constexpr auto DATABASE_NAME = "euclid";
        static constexpr auto QUEUE_COLLECTION = "eqs_queue";
        static constexpr auto MESSAGE_COLLECTION = "eqs_message";

        /**
         * @brief Creates the indexes required for efficient message lookup, if they do not already exist.
         *
         * Without these, receiveMessages()/deleteMessage()/upsertMessage() degrade to full collection
         * scans over sqs_message as it grows, which under concurrent load causes receives to stall.
         */
        static void ensureIndexes();

        /**
         * @brief Builds the (queueErn, status, size) index recountQueues() reads instead of the
         * messages, in the background.
         */
        static void ensureRecountIndex();

        /**
         * @brief The parts of a queue that decide what happens to a message, cached per queue.
         *
         * @par
         * Every send and every receive needs these four values, and reading them cost one round
         * trip per message - the most frequent query in the module. They can be cached because EQS
         * has no action that changes them: visibility, delay, the retry limit and the dead letter
         * queue are fixed when a queue is created, and only its tags and counters change
         * afterwards. Counters are deliberately NOT cached - findQueueByErn() still reads the
         * queue for anything that shows them.
         */
        struct QueueConfig {
            long visibility{};
            long delay{};
            long maxReceiveCount{};
            long retentionPeriod{};
            std::string deadLetterQueueErn;
            std::chrono::steady_clock::time_point readAt;
        };

        /**
         * @brief Reads a queue's configuration, from the cache when it is there.
         *
         * @par
         * Returns nothing for a queue that does not exist, and does not remember that answer - a
         * queue created by another instance has to become visible without waiting for anything to
         * expire. Entries do expire, so that a queue deleted by another instance stops being used
         * here within kQueueConfigTtl rather than for the life of the process.
         */
        static std::optional<QueueConfig> queueConfig(const std::string &ern);

        /**
         * @brief Drops one queue's cached configuration, for the deletes that happen here.
         */
        static void forgetQueueConfig(const std::string &ern);

        // Short enough that another instance's create/delete converges quickly, long enough that
        // a queue's configuration is read once per queue rather than once per message.
        static constexpr auto kQueueConfigTtl = std::chrono::seconds(30);

        // How many find-claim-read passes one receive makes per priority to fill its share. Each
        // claims everything it finds, so a second pass is only for messages a sibling took first
        // or the dead letter queue did; more than a few means the tier is being fought over, and
        // the caller is better answered with what it has.
        static constexpr int kClaimPasses = 4;

        static inline std::mutex _queueConfigMutex;
        static inline std::unordered_map<std::string, QueueConfig> _queueConfigs;

        /**
         * @brief Counter adjustments made but not yet written, for one queue.
         */
        struct PendingCounters {
            long available{};
            long invisible{};
            long delayed{};
            long size{};
            std::chrono::steady_clock::time_point since;
        };

        /**
         * @brief Takes a deleted message out of whichever counter was holding it.
         *
         * @param message the message as it was when it was removed, which is what its status is
         * read from
         */
        void adjustForDeleted(const Entity::EQS::Message &message);

        /**
         * @brief Writes out every pending adjustment whose wait is over, and any at all when
         * `force` is set.
         *
         * @par
         * Walks the whole pending set rather than only the queue just adjusted: a queue that has
         * gone quiet would otherwise hold its last adjustment until something else touched it,
         * and "the queue that just drained" is exactly the one somebody is looking at.
         */
        static void flushPendingCounters(bool force);

        /**
         * @brief Writes one queue's accumulated deltas.
         */
        static void writeCounters(const std::string &queueErn, const PendingCounters &pending);

        // Long enough that a busy queue's row is written a handful of times a second instead of
        // thousands, short enough that nobody watching a queue drain notices the lag.
        static constexpr auto kCounterFlushInterval = std::chrono::milliseconds(250);

        static inline std::mutex _pendingCountersMutex;
        static inline std::unordered_map<std::string, PendingCounters> _pendingCounters;

        // Waiting receives, keyed by queue ERN, and shared by every instance of this class in the
        // process the way the caches above are. Woken by the change stream for an AVAILABLE
        // message inserted anywhere, and directly for anything this process makes available.
        // The fallback covers the rest - another process's visibility reset or redrive: 2 s while
        // the stream runs, and while it does not, the 100 ms the old poll loop slept.
        static inline ChangeWaiters _receiveWaiters{"EQS receive", std::chrono::seconds(2), std::chrono::milliseconds(100)};

    };

}// namespace Euclid::Database