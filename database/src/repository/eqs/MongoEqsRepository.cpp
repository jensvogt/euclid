// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//
// Created by vogje01 on 29/05/2023.
//

// C++ includes
#include <algorithm>
#include <array>
#include <chrono>
#include <map>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

// Euclid includes
#include <euclid/core/Configuration.h>
#include <euclid/core/ContentTypeUtils.h>
#include <euclid/core/CryptoUtils.h>
#include <euclid/core/TtlCache.h>
#include <euclid/core/UuidUtils.h>
#include <euclid/core/monitoring/MonitoringTimer.h>
#include <bsoncxx/builder/concatenate.hpp>

#include <euclid/database/repository/eqs/MongoEqsRepository.h>
#include <euclid/database/BackgroundIndex.h>
#include <euclid/database/MatchType.h>

#include <boost/chrono/system_clocks.hpp>

namespace Euclid::Database {

    namespace {
        // Where this repository's time actually goes, one series per operation - the same pair of
        // metrics the modules record for their actions ("eqs-service-time"/"eqs-service-count",
        // labelled by method), one layer down and labelled by repository operation instead.
        //
        // The point of measuring here rather than at the action is that an action's cost is not
        // its database cost: "receive-messages" spends most of a long poll asleep, and what it
        // does against the database in between is several queries per 100ms attempt. Only the
        // operations below are timed, never the waiting.
        constexpr auto kRepositoryTimer = "eqs-repository-time";
        constexpr auto kRepositoryCounter = "eqs-repository-count";

        /**
         * @brief How long a message lives when its queue has not been given a period of its own.
         *
         * Read per send rather than once, because Configuration is an in-memory lookup and an
         * operator who changes the setting should not have to restart the module to mean it.
         */
        long defaultRetentionPeriod() {
            const auto configured = Core::Configuration::instance().getOr<int>(
                    "euclid.modules.eqs.retention-period", static_cast<int>(Entity::EQS::kDefaultRetentionPeriod));
            return configured > 0 ? configured : Entity::EQS::kDefaultRetentionPeriod;
        }

        /**
         * @brief The queues the per-message paths look up, by ERN - see findQueueByErnCached().
         *
         * @par
         * Every send, every receive and every subscription delivery read the queue's whole record
         * before doing anything else, and the record changes perhaps a few times in a queue's life.
         * Short by default because EQS runs as a pool: what another instance changes is seen here
         * only when the entry runs out. The TTL is read once, when the first lookup builds this.
         */
        Core::TtlCache<std::string, Entity::EQS::Queue> &queueCache() {
            static Core::TtlCache<std::string, Entity::EQS::Queue> cache{
                    std::chrono::seconds(std::max(0L, Core::Configuration::instance().getOr<long>("euclid.modules.eqs.queue-cache-seconds", 5))),
                    4096, false};
            return cache;
        }
    }

    std::optional<Entity::EQS::Queue> MongoEqsRepository::findQueueByErnCached(const std::string &ern) const {
        return queueCache().get(ern, [this](const std::string &key) { return findQueueByErn(key); });
    }

    MongoEqsRepository::MongoEqsRepository() {
        // Deferred rather than done here: on the EMD backend a repository can be constructed before
        // the module that holds the store is listening, and a constructor gets no second chance.
        Database::instance().onReachable(&ensureIndexes);
    }

    std::optional<MongoEqsRepository::QueueConfig> MongoEqsRepository::queueConfig(const std::string &ern) {

        const auto now = std::chrono::steady_clock::now();
        {
            std::lock_guard lock(_queueConfigMutex);
            if (const auto it = _queueConfigs.find(ern); it != _queueConfigs.end() && now - it->second.readAt < kQueueConfigTtl) {
                return it->second;
            }
        }

        // Timed like any other read, so the cache's effect is visible as this operation's count
        // falling rather than as time disappearing from the module.
        Core::Monitoring::MonitoringTimer measure(kRepositoryTimer, kRepositoryCounter, "operation", "queueConfigRead");

        auto queueCollection = Database::instance().collection(QUEUE_COLLECTION);
        const auto result = queueCollection.find_one(make_document(kvp("ern", ern)));
        if (!result) return std::nullopt;

        const auto queue = Entity::EQS::Queue::fromDocument(result->view());
        QueueConfig config{
                .visibility = queue.visibility,
                .delay = queue.delay,
                .maxReceiveCount = queue.maxReceiveCount,
                .retentionPeriod = queue.retentionPeriod,
                .deadLetterQueueErn = queue.deadLetterQueueErn,
                .readAt = now};
        {
            std::lock_guard lock(_queueConfigMutex);
            _queueConfigs[ern] = config;
        }
        return config;
    }

    void MongoEqsRepository::adjustForDeleted(const Entity::EQS::Message &message) {

        // Which counter a message was being held in is decided by its status, so a delete has to
        // take it out of that one: subtracting from "available" whatever the status was would
        // leave a queue reporting messages it no longer has as receivable, and the claimed ones
        // as still claimed.
        switch (message.status) {
            case Entity::EQS::MessageStatus::INVISIBLE:
                adjustQueueCounters(message.queueErn, 0, -1, 0, -message.size);
                break;
            case Entity::EQS::MessageStatus::DELAYED:
                adjustQueueCounters(message.queueErn, 0, 0, -1, -message.size);
                break;
            default:
                adjustQueueCounters(message.queueErn, -1, 0, 0, -message.size);
                break;
        }
    }

    void MongoEqsRepository::adjustQueueCounters(const std::string &queueErn, const long availableDelta, const long invisibleDelta,
                                                 const long delayedDelta, const long sizeDelta) {

        Core::Monitoring::MonitoringTimer measure(kRepositoryTimer, kRepositoryCounter, "operation", "adjustQueueCounters");

        if (availableDelta == 0 && invisibleDelta == 0 && delayedDelta == 0 && sizeDelta == 0) return;

        {
            std::lock_guard lock(_pendingCountersMutex);
            auto &pending = _pendingCounters[queueErn];
            if (pending.available == 0 && pending.invisible == 0 && pending.delayed == 0 && pending.size == 0) {
                pending.since = std::chrono::steady_clock::now();
            }
            pending.available += availableDelta;
            pending.invisible += invisibleDelta;
            pending.delayed += delayedDelta;
            pending.size += sizeDelta;
        }

        flushPendingCounters(false);
    }

    void MongoEqsRepository::flushQueueCounters() {
        flushPendingCounters(true);
    }

    void MongoEqsRepository::flushPendingCounters(const bool force) {

        std::vector<std::pair<std::string, PendingCounters>> due;
        {
            std::lock_guard lock(_pendingCountersMutex);
            const auto now = std::chrono::steady_clock::now();
            for (auto it = _pendingCounters.begin(); it != _pendingCounters.end();) {
                if (force || now - it->second.since >= kCounterFlushInterval) {
                    due.emplace_back(it->first, it->second);
                    it = _pendingCounters.erase(it);
                } else {
                    ++it;
                }
            }
        }

        // Written outside the lock: these are round trips to the database, and holding the lock
        // across them would serialise every producer in this process on the thing that exists to
        // keep them off one another.
        for (const auto &[queueErn, pending]: due) {
            writeCounters(queueErn, pending);
        }
    }

    void MongoEqsRepository::writeCounters(const std::string &queueErn, const PendingCounters &pending) {

        try {
            auto queueCollection = Database::instance().collection(QUEUE_COLLECTION);
            const auto filter = make_document(kvp("ern", queueErn));

            // One round trip, and the database does the addition - so two instances adjusting the
            // same queue both land instead of one overwriting the other.
            std::ignore = queueCollection.update_one(filter.view(),
                                                     make_document(kvp("$inc", make_document(
                                                                               kvp("available", static_cast<int64_t>(pending.available)),
                                                                               kvp("invisible", static_cast<int64_t>(pending.invisible)),
                                                                               kvp("delayed", static_cast<int64_t>(pending.delayed)),
                                                                               kvp("size", static_cast<int64_t>(pending.size)))),
                                                                   kvp("$currentDate", make_document(kvp("modified", true))))
                                                             .view());

            // Only a subtraction can go below zero, so a send pays for one round trip and not
            // five. With atomic arithmetic a negative can only mean something was counted twice,
            // which is a defect - clamping where it is found keeps the next adjustment from
            // compounding it, and recountQueues() puts the true number back on its next pass.
            const auto clamp = [&](const std::string &field, const long delta) {
                if (delta >= 0) return;
                std::ignore = queueCollection.update_one(
                        make_document(kvp("ern", queueErn), kvp(field, make_document(kvp("$lt", 0)))).view(),
                        make_document(kvp("$set", make_document(kvp(field, static_cast<int64_t>(0))))).view());
            };
            clamp("available", pending.available);
            clamp("invisible", pending.invisible);
            clamp("delayed", pending.delayed);
            clamp("size", pending.size);

        } catch (const std::exception &e) {
            log_error << "Adjust queue counters failed, ern: " << queueErn << ", error: " << e.what();
        }
    }

    void MongoEqsRepository::recountQueues() {

        Core::Monitoring::MonitoringTimer measure(kRepositoryTimer, kRepositoryCounter, "operation", "recount-queues");

        try {
            auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);
            auto queueCollection = Database::instance().collection(QUEUE_COLLECTION);

            // Grouped by queue and status, counted and summed - the one aggregation shape both
            // backends can answer, so a recount works with or without a server to run a pipeline
            // on. See Collection::group_count.
            struct Counts {
                long available{};
                long delayed{};
                long invisible{};
                long size{};
            };
            std::unordered_map<std::string, Counts> counted;

            // Hinted, because a bare grouping is never planned on an index - see ensureRecountIndex().
            const auto recountIndex = make_document(kvp("queueErn", 1), kvp("status", 1), kvp("size", 1));
            for (const auto &group: messageCollection.group_count({}, {"queueErn", "status"}, "size", recountIndex.view())) {

                const auto &ern = group.key[0];
                const auto &status = group.key[1];

                auto &counts = counted[ern];
                counts.size += group.sum;
                if (status == MessageStatusToString(Entity::EQS::MessageStatus::AVAILABLE)) counts.available += group.count;
                else if (status == MessageStatusToString(Entity::EQS::MessageStatus::DELAYED)) counts.delayed += group.count;
                else if (status == MessageStatusToString(Entity::EQS::MessageStatus::INVISIBLE)) counts.invisible += group.count;
            }

            // Every queue is written, including the ones the grouping did not mention: a queue
            // that has just been emptied is absent from it, and leaving its last non-zero counters
            // standing is exactly the drift this replaces.
            long queues = 0;
            for (auto cursor = queueCollection.find({}); auto doc: cursor) {
                const auto ernField = doc["ern"];
                if (!ernField || ernField.type() != bsoncxx::type::k_string) continue;
                const auto ern = std::string(ernField.get_string().value);

                const auto it = counted.find(ern);
                const Counts counts = it != counted.end() ? it->second : Counts{};
                std::ignore = queueCollection.update_one(make_document(kvp("ern", ern)).view(),
                                                         make_document(kvp("$set", make_document(
                                                                                   kvp("available", static_cast<int64_t>(counts.available)),
                                                                                   kvp("delayed", static_cast<int64_t>(counts.delayed)),
                                                                                   kvp("invisible", static_cast<int64_t>(counts.invisible)),
                                                                                   kvp("size", static_cast<int64_t>(counts.size)))))
                                                         .view());
                ++queues;
            }

            log_debug << "Queue counts recounted, queues: " << queues;

        } catch (const std::exception &e) {
            log_error << "Queue recount failed, error: " << e.what();
        }
    }

    void MongoEqsRepository::forgetQueueConfig(const std::string &ern) {
        {
            std::lock_guard lock(_queueConfigMutex);
            _queueConfigs.erase(ern);
        }
        // Both caches, from the one place every write and delete of a queue already passes.
        queueCache().erase(ern);
    }

    void MongoEqsRepository::ensureIndexes() {

        try {
            auto queueCollection = Database::instance().collection(QUEUE_COLLECTION);

            // Compound on (accountId, namespace, name) rather than name alone - queue names only
            // need to be unique within their own account/namespace, not globally. NOTE: replacing
            // a pre-existing unique index on "name" alone requires dropping that old index first
            // (Mongo won't do this automatically), and will fail if duplicate names already exist
            // across accounts in production data - this is an operational migration step.
            mongocxx::options::index queueNameOpts;
            queueNameOpts.unique(true);
            queueCollection.create_index(make_document(kvp("accountId", 1), kvp("namespace", 1), kvp("name", 1)), queueNameOpts);

            mongocxx::options::index queueErnOpts;
            queueErnOpts.unique(true);
            queueCollection.create_index(make_document(kvp("ern", 1)), queueErnOpts);

            auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);

            messageCollection.create_index(make_document(kvp("queueErn", 1), kvp("status", 1), kvp("priority", 1)));

            // What listMessages() pages over: one queue's messages, newest first. The compound
            // index above cannot serve it - it orders by status and priority within a queue, not
            // by time - and the standalone {created: 1} index cannot either, because it says
            // nothing about which queue a message is in.
            //
            // Left to choose between them the planner takes {created: 1}, since that at least
            // supplies the sort order and avoids a blocking sort. What it then does is walk the
            // whole collection in time order and fetch every document to test its queueErn:
            //
            //     LIMIT -> SKIP -> FETCH (filter: queueErn) -> IXSCAN {created: 1}
            //
            // On a queue holding 2.2 million of a collection's 3.6 million messages, the last
            // page of that examined all 3.6 million keys and fetched 3.6 million documents to
            // return eight rows, in 28 seconds - long enough that the UI asking for it gave up,
            // which is how this was noticed. Neither field alone is selective; the pair is.
            messageCollection.create_index(make_document(kvp("queueErn", 1), kvp("created", -1)));

            // Supports resetExpiredMessages()'s per-status sweeps (INVISIBLE, then DELAYED),
            // which filter by status alone - the compound index above can't serve that, since
            // queueErn is its leading field and isn't part of that filter.
            messageCollection.create_index(make_document(kvp("status", 1)));

            mongocxx::options::index receiptHandleOpts;
            receiptHandleOpts.sparse(true);
            messageCollection.create_index(make_document(kvp("receiptHandle", 1)), receiptHandleOpts);

            mongocxx::options::index messageIdOpts;
            messageIdOpts.unique(true);
            messageCollection.create_index(make_document(kvp("messageId", 1)), messageIdOpts);

            // Retention, enforced by the database. expireAfterSeconds is zero because the moment
            // is already in the document - the field is when the message expires, not when it was
            // written - which is the same shape ees_events uses for the events it keeps.
            //
            // A TTL index ignores a document that has no such field, so this removes nothing that
            // was sent before retention existed. Those queues stay as they are until somebody
            // empties them on purpose; what this stops is the next one filling up the same way.
            mongocxx::options::index expiresAtOpts;
            expiresAtOpts.expire_after(std::chrono::seconds(0));
            messageCollection.create_index(make_document(kvp("expiresAt", 1)), expiresAtOpts);

            ensureRecountIndex();

        } catch (const std::exception &e) {
            log_error << "Ensure SQS indexes failed, error: " << e.what();
        }
    }

    void MongoEqsRepository::ensureRecountIndex() {

        // Serves recountQueues(), which groups every message by queue and status and sums its
        // size - three fields, all of them here, so the recount reads the index and fetches no
        // message. Without it the grouping read the whole collection, bodies included: 39 GB and
        // 54 seconds over 3 million messages, every five minutes, on the database every send,
        // receive and delete is waiting on. Until it is built the recount's hint is refused and it
        // groups the slow way, as before. In the background - see EnsureIndexInBackground().
        EnsureIndexInBackground({
                .collection = MESSAGE_COLLECTION,
                .keys = make_document(kvp("queueErn", 1), kvp("status", 1), kvp("size", 1)),
                .partialFilter = std::nullopt,
                .sparse = false,
                .label = "EQS recount index",
                .afterBuilt = {},
        });
    }

    std::vector<Entity::EQS::Queue> MongoEqsRepository::listSourceQueues(const std::string &deadLetterQueueErn) const {

        std::vector<Entity::EQS::Queue> queues;
        if (deadLetterQueueErn.empty()) return queues;

        try {
            auto queueCollection = Database::instance().collection(QUEUE_COLLECTION);

            for (auto cursor = queueCollection.find(make_document(kvp("deadLetterQueueErn", deadLetterQueueErn)));
                 auto doc: cursor) {
                // fromDocument() is static and *returns* the queue - calling it on an instance
                // is legal and does nothing to that instance, so this used to push back a
                // default-constructed queue with an empty ERN. redrive-dlq then asked the
                // repository to move messages into "", which it refuses, and every redrive
                // reported "no source queue is recorded" no matter what the messages carried.
                queues.push_back(Entity::EQS::Queue::fromDocument(doc));
            }
        } catch (const std::exception &e) {
            log_error << "List source queues failed, dlqErn: " << deadLetterQueueErn << ", error: " << e.what();
        }
        return queues;
    }

    long MongoEqsRepository::redriveMessages(const std::string &deadLetterQueueErn, const std::string &targetQueueErn,
                                             const std::string &sourceQueueErn) {

        if (deadLetterQueueErn.empty() || targetQueueErn.empty()) return 0;

        try {
            auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);

            bsoncxx::builder::basic::document filter;
            filter.append(kvp("queueErn", deadLetterQueueErn));
            if (!sourceQueueErn.empty()) filter.append(kvp("sourceQueueErn", sourceQueueErn));

            // A redriven message starts again as though it were new: AVAILABLE, no receipt handle
            // from whatever last held it, and a receive count of zero so it gets the source
            // queue's full allowance rather than dying on the first failure. sourceQueueErn is
            // cleared because it is no longer in a dead letter queue and has no origin to return
            // to - it is back where it started.
            const auto update = make_document(
                    kvp("$set", make_document(
                                kvp("queueErn", targetQueueErn),
                                kvp("sourceQueueErn", ""),
                                kvp("status", MessageStatusToString(Entity::EQS::MessageStatus::AVAILABLE)),
                                kvp("receivedCount", 0),
                                kvp("receiptHandle", ""))),
                    kvp("$currentDate", make_document(kvp("modified", true))));

            // What is about to move, measured before it moves: update_many does not hand back the
            // documents it changed, and the bytes have to come off one queue and on to the other.
            // Affordable here in a way it would not be on the message path - a redrive is asked
            // for by a person, once, after something went wrong.
            long movedBytes = 0;
            for (const auto &group: messageCollection.group_count(filter.view(), {"queueErn"}, "size")) {
                movedBytes += group.sum;
            }

            const auto result = messageCollection.update_many(filter.view(), update.view());
            const auto moved = result ? static_cast<long>(result->modified_count()) : 0;

            // A message sitting in a dead letter queue is AVAILABLE there - that is what the move
            // into it set - so that is the counter it leaves, and the one it arrives in.
            if (moved > 0) {
                adjustQueueCounters(deadLetterQueueErn, -moved, 0, 0, -movedBytes);
                adjustQueueCounters(targetQueueErn, moved, 0, 0, movedBytes);
                _receiveWaiters.Wake(targetQueueErn);
            }

            log_info << "Messages redriven, dlqErn: " << deadLetterQueueErn << ", targetErn: " << targetQueueErn << ", count: " << moved;
            return moved;

        } catch (const std::exception &e) {
            log_error << "Redrive messages failed, dlqErn: " << deadLetterQueueErn << ", error: " << e.what();
        }
        return 0;
    }

    bool MongoEqsRepository::queueExists(const std::string &accountId, const std::string &nameSpace, const std::string &name) const {
        Core::Monitoring::MonitoringTimer measure(kRepositoryTimer, kRepositoryCounter, "operation", "queueExists");

        try {

            // All three fields, in the order the unique index names them, so the answer is about
            // the caller's own queue rather than about anyone in the installation holding the name.
            const auto query = make_document(kvp("accountId", accountId), kvp("namespace", nameSpace), kvp("name", name));

            auto queueCollection = Database::instance().collection(QUEUE_COLLECTION);

            const auto result = queueCollection.find_one(query.view());
            log_trace << "Sqs exists, accountId: " << accountId << ", namespace: " << nameSpace << ", name: " << name << ", exists: " << std::boolalpha << result.has_value();
            return result.has_value();

        } catch (const std::exception &e) {
            log_error << "Sqs exists failed, name: " << name << ", error: " << e.what();
        }
        return false;
    }

    std::optional<Entity::EQS::Queue> MongoEqsRepository::findQueueById(const std::string &oid) const {
        Core::Monitoring::MonitoringTimer measure(kRepositoryTimer, kRepositoryCounter, "operation", "findQueueById");

        try {

            document document;
            document.append(kvp("_id", oid));

            auto queueCollection = Database::instance().collection(QUEUE_COLLECTION);

            if (auto mResult = queueCollection.find_one(document.view())) {
                return Entity::EQS::Queue::fromDocument(mResult->view());
            }

        } catch (const std::exception &e) {
            log_error << "Get queues by ID failed, error: " << e.what();
        }
        return {};
    }

    std::optional<Entity::EQS::Queue> MongoEqsRepository::findQueueByName(const std::string &accountId, const std::string &nameSpace, const std::string &name) const {
        Core::Monitoring::MonitoringTimer measure(kRepositoryTimer, kRepositoryCounter, "operation", "findQueueByName");

        try {

            auto queueCollection = Database::instance().collection(QUEUE_COLLECTION);

            // A name identifies a queue only together with the account and namespace that own it,
            // so resolving one without them would hand a caller somebody else's queue - which is
            // also how it would have received its messages, since everything downstream works off
            // the ERN this returns.
            const auto filter = make_document(kvp("accountId", accountId), kvp("namespace", nameSpace), kvp("name", name));
            if (auto mResult = queueCollection.find_one(filter.view())) {
                return Entity::EQS::Queue::fromDocument(mResult.value());
            }

        } catch (const std::exception &e) {
            log_error << "Get queues by name failed, name: " << name << " error: " << e.what();
        }
        return {};
    }

    std::optional<Entity::EQS::Queue> MongoEqsRepository::findQueueByErn(const std::string &ern) const {
        Core::Monitoring::MonitoringTimer measure(kRepositoryTimer, kRepositoryCounter, "operation", "findQueueByErn");

        try {

            auto queueCollection = Database::instance().collection(QUEUE_COLLECTION);

            if (auto mResult = queueCollection.find_one(make_document(kvp("ern", ern)))) {
                return Entity::EQS::Queue::fromDocument(mResult.value());
            }

        } catch (const std::exception &e) {
            log_error << "Get queues by ERN failed, ern: " << ern << " error: " << e.what();
        }
        return {};
    }

    std::vector<Entity::EQS::Queue> MongoEqsRepository::listQueues(const std::string &accountId, const std::string &namespaceName, const std::string &prefix, const long pageSize, const long pageIndex, const std::string &sortColumn, const std::string &sortDirection, const bool includeInternal, const MatchType matchType) const {
        Core::Monitoring::MonitoringTimer measure(kRepositoryTimer, kRepositoryCounter, "operation", "listQueues");

        try {

            document filter = {};
            filter.append(kvp("accountId", accountId));
            if (!namespaceName.empty()) {
                filter.append(kvp("namespace", namespaceName));
            }
            if (!prefix.empty()) {
                filter.append(kvp("name", make_document(kvp("$regex", MatchPattern(prefix, matchType)))));
            }
            // euclid's own plumbing is not somebody's queue to look at, unless the caller has
            // asked for it and is entitled to (the module decides that, not this layer). "$ne:
            // true" rather than "false" so a queue stored before the flag existed - which carries
            // no such field - is still listed.
            if (!includeInternal) {
                filter.append(kvp("internal", make_document(kvp("$ne", true))));
            }

            mongocxx::options::find opts;
            if (!sortColumn.empty()) {
                opts.sort(make_document(kvp(sortColumn, sortDirection == "asc" ? 1 : -1)));
            }
            if (pageSize > 0) {
                opts.limit(pageSize);
                opts.skip(std::max<long>(pageIndex, 0) * pageSize);
            }

            std::vector<Entity::EQS::Queue> queues;
            auto queueCollection = Database::instance().collection(QUEUE_COLLECTION);

            for (auto queueCursor = queueCollection.find(filter.view(), opts); auto queue: queueCursor) {
                queues.push_back(Entity::EQS::Queue::fromDocument(queue));
            }
            return queues;

        } catch (const std::exception &e) {

            log_error << "Get EQS queues failed, error: " << e.what();
            return {};
        }
    }

    Entity::EQS::Queue MongoEqsRepository::upsertQueue(Entity::EQS::Queue &queue) {
        Core::Monitoring::MonitoringTimer measure(kRepositoryTimer, kRepositoryCounter, "operation", "upsertQueue");

        try {

            const auto filter = make_document(kvp("accountId", queue.accountId), kvp("namespace", queue.nameSpace), kvp("name", queue.name));
            const auto update = make_document(
                    kvp("$set", queue.toDocument()),
                    kvp("$setOnInsert", make_document(
                                kvp("created", bsoncxx::types::b_date{
                                            std::chrono::duration_cast<std::chrono::milliseconds>(
                                                    queue.created.time_since_epoch())
                                    })
                                )),
                    kvp("$currentDate", make_document(
                                kvp("modified", true)
                                )));

            mongocxx::options::find_one_and_update opts;
            opts.upsert(true);
            opts.return_document(mongocxx::options::return_document::k_after);

            auto queueCollection = Database::instance().collection(QUEUE_COLLECTION);

            if (auto result = queueCollection.find_one_and_update(filter.view(), update.view(), opts)) {
                auto stored = Entity::EQS::Queue::fromDocument(result->view());

                // Forgotten so the next send and receive read the queue as it now is - a stop, or a
                // new visibility, takes effect at once rather than a cache period later. After the
                // write, never before: a lookup starting in between would read the old record and
                // store it; one already reading is not stored, by the cache's generation. This
                // process's caches only - an EQS pool's other instances catch up as theirs expire.
                forgetQueueConfig(stored.ern);
                return stored;
            }
            throw std::runtime_error("upsert returned no document, name: " + queue.name);

        } catch (const std::exception &e) {
            log_error << "Upsert EQS queue failed, error: " << e.what();
            throw;
        }
    }

    long MongoEqsRepository::countQueues(const std::string &accountId, const std::string &namespaceName, const std::string &prefix, const bool includeInternal, const MatchType matchType) const {
        Core::Monitoring::MonitoringTimer measure(kRepositoryTimer, kRepositoryCounter, "operation", "countQueues");

        try {

            document filter = {};
            filter.append(kvp("accountId", accountId));
            if (!namespaceName.empty()) {
                filter.append(kvp("namespace", namespaceName));
            }
            if (!prefix.empty()) {
                filter.append(kvp("name", make_document(kvp("$regex", MatchPattern(prefix, matchType)))));
            }
            // euclid's own plumbing is not somebody's queue to look at, unless the caller has
            // asked for it and is entitled to (the module decides that, not this layer). "$ne:
            // true" rather than "false" so a queue stored before the flag existed - which carries
            // no such field - is still listed.
            if (!includeInternal) {
                filter.append(kvp("internal", make_document(kvp("$ne", true))));
            }

            auto queueCollection = Database::instance().collection(QUEUE_COLLECTION);

            const int64_t count = queueCollection.count_documents(filter.extract());
            log_trace << "Service state: " << std::boolalpha << count;
            return static_cast<int>(count);

        } catch (const std::exception &e) {

            log_error << "Service exists failed, error: " << e.what();
        }
        return -1;
    }

    void MongoEqsRepository::removeQueueByName(const std::string &accountId, const std::string &nameSpace, const std::string &name) {
        Core::Monitoring::MonitoringTimer measure(kRepositoryTimer, kRepositoryCounter, "operation", "removeQueueByName");

        try {
            auto queueCollection = Database::instance().collection(QUEUE_COLLECTION);
            auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);

            // Matches the unique index, so this deletes the one queue the caller named. Filtered
            // on the name alone it deleted every account's queue of that name, along with all of
            // their messages.
            const auto filter = make_document(kvp("accountId", accountId), kvp("namespace", nameSpace), kvp("name", name));

            std::vector<std::string> erns;
            for (auto cursor = queueCollection.find(filter.view()); auto doc: cursor) {
                if (const auto ernField = doc["ern"]; ernField && ernField.type() == bsoncxx::type::k_string) {
                    erns.emplace_back(ernField.get_string().value);
                }
            }

            const auto result = queueCollection.delete_many(filter.view());
            log_debug << "EQS deleted, count: " << result->deleted_count();
            for (const auto &ern: erns) forgetQueueConfig(ern);

            if (!erns.empty()) {
                array ernArray;
                for (const auto &ern: erns) ernArray.append(ern);
                const auto messageResult = messageCollection.delete_many(make_document(kvp("queueErn", make_document(kvp("$in", ernArray.view())))));
                log_debug << "EQS messages deleted, count: " << messageResult->deleted_count();
            }

        } catch (const std::exception &e) {

            log_error << "Delete queues failed, error: " << e.what();
        }

    }

    void MongoEqsRepository::deleteQueueByErn(const std::string &ern) {
        Core::Monitoring::MonitoringTimer measure(kRepositoryTimer, kRepositoryCounter, "operation", "deleteQueueByErn");
        forgetQueueConfig(ern);

        try {
            auto queueCollection = Database::instance().collection(QUEUE_COLLECTION);
            auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);

            const auto result = queueCollection.delete_many(make_document(kvp("ern", ern)));
            log_debug << "EQS deleted, count: " << result->deleted_count();

            // Again after the delete, for the same reason upsertQueue forgets after its write: a
            // lookup between the first forgetting and the delete would have stored the queue
            // that is now gone.
            forgetQueueConfig(ern);

            const auto messageResult = messageCollection.delete_many(make_document(kvp("queueErn", ern)));
            log_debug << "EQS messages deleted, count: " << messageResult->deleted_count();

        } catch (const std::exception &e) {

            log_error << "Delete queues failed, error: " << e.what();
        }

    }

    void MongoEqsRepository::clearQueues() {
        Core::Monitoring::MonitoringTimer measure(kRepositoryTimer, kRepositoryCounter, "operation", "clearQueues");
        {
            std::lock_guard lock(_queueConfigMutex);
            _queueConfigs.clear();
        }
        queueCache().clear();

        try {
            auto queueCollection = Database::instance().collection(QUEUE_COLLECTION);

            const auto result = queueCollection.delete_many({});
            log_debug << "All queues deleted, count: " << result->deleted_count();

        } catch (const std::exception &e) {
            log_error << "Delete all queues queues failed, error: " << e.what();
        }
        // After the delete as well - see deleteQueueByErn.
        queueCache().clear();
    }

    bool MongoEqsRepository::messageExists(const std::string &messageId) const {
        Core::Monitoring::MonitoringTimer measure(kRepositoryTimer, kRepositoryCounter, "operation", "messageExists");

        try {
            const auto query = make_document(
                    kvp("messageId", messageId));
            auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);

            const auto result = messageCollection.find_one(query.view());
            return result.has_value();
        } catch (const std::exception &e) {
            log_error << "Message exists failed, messageId: " << messageId << ", error: " << e.what();
        }
        return false;
    }

    std::optional<Entity::EQS::Message> MongoEqsRepository::findMessageById(const std::string &oid) const {
        Core::Monitoring::MonitoringTimer measure(kRepositoryTimer, kRepositoryCounter, "operation", "findMessageById");

        try {
            const auto query = make_document(
                    kvp("_id", oid));
            auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);

            if (auto mResult = messageCollection.find_one(query.view())) {
                Entity::EQS::Message message;
                message.FromDocument(mResult->view());
                return message;
            }
        } catch (const std::exception &e) {
            log_error << "Get message by ID failed, error: " << e.what();
        }
        return {};
    }

    std::optional<Entity::EQS::Message> MongoEqsRepository::findMessageByName(const std::string &messageId) const {
        Core::Monitoring::MonitoringTimer measure(kRepositoryTimer, kRepositoryCounter, "operation", "findMessageByName");

        try {
            const auto query = make_document(
                    kvp("messageId", messageId));
            auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);

            if (auto mResult = messageCollection.find_one(query.view())) {
                Entity::EQS::Message message;
                message.FromDocument(mResult->view());
                return message;
            }
        } catch (const std::exception &e) {
            log_error << "Get message by messageId failed, error: " << e.what();
        }
        return {};
    }

    std::vector<Entity::EQS::Message> MongoEqsRepository::findAllMessages() const {
        Core::Monitoring::MonitoringTimer measure(kRepositoryTimer, kRepositoryCounter, "operation", "findAllMessages");

        try {
            std::vector<Entity::EQS::Message> messages;
            auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);

            for (auto cursor = messageCollection.find({}); auto doc: cursor) {
                Entity::EQS::Message message;
                message.FromDocument(doc);
                messages.push_back(std::move(message));
            }
            return messages;
        } catch (const std::exception &e) {
            log_error << "Get all messages failed, error: " << e.what();
        }
        return {};
    }

    namespace {
        // One queue's messages, narrowed by body when asked - the same filter for a page and for
        // its total, so the total counts what the pages hold. queueErn stays the leading equality,
        // so the (queueErn, created) index still picks the queue's messages; only those are
        // tested against the expression.
        bsoncxx::document::value MessagesOfQueue(const std::string &queueErn, const std::string &bodyMatch, const MatchType matchType) {
            bsoncxx::builder::basic::document filter;
            filter.append(kvp("queueErn", queueErn));
            if (!bodyMatch.empty()) {
                filter.append(kvp("body", make_document(kvp("$regex", MatchPattern(bodyMatch, matchType)))));
            }
            return filter.extract();
        }
    }// namespace

    std::vector<Entity::EQS::Message> MongoEqsRepository::listMessages(const std::string &queueErn, const long pageSize, const long pageIndex, const std::string &sortColumn, const std::string &sortDirection,
                                                                       const std::string &bodyMatch, const MatchType matchType) const {
        Core::Monitoring::MonitoringTimer measure(kRepositoryTimer, kRepositoryCounter, "operation", "listMessages");

        std::vector<Entity::EQS::Message> messages;
        try {
            const auto filter = MessagesOfQueue(queueErn, bodyMatch, matchType);

            mongocxx::options::find opts;
            if (!sortColumn.empty()) {
                opts.sort(make_document(kvp(sortColumn, sortDirection == "asc" ? 1 : -1)));
            }
            if (pageSize > 0) {
                opts.limit(pageSize);
                opts.skip(std::max<long>(pageIndex, 0) * pageSize);
            }

            auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);

            for (auto cursor = messageCollection.find(filter.view(), opts); auto doc: cursor) {
                Entity::EQS::Message message;
                message.FromDocument(doc);
                messages.push_back(std::move(message));
            }

        } catch (const std::exception &e) {
            log_error << "List messages failed, queueErn: " << queueErn << ", error: " << e.what();
        }
        return messages;
    }

    void MongoEqsRepository::upsertMessage(const Entity::EQS::Message &message) {
        Core::Monitoring::MonitoringTimer measure(kRepositoryTimer, kRepositoryCounter, "operation", "upsertMessage");

        try {
            const auto filter = make_document(kvp("messageId", message.messageId));
            const auto update = make_document(
                    kvp("$set", message.ToDocument()),
                    kvp("$setOnInsert", make_document(
                                kvp("created", bsoncxx::types::b_date{
                                            std::chrono::duration_cast<std::chrono::milliseconds>(
                                                    message.created.time_since_epoch())
                                    }))),
                    kvp("$currentDate", make_document(kvp("modified", true))));

            mongocxx::options::update opts;
            opts.upsert(true);

            const auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);

            std::ignore = messageCollection.update_one(filter.view(), update.view(), opts);

        } catch (const std::exception &e) {
            log_error << "Upsert message failed, error: " << e.what();
        }
    }

    std::optional<Entity::EQS::Message> MongoEqsRepository::updateMessageBody(const std::string &messageId, const std::string &body) {
        Core::Monitoring::MonitoringTimer measure(kRepositoryTimer, kRepositoryCounter, "operation", "updateMessageBody");

        try {
            const auto newSize = static_cast<int64_t>(body.size());

            // The three that move together. contentType is derived from the body here exactly as
            // sendMessage() derives it, so a message that was JSON and becomes plain text says so -
            // a stored content type describing what the message used to hold is worse than none.
            const auto update = make_document(
                    kvp("$set", make_document(
                                kvp("body", body),
                                kvp("size", newSize),
                                kvp("contentType", Core::ContentTypeUtils::fromContent(body)))),
                    kvp("$currentDate", make_document(kvp("modified", true))));

            const auto filter = make_document(kvp("messageId", messageId));
            auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);

            // The document as it was, because its size is what the queue's byte total was built
            // from and there is no reading it once the swap has happened. One atomic operation, so
            // two callers rewriting the same message cannot both adjust from the same old size and
            // leave the queue counting a body neither of them stored.
            mongocxx::options::find_one_and_update opts;
            opts.return_document(mongocxx::options::return_document::k_before);

            const auto before = messageCollection.find_one_and_update(filter.view(), update.view(), opts);
            if (!before) return {};

            Entity::EQS::Message previous;
            previous.FromDocument(before->view());

            // Nothing to adjust when a correction is the same length as what it replaces, which is
            // the common case - and adjustQueueCounters coalesces, so the call is not free.
            if (const auto delta = static_cast<long>(newSize) - previous.size; delta != 0) {
                adjustQueueCounters(previous.queueErn, 0, 0, 0, delta);
            }

            // Read back rather than assembled from `previous`: `modified` was stamped by the
            // server, and a caller told a timestamp this process invented would be told one that
            // does not match what any other reader sees.
            return findMessageByName(messageId);

        } catch (const std::exception &e) {
            log_error << "Update message body failed, messageId: " << messageId << ", error: " << e.what();
        }
        return {};
    }

    Entity::EQS::Message MongoEqsRepository::sendMessage(const std::string &messageId, const std::string &ern, const std::string &queueErn, const std::string &body, const std::map<std::string, Entity::COM::Variant> &attributes, const std::map<std::string, Entity::COM::Variant> &systemAttributes, const Entity::EQS::MessagePriority priority) {
        Core::Monitoring::MonitoringTimer measure(kRepositoryTimer, kRepositoryCounter, "operation", "sendMessage");

        Entity::EQS::Message message;
        message.ern = ern;
        message.queueErn = queueErn;
        message.body = body;
        message.size = static_cast<long>(body.size());
        message.messageId = messageId;
        message.contentType = Core::ContentTypeUtils::fromContent(message.body);
        message.attributes = attributes;
        message.systemAttributes = systemAttributes;
        message.status = Entity::EQS::MessageStatus::AVAILABLE;
        message.priority = priority;
        message.created = std::chrono::system_clock::now();
        message.modified = std::chrono::system_clock::now();

        try {

            auto queueCollection = Database::instance().collection(QUEUE_COLLECTION);
            auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);

            // The queue's own row is read once per queue rather than once per message: the four
            // fields a send needs cannot change after the queue is created (see queueConfig()).
            // What is left here are the two writes that genuinely differ per message - the insert,
            // and a counter adjustment that is coalesced rather than written per send, so the
            // queue's row is still not the thing every producer waits on.
            if (const auto queue = queueConfig(queueErn)) {
                message.visibilityTimeout = queue->visibility;
                if (queue->delay > 0) {
                    message.status = Entity::EQS::MessageStatus::DELAYED;
                    message.delayUntil = std::chrono::system_clock::now() + std::chrono::seconds(queue->delay);
                }
                // The whole of what retention costs a send: one date on the document. Removing the
                // message when the time comes is the TTL index's business and happens on the
                // database's schedule, not this module's.
                //
                // A queue that has not been given a period of its own - which includes every queue
                // written before retention existed - follows the installation's, rather than being
                // read as "never expires". Otherwise the queues that caused the problem would be
                // precisely the ones the fix exempted.
                const auto retention = queue->retentionPeriod > 0 ? queue->retentionPeriod : defaultRetentionPeriod();
                message.expiresAt = std::chrono::system_clock::now() + std::chrono::seconds(retention);
            }

            // ToDocument() deliberately carries no created/modified: upsertMessage() puts it in
            // $set, and Mongo refuses an update that touches the same path twice - which is what
            // it would be doing against the $setOnInsert and $currentDate that stamp those two
            // there. An insert has no such conflict and no server-side stamp either, so it adds
            // them here.
            //
            // Appended to the same document rather than restating its fields: the field list stays
            // in one place, and a field added to the entity later cannot be forgotten by this
            // path. A bsoncxx document is immutable once built - it owns a length-prefixed buffer
            // whose fields are packed end to end - so the way to add to one is to build a new one
            // around it, not to assign into it.
            const auto now = std::chrono::system_clock::now();
            const auto stamp = bsoncxx::types::b_date{std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch())};

            document doc;
            doc.append(concatenate(message.ToDocument().view()));
            doc.append(kvp("created", stamp), kvp("modified", stamp));

            std::ignore = messageCollection.insert_one(doc.view());

            // After the insert, so a counted message is always a stored one: the other order can
            // count a message that then fails to store, and nothing would ever take it back.
            const auto delayed = message.status == Entity::EQS::MessageStatus::DELAYED;
            adjustQueueCounters(queueErn, delayed ? 0 : 1, 0, delayed ? 1 : 0, message.size);
            if (!delayed) _receiveWaiters.Wake(queueErn);

            log_debug << "Message sent, ern: " << ern << ", messageId: " << message.messageId;

        } catch (const std::exception &e) {
            log_error << "Send message failed, ern: " << ern << ", error: " << e.what();
        }
        return message;
    }

    std::vector<Entity::EQS::Message> MongoEqsRepository::sendMessages(const std::string &queueErn,
                                                                      const std::vector<MessageDraft> &drafts) {
        Core::Monitoring::MonitoringTimer measure(kRepositoryTimer, kRepositoryCounter, "operation", "sendMessages");

        std::vector<Entity::EQS::Message> messages;
        if (drafts.empty()) return messages;

        try {
            auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);

            // Read once for the batch rather than once per message. It is cached for thirty
            // seconds anyway (see queueConfig), but taking it here also guarantees every message
            // in one batch is built against the same answer - a cache that expired midway through
            // would otherwise be able to split a batch across two versions of the queue.
            const auto queue = queueConfig(queueErn);

            const auto now = std::chrono::system_clock::now();
            const auto stamp = bsoncxx::types::b_date{std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch())};

            std::vector<bsoncxx::document::value> documents;
            documents.reserve(drafts.size());
            messages.reserve(drafts.size());

            long bytes = 0;
            for (const auto &draft: drafts) {

                Entity::EQS::Message message;
                message.ern = draft.ern;
                message.queueErn = queueErn;
                message.body = draft.body;
                message.size = static_cast<long>(draft.body.size());
                message.messageId = draft.messageId;
                message.contentType = Core::ContentTypeUtils::fromContent(message.body);
                message.attributes = draft.attributes;
                message.systemAttributes = draft.systemAttributes;
                message.status = Entity::EQS::MessageStatus::AVAILABLE;
                message.priority = draft.priority;
                message.created = now;
                message.modified = now;

                // Identical to what sendMessage() does per message, and deliberately: a message
                // sent in a batch has to be indistinguishable afterwards from the same message
                // sent on its own.
                if (queue) {
                    message.visibilityTimeout = queue->visibility;
                    if (queue->delay > 0) {
                        message.status = Entity::EQS::MessageStatus::DELAYED;
                        message.delayUntil = now + std::chrono::seconds(queue->delay);
                    }
                    const auto retention = queue->retentionPeriod > 0 ? queue->retentionPeriod : defaultRetentionPeriod();
                    message.expiresAt = now + std::chrono::seconds(retention);
                }

                // The created/modified stamps are appended here for the reason sendMessage()
                // gives: ToDocument() leaves them out so the upsert path can stamp them itself.
                document doc;
                doc.append(concatenate(message.ToDocument().view()));
                doc.append(kvp("created", stamp), kvp("modified", stamp));
                documents.push_back(doc.extract());

                bytes += message.size;
                messages.push_back(std::move(message));
            }

            // One round trip for the whole batch - the reason this method exists. Unordered, so a
            // document the server rejects does not stop the ones after it.
            const auto inserted = messageCollection.insert_many(documents);

            // Counted from what the database says it stored rather than from what was handed to
            // it. The two agree in every ordinary case; when they do not, the counter follows the
            // messages that are actually there, which is the number get-queue has to match.
            if (inserted != static_cast<long>(documents.size())) {
                log_warning << "Send batch stored fewer messages than asked, queueErn: " << queueErn
                            << ", asked: " << documents.size() << ", inserted: " << inserted;
            }

            // After the insert, so a counted message is always a stored one - and once for the
            // batch, because adjustQueueCounters already takes deltas.
            //
            // The split is not per message: delay belongs to the queue, so either every message in
            // this batch is delayed or none of them is.
            if (inserted > 0) {
                const auto delayed = !messages.empty() && messages.front().status == Entity::EQS::MessageStatus::DELAYED;
                adjustQueueCounters(queueErn, delayed ? 0 : inserted, 0, delayed ? inserted : 0, bytes);
                if (!delayed) _receiveWaiters.Wake(queueErn);
            }

            log_debug << "Message batch sent, queueErn: " << queueErn << ", messages: " << inserted;

        } catch (const std::exception &e) {
            log_error << "Send batch failed, queueErn: " << queueErn << ", error: " << e.what();
            return {};
        }
        return messages;
    }

    std::vector<Entity::EQS::Message> MongoEqsRepository::receiveMessages(const std::string &queueErn, const long maxCount, const long waitTime) {

        std::vector<Entity::EQS::Message> result;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(waitTime);
        const auto weights = Entity::EQS::LoadPriorityWeights();
        static constexpr std::array priorityOrder{Entity::EQS::MessagePriority::HIGH, Entity::EQS::MessagePriority::MEDIUM, Entity::EQS::MessagePriority::LOW};

        long maxReceiveCount = 0;
        long queueVisibility = 0;
        std::string deadLetterQueueErn;
        if (const auto queue = queueConfig(queueErn)) {
            maxReceiveCount = queue->maxReceiveCount;
            queueVisibility = queue->visibility;
            deadLetterQueueErn = queue->deadLetterQueueErn;
        }

        // What this call has done to the two queues' counters, applied once on the way out rather
        // than per message: a receive of ten claims is one adjustment, and a poll that claims
        // nothing is none at all. Declared outside the try so that the failure path can settle
        // what was already claimed - those messages are written whether or not the rest succeeded.
        long claimedCount = 0;
        long movedToDlq = 0;
        long movedBytes = 0;
        const auto settleCounters = [&] {
            // A claimed message left "available" and became "invisible"; one that went on to the
            // dead letter queue left this queue altogether, so it is invisible here for no time at
            // all and its bytes go with it.
            adjustQueueCounters(queueErn, -claimedCount, claimedCount - movedToDlq, 0, -movedBytes);
            if (movedToDlq > 0) {
                adjustQueueCounters(deadLetterQueueErn, movedToDlq, 0, 0, movedBytes);
                _receiveWaiters.Wake(deadLetterQueueErn);
            }
            claimedCount = 0;
            movedToDlq = 0;
            movedBytes = 0;
        };

        // Enrolled before the first look, not after it comes back empty: a message sent in between
        // would otherwise wake nobody, and this would wait out its fallback with the message there.
        const auto waiter = _receiveWaiters.Enroll(queueErn);

        try {
            while (true) {
                const auto seen = waiter.Generation();

                // Acquire a pool entry for this polling attempt only, so the connection is
                // not held checked-out for the whole long-poll wait below.
                auto queueCollection = Database::instance().collection(QUEUE_COLLECTION);
                auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);

                // Counted only as far as it can matter. ComputeReceiveCounts() uses these numbers
                // for one thing - std::min(target, available), where target never exceeds
                // maxCount - so a tier holding maxCount messages and a tier holding half a million
                // produce the same answer, and counting the difference is work thrown away.
                //
                // Without the limit this is an index scan over every available message of that
                // priority, three times per poll attempt, per poller: on a queue half a million
                // deep with a pool of consumers long-polling it, that one line is the busiest
                // thing in the database.
                std::map<Entity::EQS::MessagePriority, long> availableCounts;
                for (const auto priority: priorityOrder) {
                    Core::Monitoring::MonitoringTimer measure(kRepositoryTimer, kRepositoryCounter, "operation", "receiveMessages.priorityCount");
                    availableCounts[priority] = messageCollection.count_documents(make_document(
                                                                                          kvp("queueErn", queueErn),
                                                                                          kvp("status", MessageStatusToString(Entity::EQS::MessageStatus::AVAILABLE)),
                                                                                          kvp("priority", Entity::EQS::MessagePriorityToString(priority))),
                                                                                  maxCount);
                }
                const auto takeCounts = Entity::EQS::ComputeReceiveCounts(maxCount, availableCounts, weights);

                // Claimed a batch per priority rather than a message at a time: find what is
                // waiting, claim it in one bulk write, read back what was won. That is three round
                // trips for a tier however many messages it hands out, where it used to be one
                // find_one_and_update per message - ten for a full receive, and every one of them
                // waited on in turn.
                for (const auto priority: priorityOrder) {
                    const long target = takeCounts.at(priority);
                    long taken = 0;

                    // A few passes rather than one, for the two things that leave a tier short of
                    // its target: messages a sibling claimed between the find and the claim, and
                    // messages that went to the dead letter queue instead of to the caller. The
                    // old loop simply asked for the next message; bounded here so that a tier
                    // fought over by many consumers cannot keep one of them looping.
                    for (int pass = 0; pass < kClaimPasses && taken < target && static_cast<long>(result.size()) < maxCount; ++pass) {
                        const long want = std::min(target - taken, maxCount - static_cast<long>(result.size()));

                        // ── 1. what is waiting ──────────────────────────────
                        std::vector<bsoncxx::oid> candidates;
                        {
                            Core::Monitoring::MonitoringTimer measure(kRepositoryTimer, kRepositoryCounter, "operation", "receiveMessages.claim");
                            mongocxx::options::find findOpts;
                            findOpts.limit(want);
                            for (const auto filter = make_document(
                                         kvp("queueErn", queueErn),
                                         kvp("status", MessageStatusToString(Entity::EQS::MessageStatus::AVAILABLE)),
                                         kvp("priority", Entity::EQS::MessagePriorityToString(priority)));
                                 const auto &doc: messageCollection.find(filter.view(), findOpts)) {
                                candidates.push_back(doc["_id"].get_oid().value);
                            }
                        }
                        if (candidates.empty()) break;

                        // ── 2. claim them, a receipt handle each ────────────
                        // A handle per message, which is why this is a bulk write and not an
                        // update_many: deleting a message and changing its visibility both find it
                        // by its handle. Each claim is conditional on the message still being
                        // AVAILABLE, so one a sibling took in the meantime is simply not matched.
                        std::vector<std::pair<bsoncxx::document::value, bsoncxx::document::value> > claims;
                        bsoncxx::builder::basic::array candidateIds;
                        bsoncxx::builder::basic::array handles;
                        claims.reserve(candidates.size());
                        for (const auto &oid: candidates) {
                            const auto receiptHandle = Core::UuidUtils::CreateRandomUuid();
                            candidateIds.append(oid);
                            handles.append(receiptHandle);
                            claims.emplace_back(
                                    make_document(
                                            kvp("_id", oid),
                                            kvp("status", MessageStatusToString(Entity::EQS::MessageStatus::AVAILABLE))),
                                    make_document(
                                            kvp("$set", make_document(
                                                        kvp("status", MessageStatusToString(Entity::EQS::MessageStatus::INVISIBLE)),
                                                        kvp("receiptHandle", receiptHandle))),
                                            kvp("$inc", make_document(
                                                        kvp("receivedCount", 1))),
                                            kvp("$currentDate", make_document(
                                                        kvp("modified", true),
                                                        kvp("lastReceived", true)))));
                        }

                        std::vector<Entity::EQS::Message> won;
                        {
                            Core::Monitoring::MonitoringTimer measure(kRepositoryTimer, kRepositoryCounter, "operation", "receiveMessages.claim");
                            const auto claimResult = messageCollection.update_each(claims);
                            if (!claimResult || claimResult->modified_count() == 0) continue;// every one lost to a sibling

                            // ── 3. read back exactly what was won ───────────
                            // By handle as well as _id: a handle is this call's alone, so what
                            // comes back is what this call claimed and nothing a sibling did.
                            std::unordered_map<std::string, Entity::EQS::Message> byId;
                            for (const auto mine = make_document(
                                         kvp("_id", make_document(kvp("$in", candidateIds))),
                                         kvp("receiptHandle", make_document(kvp("$in", handles))));
                                 const auto &doc: messageCollection.find(mine.view())) {
                                Entity::EQS::Message message;
                                message.FromDocument(doc);
                                byId.emplace(message.oid, std::move(message));
                            }
                            // In the order they were found, which is the order the old loop
                            // claimed them in.
                            for (const auto &oid: candidates) {
                                if (const auto it = byId.find(oid.to_string()); it != byId.end()) won.push_back(std::move(it->second));
                            }
                        }
                        claimedCount += static_cast<long>(won.size());

                        // ── 4. the dead letter queue, in one write ──────────
                        bsoncxx::builder::basic::array deadIds;
                        long deadCount = 0;
                        std::vector<Entity::EQS::Message> delivered;
                        delivered.reserve(won.size());
                        for (auto &message: won) {
                            if (!deadLetterQueueErn.empty() && message.receivedCount > maxReceiveCount) {
                                deadIds.append(bsoncxx::oid{message.oid});
                                ++deadCount;
                                movedBytes += message.size;
                                log_debug << "Message moved to dead letter queue, ern: " << queueErn << ", dlqErn: " << deadLetterQueueErn << ", messageId: " << message.messageId;
                                continue;
                            }
                            delivered.push_back(std::move(message));
                        }
                        if (deadCount > 0) {
                            Core::Monitoring::MonitoringTimer measure(kRepositoryTimer, kRepositoryCounter, "operation", "receiveMessages.redrive");
                            const auto moveUpdate = make_document(
                                    kvp("$set", make_document(
                                                kvp("queueErn", deadLetterQueueErn),
                                                // Where it came from, so redriveMessages() can put
                                                // it back exactly there - rewriting queueErn is
                                                // otherwise the only record of the move, and it
                                                // destroys the thing a redrive needs.
                                                kvp("sourceQueueErn", queueErn),
                                                kvp("status", MessageStatusToString(Entity::EQS::MessageStatus::AVAILABLE)),
                                                kvp("receivedCount", 0),
                                                kvp("receiptHandle", ""))),
                                    kvp("$currentDate", make_document(
                                                kvp("modified", true))));
                            // One write for every message the batch dead-lettered: the message's
                            // own queueErn is what moves it. Both queues' counters are adjusted for
                            // them on the way out of this call, together with everything else it did.
                            std::ignore = messageCollection.update_many(make_document(kvp("_id", make_document(kvp("$in", deadIds)))).view(), moveUpdate.view());
                            movedToDlq += deadCount;
                        }

                        // ── 5. the queue's visibility, in one write ─────────
                        // The lease this receive holds is the queue's, as it is now - not the
                        // figure the message was sent with. A queue whose visibility is raised
                        // otherwise goes on leasing the old one for every message already in it,
                        // which is how a topic queue created with 30 seconds and set to 90 kept
                        // giving 30 to a consumer that needed 40: every message expired mid-export,
                        // was taken again, and dead-lettered on its third receive. AWS SQS applies
                        // the queue's timeout at receive for the same reason.
                        //
                        // Only for the messages where the two differ - none, for a queue whose
                        // visibility has not been changed - and conditional on this receive's
                        // handles, so it cannot touch a lease somebody else has since taken. A
                        // message whose own timeout was set before it was received keeps it - see
                        // Message::visibilityPinned.
                        bsoncxx::builder::basic::array staleIds;
                        long staleCount = 0;
                        for (auto &message: delivered) {
                            if (message.visibilityPinned || queueVisibility <= 0 || message.visibilityTimeout == queueVisibility) continue;
                            staleIds.append(bsoncxx::oid{message.oid});
                            ++staleCount;
                            message.visibilityTimeout = queueVisibility;
                        }
                        if (staleCount > 0) {
                            std::ignore = messageCollection.update_many(
                                    make_document(
                                            kvp("_id", make_document(kvp("$in", staleIds))),
                                            kvp("receiptHandle", make_document(kvp("$in", handles))))
                                            .view(),
                                    make_document(kvp("$set", make_document(kvp("visibilityTimeout", static_cast<int32_t>(queueVisibility))))).view());
                        }

                        taken += static_cast<long>(delivered.size());
                        for (auto &message: delivered) result.push_back(std::move(message));
                    }
                }

                if (!result.empty()) {
                    settleCounters();
                    log_debug << "Messages received, ern: " << queueErn << ", count: " << result.size();
                    return result;
                }

                if (waitTime <= 0 || std::chrono::steady_clock::now() >= deadline) {
                    // Nothing to hand back, but a poll that dead-lettered everything it claimed
                    // still moved messages between two queues and has to say so.
                    settleCounters();
                    return result;
                }

                // Was a 100 ms sleep: three counts and a claim attempt ten times a second, per
                // waiting consumer, nearly all of them on an empty queue. Now the next look is
                // when a message arrives - or at the fallback, for what nothing reports.
                waiter.Wait(seen, deadline);
            }
        } catch (const std::exception &e) {
            log_error << "Receive messages failed, ern: " << queueErn << ", error: " << e.what();
            // Whatever was claimed before the failure has already been written to the messages, so
            // the counters have to follow it rather than be abandoned with the exception.
            settleCounters();
        }
        return result;
    }

    void MongoEqsRepository::deleteMessage(const std::string &receiptHandle) {
        Core::Monitoring::MonitoringTimer measure(kRepositoryTimer, kRepositoryCounter, "operation", "deleteMessage");

        try {
            const auto filter = make_document(
                    kvp("receiptHandle", receiptHandle));

            auto queueCollection = Database::instance().collection(QUEUE_COLLECTION);
            auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);

            // One round trip, not two: the document has to be read for its size and status
            // before the queue's counters can be adjusted, and find_one_and_delete returns exactly
            // that while deleting it. A receipt handle names one message, so the delete_many this
            // replaces was never deleting more than one anyway.
            Entity::EQS::Message message;
            const auto deleted = messageCollection.find_one_and_delete(filter.view());
            if (deleted) {
                message.FromDocument(deleted->view());
                adjustForDeleted(message);
                log_debug << "Message deleted, messageId: " << message.messageId;
            }

        } catch (const std::exception &e) {
            log_error << "Delete message failed, error: " << e.what();
        }
    }

    void MongoEqsRepository::deleteMessageById(const std::string &messageId) {
        Core::Monitoring::MonitoringTimer measure(kRepositoryTimer, kRepositoryCounter, "operation", "deleteMessageById");

        try {
            const auto filter = make_document(
                    kvp("messageId", messageId));

            auto queueCollection = Database::instance().collection(QUEUE_COLLECTION);
            auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);

            // One round trip - the same shape as deleteMessage(), for the same reasons, and the
            // document it hands back is what says which counter the message was being held in.
            if (const auto deleted = messageCollection.find_one_and_delete(filter.view())) {
                Entity::EQS::Message message;
                message.FromDocument(deleted->view());
                adjustForDeleted(message);
                log_debug << "Message deleted, messageId: " << messageId;
            }
        } catch (const std::exception &e) {
            log_error << "Delete message by ID failed, messageId: " << messageId << ", error: " << e.what();
        }
    }

    void MongoEqsRepository::purgeQueue(const std::string &queueErn) {
        Core::Monitoring::MonitoringTimer measure(kRepositoryTimer, kRepositoryCounter, "operation", "purgeQueue");

        // Before the counters are zeroed, not after: an adjustment still waiting in this process
        // describes messages this purge is about to delete, and landing after the zero would have
        // an emptied queue reporting a handful of messages it no longer has.
        flushPendingCounters(true);

        try {
            const auto filter = make_document(
                    kvp("queueErn", queueErn));

            auto queueCollection = Database::instance().collection(QUEUE_COLLECTION);
            auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);

            const auto result = messageCollection.delete_many(filter.view());
            log_debug << "Queue purged, ern: " << queueErn << ", count: " << result->deleted_count();

            const auto queueFilter = make_document(kvp("ern", queueErn));
            const auto update = make_document(
                    kvp("$set", make_document(
                                kvp("size", static_cast<int64_t>(0)),
                                kvp("available", static_cast<int64_t>(0)),
                                kvp("delayed", static_cast<int64_t>(0)),
                                kvp("invisible", static_cast<int64_t>(0)))),
                    kvp("$currentDate", make_document(
                                kvp("modified", true))));
            std::ignore = queueCollection.update_one(queueFilter.view(), update.view());
        } catch (const std::exception &e) {
            log_error << "Purge queue failed, ern: " << queueErn << ", error: " << e.what();
        }
    }

    void MongoEqsRepository::purgeAllQueues(const std::string &region, const std::string &accountId, const std::string &nameSpace) {
        Core::Monitoring::MonitoringTimer measure(kRepositoryTimer, kRepositoryCounter, "operation", "purgeAllQueues");

        // See purgeQueue(): pending adjustments go out before the counters are zeroed.
        flushPendingCounters(true);

        try {
            auto queueCollection = Database::instance().collection(QUEUE_COLLECTION);
            auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);

            // Filters on the entity's own region/accountId/namespace fields now that they exist,
            // rather than the previous full-scan-and-substring-match-on-ERN workaround. An empty
            // nameSpace means "every namespace of the account" - which a filter on the field
            // itself cannot say, so it is only appended when one was given.
            document scopeFilter{};
            scopeFilter.append(kvp("region", region), kvp("accountId", accountId));
            if (!nameSpace.empty()) {
                scopeFilter.append(kvp("namespace", nameSpace));
            }

            array ernArray;
            long queueCount = 0;
            for (auto queueCursor = queueCollection.find(scopeFilter.extract()); auto queue: queueCursor) {
                ernArray.append(Entity::EQS::Queue::fromDocument(queue).ern);
                ++queueCount;
            }

            if (queueCount == 0) {
                log_debug << "No queues found, region: " << region << ", accountId: " << accountId;
                return;
            }

            const auto queueFilter = make_document(kvp("ern", make_document(kvp("$in", ernArray.view()))));

            const auto messageResult = messageCollection.delete_many(make_document(kvp("queueErn", make_document(kvp("$in", ernArray.view())))));
            log_debug << "Queues purged, region: " << region << ", accountId: " << accountId << ", queueCount: " << queueCount << ", messageCount: " << messageResult->deleted_count();

            const auto update = make_document(
                    kvp("$set", make_document(
                                kvp("size", static_cast<int64_t>(0)),
                                kvp("available", static_cast<int64_t>(0)),
                                kvp("delayed", static_cast<int64_t>(0)),
                                kvp("invisible", static_cast<int64_t>(0)))),
                    kvp("$currentDate", make_document(
                                kvp("modified", true))));
            std::ignore = queueCollection.update_many(queueFilter.view(), update.view());
        } catch (const std::exception &e) {
            log_error << "Purge all queues failed, region: " << region << ", accountId: " << accountId << ", error: " << e.what();
        }
    }

    long MongoEqsRepository::countMessages() const {
        Core::Monitoring::MonitoringTimer measure(kRepositoryTimer, kRepositoryCounter, "operation", "countMessages");

        try {
            auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);

            return messageCollection.count_documents({});
        } catch (const std::exception &e) {
            log_error << "Count messages failed, error: " << e.what();
        }
        return -1;
    }

    long MongoEqsRepository::countMessages(const std::string &queueErn, const std::string &bodyMatch, const MatchType matchType) const {
        Core::Monitoring::MonitoringTimer measure(kRepositoryTimer, kRepositoryCounter, "operation", "countMessagesForQueue");

        try {
            auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);

            return messageCollection.count_documents(MessagesOfQueue(queueErn, bodyMatch, matchType));

        } catch (const std::exception &e) {
            log_error << "Count messages failed, error: " << e.what();
        }
        return 0;
    }


    void MongoEqsRepository::clearMessages() {
        Core::Monitoring::MonitoringTimer measure(kRepositoryTimer, kRepositoryCounter, "operation", "clearMessages");

        // See purgeQueue(): what is still pending describes messages about to be deleted.
        flushPendingCounters(true);

        try {
            auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);
            auto queueCollection = Database::instance().collection(QUEUE_COLLECTION);

            const auto result = messageCollection.delete_many({});
            log_debug << "All messages deleted, count: " << result->deleted_count();

            // The queues outlive their messages here, so their counters have to be brought with
            // them - otherwise every queue in the installation keeps reporting what it held.
            std::ignore = queueCollection.update_many({},
                                                      make_document(kvp("$set", make_document(
                                                                                kvp("size", static_cast<int64_t>(0)),
                                                                                kvp("available", static_cast<int64_t>(0)),
                                                                                kvp("delayed", static_cast<int64_t>(0)),
                                                                                kvp("invisible", static_cast<int64_t>(0)))))
                                                              .view());
        } catch (const std::exception &e) {
            log_error << "Delete all messages failed, error: " << e.what();
        }
    }

    void MongoEqsRepository::startReceiveWatch() {
        // Inserts only, and only AVAILABLE ones: a delayed message has nothing for a receive until
        // the reset sweep makes it available, which wakes this process's waiters itself. An update
        // carries no queueErn without a lookup per event, which a busy queue cannot afford - the
        // updates that make a message available elsewhere are left to the fallback.
        _receiveWaiters.Watch(MESSAGE_COLLECTION,
                              make_document(
                                      kvp("operationType", "insert"),
                                      kvp("fullDocument.status", MessageStatusToString(Entity::EQS::MessageStatus::AVAILABLE))),
                              "queueErn");
    }

    long MongoEqsRepository::resetExpiredMessages() {
        Core::Monitoring::MonitoringTimer measure(kRepositoryTimer, kRepositoryCounter, "operation", "resetExpiredMessages");

        long resetCount = 0;
        try {
            const auto now = std::chrono::system_clock::now();
            std::map<std::string, long> resetCountByQueue;
            std::map<std::string, long> delayedResetCountByQueue;

            auto queueCollection = Database::instance().collection(QUEUE_COLLECTION);
            auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);

            const auto filter = make_document(kvp("status", MessageStatusToString(Entity::EQS::MessageStatus::INVISIBLE)));
            for (auto cursor = messageCollection.find(filter.view()); auto doc: cursor) {
                Entity::EQS::Message message;
                message.FromDocument(doc);
                if (now < message.lastReceived + std::chrono::seconds(message.visibilityTimeout)) continue;

                const auto resetFilter = make_document(
                        kvp("_id", bsoncxx::oid{message.oid}),
                        kvp("status", MessageStatusToString(Entity::EQS::MessageStatus::INVISIBLE)));
                const auto update = make_document(
                        kvp("$set", make_document(
                                    kvp("status", MessageStatusToString(Entity::EQS::MessageStatus::AVAILABLE)),
                                    kvp("receiptHandle", ""))),
                        kvp("$currentDate", make_document(
                                    kvp("modified", true),
                                    kvp("lastReceived", true))));
                const auto updateResult = messageCollection.update_one(resetFilter.view(), update.view());

                // Message was concurrently deleted or already reset since the cursor read it; skip counting.
                if (!updateResult || updateResult->modified_count() == 0) continue;

                resetCountByQueue[message.queueErn]++;
                resetCount++;
                log_debug << "Message visibility timeout expired, messageId: " << message.messageId << ", queueErn: " << message.queueErn;
            }

            const auto delayedFilter = make_document(kvp("status", MessageStatusToString(Entity::EQS::MessageStatus::DELAYED)));
            for (auto cursor = messageCollection.find(delayedFilter.view()); auto doc: cursor) {
                Entity::EQS::Message message;
                message.FromDocument(doc);
                if (now < message.delayUntil) continue;

                const auto resetFilter = make_document(
                        kvp("_id", bsoncxx::oid{message.oid}),
                        kvp("status", MessageStatusToString(Entity::EQS::MessageStatus::DELAYED)));
                const auto update = make_document(
                        kvp("$set", make_document(
                                    kvp("status", MessageStatusToString(Entity::EQS::MessageStatus::AVAILABLE)))),
                        kvp("$currentDate", make_document(
                                    kvp("modified", true))));
                const auto updateResult = messageCollection.update_one(resetFilter.view(), update.view());

                // Message was concurrently deleted or already reset since the cursor read it; skip counting.
                if (!updateResult || updateResult->modified_count() == 0) continue;

                delayedResetCountByQueue[message.queueErn]++;
                resetCount++;
                log_debug << "Message delay expired, messageId: " << message.messageId << ", queueErn: " << message.queueErn;
            }

            // One adjustment per queue rather than per message: a sweep that made a thousand
            // messages visible again across two queues writes two rows.
            for (const auto &[queueErn, count]: resetCountByQueue) {
                adjustQueueCounters(queueErn, count, -count, 0, 0);
                _receiveWaiters.Wake(queueErn);
            }
            for (const auto &[queueErn, count]: delayedResetCountByQueue) {
                adjustQueueCounters(queueErn, count, 0, -count, 0);
                _receiveWaiters.Wake(queueErn);
            }

            if (resetCount > 0)
                log_debug << "Reset expired messages, count: " << resetCount;

        } catch (const std::exception &e) {
            log_error << "Reset expired messages failed, error: " << e.what();
        }
        return resetCount;
    }

}// namespace Euclid::Database