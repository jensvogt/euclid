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
#include <vector>

// Euclid includes
#include <euclid/core/Configuration.h>
#include <euclid/core/ContentTypeUtils.h>
#include <euclid/core/CryptoUtils.h>
#include <euclid/core/TtlCache.h>
#include <euclid/core/UuidUtils.h>
#include <bsoncxx/builder/concatenate.hpp>

#include <euclid/database/repository/ens/MongoEnsRepository.h>
#include <euclid/database/BackgroundIndex.h>
#include <euclid/database/MatchType.h>

namespace Euclid::Database {

    namespace {

        /**
         * @brief Each topic's subscriptions, by topic ERN - see listSubscriptionsBySourceErnCached().
         *
         * @par
         * Every publish asks which queues to deliver to. Short by default because ENS runs as a
         * pool, as ESM's bucket cache is: a subscription made through another instance is seen here
         * when the entry runs out. Misses off, because a miss is a read that failed; a topic with no
         * subscriptions is an empty list and is cached like any other answer.
         */
        Core::TtlCache<std::string, std::vector<Entity::ENS::Subscription> > &subscriptionCache() {
            static Core::TtlCache<std::string, std::vector<Entity::ENS::Subscription> > cache{
                    std::chrono::seconds(std::max(0L, Core::Configuration::instance().getOr<long>("euclid.modules.ens.subscription-cache-seconds", 5))),
                    4096, false};
            return cache;
        }

        /**
         * @brief How long a published message lives when its topic has not been given a period of
         * its own.
         *
         * Read per publish rather than once, because Configuration is an in-memory lookup and an
         * operator who changes the setting should not have to restart the module to mean it.
         *
         * An installation may say -1 here for the same reason a topic may: keep everything. Any
         * other value that cannot be meant - zero, or a negative that is not -1 - falls back to the
         * built-in default, because left as given a zero would stamp every message as expiring the
         * moment it was published.
         */
        long defaultRetentionPeriod() {
            const auto configured = Core::Configuration::instance().getOr<int>(
                    "euclid.modules.ens.retention-period", static_cast<int>(Entity::ENS::kDefaultRetentionPeriod));
            if (configured == Entity::ENS::kRetentionForever) return Entity::ENS::kRetentionForever;
            return configured > 0 ? configured : Entity::ENS::kDefaultRetentionPeriod;
        }

        /**
         * @brief The retention period that actually applies to a message published to this topic.
         *
         * One place rather than one expression at the publish, because the three cases read as a
         * rule only together: the topic's own period, the installation's when it has none, and
         * "forever" when either of them says so.
         *
         * @param topic the topic being published to.
         * @return seconds, or Entity::ENS::kRetentionForever for a message that is never removed.
         */
        long effectiveRetentionPeriod(const Entity::ENS::Topic &topic) {
            if (topic.retentionPeriod == Entity::ENS::kRetentionForever) return Entity::ENS::kRetentionForever;
            return topic.retentionPeriod > 0 ? topic.retentionPeriod : defaultRetentionPeriod();
        }

    }// namespace

    MongoEnsRepository::MongoEnsRepository() {
        // Deferred rather than done here: on the EMD backend a repository can be constructed before
        // the module that holds the store is listening, and a constructor gets no second chance.
        Database::instance().onReachable(&ensureIndexes);
    }

    void MongoEnsRepository::ensureIndexes() {

        try {
            auto topicCollection = Database::instance().collection(TOPIC_COLLECTION);

            // Compound on (accountId, namespace, name) rather than name alone - topic names only
            // need to be unique within their own account/namespace, not globally, and the topic's
            // ERN already carries all three (createEnsTopicErn()). The name-only index this
            // replaces meant one account taking the name "orders" stopped every other account and
            // every other namespace from having a topic of that name at all. NOTE: replacing a
            // pre-existing unique index on "name" alone requires dropping that old index first
            // (Mongo won't do this automatically), and will fail if duplicate names already exist
            // across accounts in production data - this is an operational migration step.
            mongocxx::options::index topicNameOpts;
            topicNameOpts.unique(true);
            topicCollection.create_index(make_document(kvp("accountId", 1), kvp("namespace", 1), kvp("name", 1)), topicNameOpts);

            mongocxx::options::index topicErnOpts;
            topicErnOpts.unique(true);
            topicCollection.create_index(make_document(kvp("ern", 1)), topicErnOpts);

            auto subscriptionCollection = Database::instance().collection(SUBSCRIPTION_COLLECTION);
            mongocxx::options::index subscriptionOpts;
            subscriptionOpts.unique(true);
            subscriptionCollection.create_index(make_document(kvp("sourceErn", 1), kvp("type", 1), kvp("targetErn", 1)), subscriptionOpts);
            // Messages were left with only the _id index every collection gets for free, which is
            // to say that every read of one was a scan of all of them. It went unnoticed because
            // the block that should have created them was EQS's, commented out - it named
            // queueErn, receiptHandle and priority, none of which an ENS message has, so it could
            // never have been uncommented as it stood.
            auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);

            // findMessageById() and upsertMessage() both address a message by this, which is what
            // get-message-attribute and set-message-attribute are built out of - so without it,
            // reading one attribute of one message costs a scan of every message ever published to
            // any topic. On this installation that was 1.2 million documents and 513 ms. Unique
            // because the id identifies the message, which also stops a publish retried after a
            // lost response from storing it a second time.
            mongocxx::options::index messageIdOpts;
            messageIdOpts.unique(true);
            messageCollection.create_index(make_document(kvp("messageId", 1)), messageIdOpts);

            // listMessages() filters on the topic and deleting a topic deletes its messages the
            // same way, so this is what keeps both proportional to one topic's traffic rather than
            // to the collection.
            messageCollection.create_index(make_document(kvp("topicErn", 1)));

            // What a resend walks. Without it the database matches on topicErn and then sorts the
            // matches, which for a topic holding millions costs more with every page - measured at
            // 2.5s for an early page and 7.3s two million in. With it the walk is the index order,
            // so a page costs the same wherever it starts.
            //
            // Ordered by _id and not by a timestamp, and still the order to read a topic in: every
            // message published before sendMessage() began stamping "created" has no such field, so
            // for those this is the only order there is. An ObjectId leads with its creation second,
            // so ascending _id is insertion order, which for a topic is publish order.
            messageCollection.create_index(make_document(kvp("topicErn", 1), kvp("_id", 1)));

            // What a listing sorted by date walks, which is what every client asks for by default -
            // the UI, and "euclid-cli ens list-messages" too. Without it the database matches on
            // topicErn and then blocking-sorts the matches: on a topic holding nine million messages
            // that does not finish inside the gateway's timeout, so the page never arrives at all.
            // EQS has carried the same index for the same reason since a queue of 3.6 million did
            // this - see MongoEqsRepository::ensureIndexes().
            //
            // Descending, which is the direction a listing wants - newest first - and a direction an
            // index serves either way round by being walked backwards.
            //
            // Messages stored before the stamp existed index as null and so sort together, which is
            // why _id above remains the order for a topic that predates it.
            messageCollection.create_index(make_document(kvp("topicErn", 1), kvp("created", -1)));

            // Retention, enforced by the database. expireAfterSeconds is zero because the moment is
            // already in the document - the field is when the message expires, not when it was
            // published - which is the same shape eqs_message and ees_events use.
            //
            // A TTL index ignores a document that has no such field, so this removes nothing that
            // was published before retention existed. Those topics stay as they are until somebody
            // purges them on purpose; what this stops is the next one filling up the same way.
            mongocxx::options::index expiresAtOpts;
            expiresAtOpts.expire_after(std::chrono::seconds(0));
            messageCollection.create_index(make_document(kvp("expiresAt", 1)), expiresAtOpts);

            // The email outbox. claimNextEmail() asks for the oldest due email of two statuses,
            // which this serves without a scan however many failed ones are kept; the TTL index
            // removes those, and only those - a pending email has no expireAt.
            auto emailCollection = Database::instance().collection(EMAIL_COLLECTION);
            mongocxx::options::index emailIdOpts;
            emailIdOpts.unique(true);
            emailCollection.create_index(make_document(kvp("emailId", 1)), emailIdOpts);
            emailCollection.create_index(make_document(kvp("status", 1), kvp("nextAttemptAt", 1)));
            emailCollection.create_index(make_document(kvp("topicErn", 1), kvp("created", -1)));
            mongocxx::options::index emailExpireOpts;
            emailExpireOpts.expire_after(std::chrono::seconds(0));
            emailCollection.create_index(make_document(kvp("expireAt", 1)), emailExpireOpts);

            ensureRecountIndex();

        } catch (const std::exception &e) {
            log_error << "Ensure ENS indexes failed, error: " << e.what();
        }
    }

    void MongoEnsRepository::ensureRecountIndex() {

        // Serves the topic recount, which groups every message by topic and sums its size - both
        // fields here, so it reads the index and fetches no message. In the background - see
        // EnsureIndexInBackground().
        EnsureIndexInBackground({
                .collection = MESSAGE_COLLECTION,
                .keys = make_document(kvp("topicErn", 1), kvp("size", 1)),
                .partialFilter = std::nullopt,
                .sparse = false,
                .label = "ENS recount index",
                .afterBuilt = {},
        });
    }

    bool MongoEnsRepository::topicExists(const std::string &accountId, const std::string &nameSpace, const std::string &name) const {

        try {

            // All three fields, in the order the unique index names them, so the answer is about
            // the caller's own topic rather than about anyone in the installation holding the name.
            const auto query = make_document(kvp("accountId", accountId), kvp("namespace", nameSpace), kvp("name", name));

            auto topicCollection = Database::instance().collection(TOPIC_COLLECTION);

            const auto result = topicCollection.find_one(query.view());
            log_trace << "Topic exists, accountId: " << accountId << ", namespace: " << nameSpace << ", name: " << name << ", exists: " << std::boolalpha << result.has_value();
            return result.has_value();

        } catch (const std::exception &e) {
            log_error << "Topic exists failed, name: " << name << ", error: " << e.what();
        }
        return false;
    }

    //
    // std::optional<Entity::EQS::Queue> MongoEnsRepository::findQueueById(const std::string &oid) const {
    //
    //     try {
    //
    //         document document;
    //         document.append(kvp("_id", oid));
    //
    //    //         auto queueCollection = Database::instance().collection(QUEUE_COLLECTION);
    //
    //         if (auto mResult = queueCollection.find_one(document.view())) {
    //             return Entity::EQS::Queue::fromDocument(mResult->view());
    //         }
    //
    //     } catch (const std::exception &e) {
    //         log_error << "Get queues by ID failed, error: " << e.what();
    //     }
    //     return {};
    // }

    std::optional<Entity::ENS::Topic> MongoEnsRepository::findTopicByName(const std::string &accountId, const std::string &nameSpace, const std::string &name) const {

        try {

            auto topicCollection = Database::instance().collection(TOPIC_COLLECTION);

            // A name identifies a topic only together with the account and namespace that own it,
            // so resolving one without them would hand a caller somebody else's topic - which is
            // also how it would have read its messages, since everything downstream works off the
            // ERN this returns.
            const auto filter = make_document(kvp("accountId", accountId), kvp("namespace", nameSpace), kvp("name", name));
            if (auto mResult = topicCollection.find_one(filter.view())) {
                return Entity::ENS::Topic::fromDocument(mResult.value());
            }

        } catch (const std::exception &e) {
            log_error << "Get topic by name failed, name: " << name << " error: " << e.what();
        }
        return {};
    }

    std::optional<Entity::ENS::Topic> MongoEnsRepository::findTopicByErn(const std::string &ern) const {

        try {

            auto topicCollection = Database::instance().collection(TOPIC_COLLECTION);

            if (auto mResult = topicCollection.find_one(make_document(kvp("ern", ern)))) {
                return Entity::ENS::Topic::fromDocument(mResult.value());
            }

        } catch (const std::exception &e) {
            log_error << "Get topic by ERN failed, ern: " << ern << " error: " << e.what();
        }
        return {};
    }

    std::vector<Entity::ENS::Topic> MongoEnsRepository::listTopics(const std::string &accountId, const std::string &namespaceName, const std::string &prefix, const long pageSize, const long pageIndex, const std::string &sortColumn, const std::string &sortDirection, const MatchType matchType) const {

        try {

            document filter = {};
            filter.append(kvp("accountId", accountId));
            if (!namespaceName.empty()) {
                filter.append(kvp("namespace", namespaceName));
            }
            if (!prefix.empty()) {
                filter.append(kvp("name", make_document(kvp("$regex", MatchPattern(prefix, matchType)))));
            }

            mongocxx::options::find opts;
            if (!sortColumn.empty()) {
                opts.sort(make_document(kvp(sortColumn, sortDirection == "asc" ? 1 : -1)));
            }
            if (pageSize > 0) {
                opts.limit(pageSize);
                opts.skip(std::max<long>(pageIndex, 0) * pageSize);
            }

            std::vector<Entity::ENS::Topic> topics;
            auto queueCollection = Database::instance().collection(TOPIC_COLLECTION);

            for (auto queueCursor = queueCollection.find(filter.view(), opts); auto queue: queueCursor) {
                topics.push_back(Entity::ENS::Topic::fromDocument(queue));
            }
            return topics;

        } catch (const std::exception &e) {

            log_error << "Get ENS topics failed, error: " << e.what();
            return {};
        }
    }

    Entity::ENS::Topic MongoEnsRepository::upsertTopic(Entity::ENS::Topic &topic) {

        try {

            // Matches the unique index: an upsert filtered on the name alone would find another
            // account's topic of that name and overwrite it, and on the insert path it would race
            // the index into a duplicate-key error instead of creating the caller's own topic.
            const auto filter = make_document(kvp("accountId", topic.accountId), kvp("namespace", topic.nameSpace), kvp("name", topic.name));
            const auto update = make_document(
                    kvp("$set", topic.toDocument()),
                    kvp("$setOnInsert", make_document(
                                kvp("created", bsoncxx::types::b_date{
                                            std::chrono::duration_cast<std::chrono::milliseconds>(
                                                    topic.created.time_since_epoch())
                                    })
                                )),
                    kvp("$currentDate", make_document(
                                kvp("modified", true)
                                )));

            mongocxx::options::find_one_and_update opts;
            opts.upsert(true);
            opts.return_document(mongocxx::options::return_document::k_after);

            auto queueCollection = Database::instance().collection(TOPIC_COLLECTION);

            if (auto result = queueCollection.find_one_and_update(filter.view(), update.view(), opts)) {
                return Entity::ENS::Topic::fromDocument(result->view());
            }

        } catch (const std::exception &e) {
            log_error << "Upsert ENS topic failed, error: " << e.what();
        }
        return topic;
    }


    Entity::ENS::Subscription MongoEnsRepository::upsertSubscription(Entity::ENS::Subscription &subscription) {

        try {

            const auto filter = make_document(kvp("sourceErn", subscription.sourceErn), kvp("type", subscription.type), kvp("targetErn", subscription.targetErn));
            const auto update = make_document(
                    kvp("$set", subscription.toDocument()),
                    kvp("$setOnInsert", make_document(
                                kvp("created", bsoncxx::types::b_date{
                                            std::chrono::duration_cast<std::chrono::milliseconds>(
                                                    subscription.created.time_since_epoch())
                                    }),
                                // Here and not in $set - see Subscription::toDocument().
                                kvp("status", subscription.status),
                                kvp("filter", subscription.filterToArray())
                                )),
                    kvp("$currentDate", make_document(
                                kvp("modified", true)
                                )));

            mongocxx::options::find_one_and_update opts;
            opts.upsert(true);
            opts.return_document(mongocxx::options::return_document::k_after);

            auto subscriptionCollection = Database::instance().collection(SUBSCRIPTION_COLLECTION);

            const auto result = subscriptionCollection.find_one_and_update(filter.view(), update.view(), opts);

            // After the write, never before - see MongoEsmRepository::upsertSubscription.
            subscriptionCache().erase(subscription.sourceErn);

            if (result) {
                return Entity::ENS::Subscription::fromDocument(result->view());
            }
            throw std::runtime_error("upsert returned no document, sourceErn: " + subscription.sourceErn);

        } catch (const std::exception &e) {
            log_error << "Upsert subscription failed, error: " << e.what();
            throw;
        }
    }

    std::optional<std::vector<Entity::ENS::Subscription> > MongoEnsRepository::loadSubscriptions(const std::string &sourceErn) {

        try {
            std::vector<Entity::ENS::Subscription> subscriptions;
            const auto filter = make_document(kvp("sourceErn", sourceErn));

            auto subscriptionCollection = Database::instance().collection(SUBSCRIPTION_COLLECTION);

            for (auto cursor = subscriptionCollection.find(filter.view()); auto doc: cursor) {
                subscriptions.push_back(Entity::ENS::Subscription::fromDocument(doc));
            }
            return subscriptions;

        } catch (const std::exception &e) {
            log_error << "List subscriptions failed, sourceErn: " << sourceErn << ", error: " << e.what();
            return std::nullopt;
        }
    }

    std::vector<Entity::ENS::Subscription> MongoEnsRepository::listSubscriptionsBySourceErn(const std::string &sourceErn) const {
        return loadSubscriptions(sourceErn).value_or(std::vector<Entity::ENS::Subscription>{});
    }

    std::vector<Entity::ENS::Subscription> MongoEnsRepository::listSubscriptionsBySourceErnCached(const std::string &sourceErn) const {
        return subscriptionCache()
                .get(sourceErn, [](const std::string &key) { return loadSubscriptions(key); })
                .value_or(std::vector<Entity::ENS::Subscription>{});
    }

    std::optional<Entity::ENS::Subscription> MongoEnsRepository::setSubscriptionStatus(const std::string &ern, const std::string &status) {
        return updateSubscription(ern, make_document(kvp("status", status)).view());
    }

    std::optional<Entity::ENS::Subscription> MongoEnsRepository::setSubscriptionFilter(const std::string &ern, const std::map<std::string, std::string> &filter) {
        Entity::ENS::Subscription subscription;
        subscription.filter = filter;
        return updateSubscription(ern, make_document(kvp("filter", subscription.filterToArray())).view());
    }

    std::optional<Entity::ENS::Subscription> MongoEnsRepository::updateSubscription(const std::string &ern, const bsoncxx::document::view fields) {

        try {
            const auto update = make_document(kvp("$set", fields),
                                              kvp("$currentDate", make_document(kvp("modified", true))));

            mongocxx::options::find_one_and_update opts;
            opts.return_document(mongocxx::options::return_document::k_after);

            const auto result = Database::instance().collection(SUBSCRIPTION_COLLECTION)
                    .find_one_and_update(make_document(kvp("ern", ern)).view(), update.view(), opts);
            if (!result) return std::nullopt;

            // After the write - see upsertSubscription.
            auto subscription = Entity::ENS::Subscription::fromDocument(result->view());
            subscriptionCache().erase(subscription.sourceErn);
            return subscription;

        } catch (const std::exception &e) {
            // Thrown on: "not found" would be the wrong answer to a database that did not answer.
            log_error << "Update subscription failed, ern: " << ern << ", error: " << e.what();
            throw;
        }
    }

    long MongoEnsRepository::repointSubscriptionTargets(const std::string &oldTargetErn, const std::string &newTargetErn) {

        try {
            const auto result = Database::instance().collection(SUBSCRIPTION_COLLECTION)
                    .update_many(make_document(kvp("targetErn", oldTargetErn)).view(),
                                 make_document(kvp("$set", make_document(kvp("targetErn", newTargetErn)))).view());

            // Any topic may have had one - after the write, see upsertSubscription.
            subscriptionCache().clear();
            return result ? static_cast<long>(result->modified_count()) : 0;

        } catch (const std::exception &e) {
            log_error << "Repoint subscription targets failed, from: " << oldTargetErn << ", to: " << newTargetErn << ", error: " << e.what();
            return 0;
        }
    }

    void MongoEnsRepository::deleteSubscriptionByErn(const std::string &ern) {

        try {
            auto subscriptionCollection = Database::instance().collection(SUBSCRIPTION_COLLECTION);

            const auto result = subscriptionCollection.delete_many(make_document(kvp("ern", ern)));

            // Every topic, after the write - see MongoEsmRepository::deleteSubscriptionByErn.
            subscriptionCache().clear();
            log_debug << "Subscription deleted, ern: " << ern << ", count: " << result->deleted_count();

        } catch (const std::exception &e) {
            log_error << "Delete subscription failed, ern: " << ern << ", error: " << e.what();
        }
    }

    long MongoEnsRepository::countTopics(const std::string &accountId, const std::string &namespaceName, const std::string &prefix, const MatchType matchType) const {

        try {

            document filter = {};
            filter.append(kvp("accountId", accountId));
            if (!namespaceName.empty()) {
                filter.append(kvp("namespace", namespaceName));
            }
            if (!prefix.empty()) {
                filter.append(kvp("name", make_document(kvp("$regex", MatchPattern(prefix, matchType)))));
            }

            auto queueCollection = Database::instance().collection(TOPIC_COLLECTION);

            const int64_t count = queueCollection.count_documents(filter.extract());
            log_trace << "Topic count: " << count;
            return static_cast<int>(count);

        } catch (const std::exception &e) {

            log_error << "Topic count failed, error: " << e.what();
        }
        return -1;
    }

    //
    // void MongoEnsRepository::removeQueueByName(const std::string &name) {
    //
    //     try {
    //    //         auto queueCollection = Database::instance().collection(QUEUE_COLLECTION);
    //         auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);
    //
    //         std::vector<std::string> erns;
    //         for (auto cursor = queueCollection.find(make_document(kvp("name", name))); auto doc: cursor) {
    //             if (const auto ernField = doc["ern"]; ernField && ernField.type() == bsoncxx::type::k_string) {
    //                 erns.emplace_back(ernField.get_string().value);
    //             }
    //         }
    //
    //         const auto result = queueCollection.delete_many(make_document(kvp("name", name)));
    //         log_debug << "Sqs deleted, count: " << result->deleted_count();
    //
    //         if (!erns.empty()) {
    //             array ernArray;
    //             for (const auto &ern: erns) ernArray.append(ern);
    //             const auto messageResult = messageCollection.delete_many(make_document(kvp("queueErn", make_document(kvp("$in", ernArray.view())))));
    //             log_debug << "Sqs messages deleted, count: " << messageResult->deleted_count();
    //         }
    //
    //     } catch (const std::exception &e) {
    //
    //         log_error << "Delete queues failed, error: " << e.what();
    //     }
    //
    // }
    //
    void MongoEnsRepository::deleteTopicByErn(const std::string &ern) {

        try {
            auto topicCollection = Database::instance().collection(TOPIC_COLLECTION);
            auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);

            const auto result = topicCollection.delete_many(make_document(kvp("ern", ern)));
            log_debug << "END topic deleted, count: " << result->deleted_count();

            const auto messageResult = messageCollection.delete_many(make_document(kvp("topicErn", ern)));
            log_debug << "ENS messages deleted, count: " << messageResult->deleted_count();

        } catch (const std::exception &e) {

            log_error << "Delete topic failed, error: " << e.what();
        }

    }

    //
    // void MongoEnsRepository::clearQueues() {
    //
    //     try {
    //    //         auto queueCollection = Database::instance().collection(QUEUE_COLLECTION);
    //
    //         const auto result = queueCollection.delete_many({});
    //         log_debug << "All queues deleted, count: " << result->deleted_count();
    //
    //     } catch (const std::exception &e) {
    //         log_error << "Delete all queues queues failed, error: " << e.what();
    //     }
    // }
    //
    // bool MongoEnsRepository::messageExists(const std::string &messageId) const {
    //
    //     try {
    //         const auto query = make_document(
    //                 kvp("messageId", messageId));
    //    //         auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);
    //
    //         const auto result = messageCollection.find_one(query.view());
    //         return result.has_value();
    //     } catch (const std::exception &e) {
    //         log_error << "Message exists failed, messageId: " << messageId << ", error: " << e.what();
    //     }
    //     return false;
    // }

    std::optional<Entity::ENS::Message> MongoEnsRepository::findMessageById(const std::string &messageId) const {

        try {
            const auto query = make_document(kvp("messageId", messageId));
            auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);

            if (auto mResult = messageCollection.find_one(query.view())) {
                Entity::ENS::Message message;
                message.FromDocument(mResult->view());
                return message;
            }
        } catch (const std::exception &e) {
            log_error << "Get message by ID failed, error: " << e.what();
        }
        return {};
    }

    //
    // std::optional<Entity::EQS::Message> MongoEnsRepository::findMessageByName(const std::string &messageId) const {
    //
    //     try {
    //         const auto query = make_document(
    //                 kvp("messageId", messageId));
    //    //         auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);
    //
    //         if (auto mResult = messageCollection.find_one(query.view())) {
    //             Entity::EQS::Message message;
    //             message.FromDocument(mResult->view());
    //             return message;
    //         }
    //     } catch (const std::exception &e) {
    //         log_error << "Get message by messageId failed, error: " << e.what();
    //     }
    //     return {};
    // }
    //
    // std::vector<Entity::EQS::Message> MongoEnsRepository::findAllMessages() const {
    //
    //     try {
    //         std::vector<Entity::EQS::Message> messages;
    //    //         auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);
    //
    //         for (auto cursor = messageCollection.find({}); auto doc: cursor) {
    //             Entity::EQS::Message message;
    //             message.FromDocument(doc);
    //             messages.push_back(std::move(message));
    //         }
    //         return messages;
    //     } catch (const std::exception &e) {
    //         log_error << "Get all messages failed, error: " << e.what();
    //     }
    //     return {};
    // }

    std::vector<Entity::ENS::Message> MongoEnsRepository::listMessages(const std::string &topicErn, const long pageSize, const long pageIndex, const std::string &sortColumn, const std::string &sortDirection) const {

        std::vector<Entity::ENS::Message> messages;
        try {
            const auto filter = make_document(kvp("topicErn", topicErn));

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
                Entity::ENS::Message message;
                message.FromDocument(doc);
                messages.push_back(std::move(message));
            }

        } catch (const std::exception &e) {
            log_error << "List messages failed, topicErn: " << topicErn << ", error: " << e.what();
        }
        return messages;
    }

    std::vector<Entity::ENS::Message> MongoEnsRepository::listMessagesAfter(const std::string &topicErn, const long pageSize,
                                                                           const std::string &afterOid) const {

        std::vector<Entity::ENS::Message> messages;
        try {
            bsoncxx::builder::basic::document filter;
            filter.append(kvp("topicErn", topicErn));

            // Where the last page stopped, rather than how many to step over. skip() re-walks
            // everything before the page it wants, so paging a whole topic costs the square of its
            // size; this is one index seek per page however deep it is.
            if (!afterOid.empty()) {
                filter.append(kvp("_id", make_document(kvp("$gt", bsoncxx::oid{afterOid}))));
            }

            mongocxx::options::find opts;
            opts.sort(make_document(kvp("_id", 1)));
            if (pageSize > 0) opts.limit(pageSize);

            auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);

            for (auto cursor = messageCollection.find(filter.view(), opts); auto doc: cursor) {
                Entity::ENS::Message message;
                message.FromDocument(doc);
                messages.push_back(std::move(message));
            }

        } catch (const std::exception &e) {
            log_error << "List messages after failed, topicErn: " << topicErn << ", after: " << afterOid
                      << ", error: " << e.what();
        }
        return messages;
    }

    void MongoEnsRepository::upsertMessage(const Entity::ENS::Message &message) {

        try {
            const auto filter = make_document(kvp("messageId", message.messageId));
            const auto update = make_document(
                    kvp("$set", message.ToDocument()),
                    kvp("$setOnInsert", make_document(
                                kvp("created", bsoncxx::types::b_date{std::chrono::duration_cast<std::chrono::milliseconds>(message.created.time_since_epoch())}))),
                    kvp("$currentDate", make_document(
                                kvp("modified", true))));

            mongocxx::options::update opts;
            opts.upsert(true);

            auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);

            messageCollection.update_one(filter.view(), update.view(), opts);

        } catch (const std::exception &e) {
            log_error << "Upsert message failed, error: " << e.what();
        }
    }

    std::optional<Entity::ENS::Message> MongoEnsRepository::updateMessageBody(const std::string &messageId, const std::string &body) {

        try {
            const auto newSize = static_cast<int64_t>(body.size());

            // contentType is derived from the body here exactly as publishMessage() derives it, so
            // a message that was JSON and becomes plain text says so rather than describing what it
            // used to hold.
            const auto update = make_document(
                    kvp("$set", make_document(
                                kvp("body", body),
                                kvp("size", newSize),
                                kvp("contentType", Core::ContentTypeUtils::fromContent(body)))),
                    kvp("$currentDate", make_document(
                                kvp("modified", true))));

            const auto filter = make_document(kvp("messageId", messageId));
            auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);

            // The document as it was: its size is what the topic's byte total was built from, and
            // there is no reading it once the swap has happened. One atomic operation, so two
            // callers rewriting the same message cannot both adjust from the same old size.
            mongocxx::options::find_one_and_update opts;
            opts.return_document(mongocxx::options::return_document::k_before);

            const auto before = messageCollection.find_one_and_update(filter.view(), update.view(), opts);
            if (!before) return {};

            Entity::ENS::Message previous;
            previous.FromDocument(before->view());

            // The same $inc on the topic row that publishMessage makes, by the difference rather
            // than the whole - the message is already counted, only its length changed. `available`
            // is left alone: rewriting a body neither publishes nor consumes anything.
            if (const auto delta = newSize - static_cast<int64_t>(previous.size); delta != 0) {
                auto topicCollection = Database::instance().collection(TOPIC_COLLECTION);
                const auto topicUpdate = make_document(
                        kvp("$inc", make_document(kvp("size", delta))),
                        kvp("$currentDate", make_document(kvp("modified", true))));
                topicCollection.update_one(make_document(kvp("ern", previous.topicErn)).view(), topicUpdate.view());
            }

            // Read back rather than assembled from `previous`: `modified` was stamped by the
            // server, and a caller told a timestamp this process invented would be told one that
            // does not match what any other reader sees.
            return findMessageById(messageId);

        } catch (const std::exception &e) {
            log_error << "Update message body failed, messageId: " << messageId << ", error: " << e.what();
        }
        return {};
    }

    std::vector<Entity::ENS::Message> MongoEnsRepository::listHeldMessages(const std::string &topicErn, const long limit) const {

        std::vector<Entity::ENS::Message> messages;
        try {

            mongocxx::options::find opts;
            opts.sort(make_document(kvp("created", 1)));
            if (limit > 0) opts.limit(limit);

            const auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);
            const auto filter = make_document(kvp("topicErn", topicErn), kvp("status", Entity::ENS::kStatusHeld));

            for (auto cursor = messageCollection.find(filter.view(), opts); const auto &document: cursor) {
                Entity::ENS::Message message;
                message.FromDocument(document);
                messages.push_back(message);
            }

        } catch (const std::exception &e) {
            log_error << "List held messages failed, topicErn: " << topicErn << ", error: " << e.what();
            throw;
        }
        return messages;
    }

    long MongoEnsRepository::countHeldMessages(const std::string &topicErn) const {

        try {
            const auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);
            return static_cast<long>(messageCollection.count_documents(
                    make_document(kvp("topicErn", topicErn), kvp("status", Entity::ENS::kStatusHeld)).view()));

        } catch (const std::exception &e) {
            log_error << "Count held messages failed, topicErn: " << topicErn << ", error: " << e.what();
        }
        return 0;
    }

    void MongoEnsRepository::markMessageDelivered(const std::string &messageId) {

        try {
            const auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);
            const auto update = make_document(
                    kvp("$set", make_document(kvp("status", Entity::ENS::kStatusPublished))),
                    kvp("$currentDate", make_document(kvp("modified", true))));

            messageCollection.update_one(make_document(kvp("messageId", messageId)).view(), update.view());

        } catch (const std::exception &e) {
            log_error << "Mark message delivered failed, messageId: " << messageId << ", error: " << e.what();
            throw;
        }
    }

    bool MongoEnsRepository::deleteDeliveredMessage(const std::string &topicErn, const std::string &messageId, const long size) {

        try {
            const auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);
            const auto deleted = messageCollection.delete_one(make_document(kvp("messageId", messageId)).view());
            if (!deleted || deleted->deleted_count() == 0) return false;

            // The reverse of what publishMessage() added, and only for a delete that happened.
            const auto topicCollection = Database::instance().collection(TOPIC_COLLECTION);
            const auto update = make_document(
                    kvp("$inc", make_document(
                                kvp("size", -static_cast<int64_t>(size)),
                                kvp("available", static_cast<int64_t>(-1)))),
                    kvp("$currentDate", make_document(kvp("modified", true))));
            topicCollection.update_one(make_document(kvp("ern", topicErn)).view(), update.view());
            return true;

        } catch (const std::exception &e) {
            // Logged, not thrown: the message has been delivered either way, and one that could not
            // be deleted is still removed by retention.
            log_error << "Delete delivered message failed, messageId: " << messageId << ", error: " << e.what();
            return false;
        }
    }

    void MongoEnsRepository::recordSend(const std::string &topicErn, const long count) {

        if (count <= 0) return;

        try {
            const auto topicCollection = Database::instance().collection(TOPIC_COLLECTION);
            const auto update = make_document(
                    kvp("$inc", make_document(kvp("send", static_cast<int64_t>(count)))),
                    kvp("$currentDate", make_document(kvp("modified", true))));

            topicCollection.update_one(make_document(kvp("ern", topicErn)).view(), update.view());

        } catch (const std::exception &e) {
            // Logged, not thrown: a counter that could not be updated must not fail the publish
            // that was counted. Same reasoning as recordResend below.
            log_error << "Record send failed, topicErn: " << topicErn << ", error: " << e.what();
        }
    }

    void MongoEnsRepository::recordResend(const std::string &topicErn, const long count) {

        if (count <= 0) return;

        try {
            const auto topicCollection = Database::instance().collection(TOPIC_COLLECTION);
            const auto update = make_document(
                    kvp("$inc", make_document(kvp("resend", static_cast<int64_t>(count)))),
                    kvp("$currentDate", make_document(kvp("modified", true))));

            topicCollection.update_one(make_document(kvp("ern", topicErn)).view(), update.view());

        } catch (const std::exception &e) {
            log_error << "Record resend failed, topicErn: " << topicErn << ", error: " << e.what();
        }
    }

    Entity::ENS::Message MongoEnsRepository::publishMessage(const std::string &messageId, const std::string &ern, const std::string &topicErn, const std::string &body, const std::map<std::string, Entity::COM::Variant> &attributes, const std::string &priority, const std::map<std::string, Entity::COM::Variant> &systemAttributes, const std::string &bucketPriority) {

        Entity::ENS::Message message;
        message.ern = ern;
        message.topicErn = topicErn;
        message.body = body;
        message.size = static_cast<long>(body.size());
        message.messageId = messageId;
        message.contentType = Core::ContentTypeUtils::fromContent(message.body);
        message.attributes = attributes;
        message.systemAttributes = systemAttributes;
        message.priority = priority;
        message.bucketPriority = bucketPriority;

        // Decided here rather than by the caller, because this is where the topic is read: a
        // message published to a stopped topic is stored held, and the caller learns not to fan it
        // out from the status it gets back.
        message.status = Entity::ENS::kStatusPublished;

        try {

            auto queueCollection = Database::instance().collection(TOPIC_COLLECTION);
            auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);

            const auto queueFilter = make_document(kvp("ern", topicErn));
            if (auto queueResult = queueCollection.find_one(queueFilter.view())) {
                const auto queue = Entity::ENS::Topic::fromDocument(queueResult->view());

                // The whole of what retention costs a publish: one date on the document, taken from
                // the topic this read has already fetched. A topic that has not been given a period
                // of its own follows the installation's, rather than having frozen a copy of it.
                // A topic that keeps forever gets no date at all - Message::ToDocument() then writes
                // no expiresAt field, and the TTL index has nothing to act on.
                if (const auto retention = effectiveRetentionPeriod(queue); retention != Entity::ENS::kRetentionForever) {
                    message.expiresAt = std::chrono::system_clock::now() + std::chrono::seconds(retention);
                }

                if (!queue.delivering) message.status = Entity::ENS::kStatusHeld;

                const auto update = make_document(
                        kvp("$inc", make_document(
                                    kvp("size", static_cast<int64_t>(message.size)),
                                    kvp("available", static_cast<int64_t>(1)))),
                        kvp("$currentDate", make_document(
                                    kvp("modified", true))));
                queueCollection.update_one(queueFilter.view(), update.view());
            }

            // The created/modified stamps are appended here rather than written by ToDocument(),
            // exactly as MongoEqsRepository::sendMessage() does it and for the same reason: they are
            // what upsertMessage() puts in $setOnInsert/$currentDate, and Mongo refuses an update
            // that touches the same path twice. An insert has no such conflict and no server-side
            // stamp either, so it adds them here.
            //
            // Appended around the document rather than restating its fields, so a field added to the
            // entity later cannot be forgotten by this path. Until this existed a published message
            // carried no created field at all, and Entity::ENS::Message::created defaults to now() -
            // so every read of one reported the moment it was read as the moment it was published,
            // and a listing sorted by it sorted on a field no document had.
            const auto now = std::chrono::system_clock::now();
            const auto stamp = bsoncxx::types::b_date{std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch())};
            // The caller's copy says the same: a bucket subscription names its object by this date,
            // and a resend, which reads it back, has to arrive at the same name.
            message.created = now;

            document doc;
            doc.append(concatenate(message.ToDocument().view()));
            doc.append(kvp("created", stamp), kvp("modified", stamp));

            messageCollection.insert_one(doc.view());
            log_debug << "Message sent, ern: " << ern << ", messageId: " << message.messageId;

        } catch (const std::exception &e) {
            log_error << "Send message failed, ern: " << ern << ", error: " << e.what();
        }
        return message;
    }

    //
    // std::vector<Entity::EQS::Message> MongoEnsRepository::receiveMessages(const std::string &queueErn, const long maxCount, const long waitTime) {
    //
    //     std::vector<Entity::EQS::Message> result;
    //     const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(waitTime);
    //     const auto weights = Entity::EQS::LoadPriorityWeights();
    //     static constexpr std::array priorityOrder{Entity::EQS::MessagePriority::HIGH, Entity::EQS::MessagePriority::MEDIUM, Entity::EQS::MessagePriority::LOW};
    //
    //     try {
    //         long maxReceiveCount = 0;
    //         std::string deadLetterQueueErn;
    //         {
    //    //             auto queueCollection = Database::instance().collection(QUEUE_COLLECTION);
    //             if (const auto queueResult = queueCollection.find_one(make_document(kvp("ern", queueErn)))) {
    //                 const auto queue = Entity::EQS::Queue::fromDocument(queueResult->view());
    //                 maxReceiveCount = queue.maxReceiveCount;
    //                 deadLetterQueueErn = queue.deadLetterQueueErn;
    //             }
    //         }
    //
    //         while (true) {
    //             // Acquire a pool entry for this polling attempt only, so the connection is
    //             // not held checked-out for the whole long-poll wait/sleep below.
    //    //             auto queueCollection = Database::instance().collection(QUEUE_COLLECTION);
    //             auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);
    //
    //             std::map<Entity::EQS::MessagePriority, long> availableCounts;
    //             for (const auto priority: priorityOrder) {
    //                 availableCounts[priority] = messageCollection.count_documents(make_document(
    //                         kvp("queueErn", queueErn),
    //                         kvp("status", MessageStatusToString(Entity::EQS::MessageStatus::AVAILABLE)),
    //                         kvp("priority", Entity::EQS::MessagePriorityToString(priority))));
    //             }
    //             const auto takeCounts = Entity::EQS::ComputeReceiveCounts(maxCount, availableCounts, weights);
    //
    //             for (const auto priority: priorityOrder) {
    //                 const long target = takeCounts.at(priority);
    //                 long taken = 0;
    //
    //                 while (taken < target && static_cast<long>(result.size()) < maxCount) {
    //                     const auto receiptHandle = Core::UuidUtils::CreateRandomUuid();
    //                     const auto filter = make_document(
    //                             kvp("queueErn", queueErn),
    //                             kvp("status", MessageStatusToString(Entity::EQS::MessageStatus::AVAILABLE)),
    //                             kvp("priority", Entity::EQS::MessagePriorityToString(priority)));
    //                     const auto update = make_document(
    //                             kvp("$set", make_document(
    //                                         kvp("status", MessageStatusToString(Entity::EQS::MessageStatus::INVISIBLE)),
    //                                         kvp("receiptHandle", receiptHandle))),
    //                             kvp("$inc", make_document(
    //                                         kvp("receivedCount", 1))),
    //                             kvp("$currentDate", make_document(
    //                                         kvp("modified", true),
    //                                         kvp("lastReceived", true)
    //                                         )));
    //
    //                     mongocxx::options::find_one_and_update opts;
    //                     opts.return_document(mongocxx::options::return_document::k_after);
    //
    //                     const auto claimed = messageCollection.find_one_and_update(filter.view(), update.view(), opts);
    //                     if (!claimed) break;
    //
    //                     Entity::EQS::Message message;
    //                     message.FromDocument(claimed->view());
    //
    //                     // Move to dead letter queue if existing
    //                     if (!deadLetterQueueErn.empty() && message.receivedCount > maxReceiveCount) {
    //                         const auto moveUpdate = make_document(
    //                                 kvp("$set", make_document(
    //                                             kvp("queueErn", deadLetterQueueErn),
    //                                             kvp("status", MessageStatusToString(Entity::EQS::MessageStatus::AVAILABLE)),
    //                                             kvp("receivedCount", 0),
    //                                             kvp("receiptHandle", ""))),
    //                                 kvp("$currentDate", make_document(
    //                                             kvp("modified", true))));
    //                         messageCollection.update_one(make_document(kvp("messageId", message.messageId)).view(), moveUpdate.view());
    //
    //                         const auto sourceUpdate = make_document(
    //                                 kvp("$inc", make_document(
    //                                             kvp("size", static_cast<int64_t>(-message.size)),
    //                                             kvp("available", static_cast<int64_t>(-1)))),
    //                                 kvp("$currentDate", make_document(
    //                                             kvp("modified", true))));
    //                         queueCollection.update_one(make_document(kvp("ern", queueErn)).view(), sourceUpdate.view());
    //
    //                         const auto targetUpdate = make_document(
    //                                 kvp("$inc", make_document(
    //                                             kvp("size", static_cast<int64_t>(message.size)),
    //                                             kvp("available", static_cast<int64_t>(1)))),
    //                                 kvp("$currentDate", make_document(
    //                                             kvp("modified", true))));
    //                         queueCollection.update_one(make_document(kvp("ern", deadLetterQueueErn)).view(), targetUpdate.view());
    //
    //                         log_info << "Message moved to dead letter queue, ern: " << queueErn << ", dlqErn: " << deadLetterQueueErn << ", messageId: " << message.messageId;
    //                         continue;
    //                     }
    //
    //                     result.push_back(message);
    //                     taken += 1;
    //                 }
    //             }
    //
    //             // Update queue counters
    //             if (!result.empty()) {
    //                 const auto queueFilter = make_document(kvp("ern", queueErn));
    //                 const auto queueUpdate = make_document(
    //                         kvp("$inc", make_document(
    //                                     kvp("invisible", static_cast<int64_t>(result.size())),
    //                                     kvp("available", -static_cast<int64_t>(result.size())))),
    //                         kvp("$currentDate", make_document(
    //                                     kvp("modified", true))));
    //                 queueCollection.update_one(queueFilter.view(), queueUpdate.view());
    //                 log_debug << "Messages received, ern: " << queueErn << ", count: " << result.size();
    //                 return result;
    //             }
    //
    //             if (waitTime <= 0 || std::chrono::steady_clock::now() >= deadline) {
    //                 return result;
    //             }
    //             std::this_thread::sleep_for(std::chrono::milliseconds(100));
    //         }
    //     } catch (const std::exception &e) {
    //         log_error << "Receive messages failed, ern: " << queueErn << ", error: " << e.what();
    //     }
    //     return result;
    // }
    //
    // void MongoEnsRepository::deleteMessage(const std::string &receiptHandle) {
    //
    //     try {
    //         const auto filter = make_document(
    //                 kvp("receiptHandle", receiptHandle));
    //
    //    //         auto queueCollection = Database::instance().collection(QUEUE_COLLECTION);
    //         auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);
    //
    //         Entity::EQS::Message message;
    //         if (auto mResult = messageCollection.find_one(filter.view())) {
    //             message.FromDocument(mResult->view());
    //         }
    //
    //         const auto result = messageCollection.delete_many(filter.view());
    //         log_debug << "Message deleted, count: " << result->deleted_count();
    //
    //         if (result && result->deleted_count() > 0 && !message.queueErn.empty()) {
    //             const auto queueFilter = make_document(kvp("ern", message.queueErn));
    //             const auto update = make_document(
    //                     kvp("$inc", make_document(
    //                                 kvp("size", static_cast<int64_t>(-message.size)),
    //                                 kvp("available", static_cast<int64_t>(message.status == Entity::EQS::MessageStatus::AVAILABLE ? -1 : 0)),
    //                                 kvp("delayed", static_cast<int64_t>(message.status == Entity::EQS::MessageStatus::DELAYED ? -1 : 0)),
    //                                 kvp("invisible", static_cast<int64_t>(message.status == Entity::EQS::MessageStatus::INVISIBLE ? -1 : 0)))),
    //                     kvp("$currentDate", make_document(
    //                                 kvp("modified", true))));
    //             queueCollection.update_one(queueFilter.view(), update.view());
    //         }
    //     } catch (const std::exception &e) {
    //         log_error << "Delete message failed, error: " << e.what();
    //     }
    // }

    void MongoEnsRepository::purgeTopic(const std::string &topicErn) {

        try {
            const auto filter = make_document(kvp("topicErn", topicErn));

            auto queueCollection = Database::instance().collection(TOPIC_COLLECTION);
            auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);

            const auto result = messageCollection.delete_many(filter.view());
            log_debug << "Topic purged, ern: " << topicErn << ", count: " << result->deleted_count();

            const auto topicFilter = make_document(kvp("ern", topicErn));
            const auto update = make_document(
                    // The totals too. A purge starts the topic over, so "sent" and "resent" count
                    // from the purge rather than from the topic's creation - what a topic reads as
                    // having sent should not outlive the messages it is supposed to have sent.
                    // Retention removing messages one by one leaves them alone; recountTopics() does.
                    kvp("$set", make_document(
                                kvp("size", static_cast<int64_t>(0)),
                                kvp("available", static_cast<int64_t>(0)),
                                kvp("send", static_cast<int64_t>(0)),
                                kvp("resend", static_cast<int64_t>(0)))),
                    kvp("$currentDate", make_document(
                                kvp("modified", true))));
            queueCollection.update_one(topicFilter.view(), update.view());
        } catch (const std::exception &e) {
            log_error << "Purge topic failed, ern: " << topicErn << ", error: " << e.what();
        }
    }

    void MongoEnsRepository::purgeAllTopics(const std::string &region, const std::string &accountId, const std::string &nameSpace) {

        try {
            auto topicCollection = Database::instance().collection(TOPIC_COLLECTION);
            auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);

            // Filters on the topic's own region/accountId/namespace fields, rather than the
            // previous full scan matching a substring of the ERN: those fields are what the
            // uniqueness of a topic is defined in terms of, and an empty nameSpace means "every
            // namespace of the account" here - which a filter on the field itself cannot say, so
            // it is only appended when one was given.
            document scopeFilter{};
            scopeFilter.append(kvp("region", region), kvp("accountId", accountId));
            if (!nameSpace.empty()) {
                scopeFilter.append(kvp("namespace", nameSpace));
            }

            array ernArray;
            long topicCount = 0;
            for (auto topicCursor = topicCollection.find(scopeFilter.extract()); auto topic: topicCursor) {
                ernArray.append(Entity::ENS::Topic::fromDocument(topic).ern);
                ++topicCount;
            }

            if (topicCount == 0) {
                log_debug << "No topics found, region: " << region << ", accountId: " << accountId;
                return;
            }

            const auto queueFilter = make_document(kvp("ern", make_document(kvp("$in", ernArray.view()))));

            // topicErn, not queueErn: an ENS message has no queueErn at all, so the purge this
            // replaces matched nothing and left every message of every purged topic behind.
            const auto messageResult = messageCollection.delete_many(make_document(kvp("topicErn", make_document(kvp("$in", ernArray.view())))));
            log_debug << "Topics purged, region: " << region << ", accountId: " << accountId << ", topicCount: " << topicCount << ", messageCount: " << messageResult->deleted_count();

            const auto update = make_document(
                    // The totals too. A purge starts the topic over, so "sent" and "resent" count
                    // from the purge rather than from the topic's creation - what a topic reads as
                    // having sent should not outlive the messages it is supposed to have sent.
                    // Retention removing messages one by one leaves them alone; recountTopics() does.
                    kvp("$set", make_document(
                                kvp("size", static_cast<int64_t>(0)),
                                kvp("available", static_cast<int64_t>(0)),
                                kvp("send", static_cast<int64_t>(0)),
                                kvp("resend", static_cast<int64_t>(0)))),
                    kvp("$currentDate", make_document(
                                kvp("modified", true))));
            topicCollection.update_many(queueFilter.view(), update.view());
        } catch
        (
            const std::exception &e
        ) {
            log_error << "Purge all topics failed, region: " << region << ", accountId: " << accountId << ", error: " << e.what();
        }
    }

    long MongoEnsRepository::countMessages() const {

        try {
            auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);

            return messageCollection.count_documents({});
        } catch (const std::exception &e) {
            log_error << "Count messages failed, error: " << e.what();
        }
        return -1;
    }

    long MongoEnsRepository::countMessages(const std::string &topicErn) const {

        try {
            const auto filter = make_document(kvp("topicErn", topicErn));
            auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);

            return messageCollection.count_documents(filter.view());
        } catch (const std::exception &e) {
            log_error << "Count messages failed, ern: " << topicErn << ", error: " << e.what();
        }
        return -1;
    }

    //
    // void MongoEnsRepository::clearMessages() {
    //
    //     try {
    //    //         auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);
    //
    //         const auto result = messageCollection.delete_many({});
    //         log_debug << "All messages deleted, count: " << result->deleted_count();
    //     } catch (const std::exception &e) {
    //         log_error << "Delete all messages failed, error: " << e.what();
    //     }
    // }
    //
    // long MongoEnsRepository::resetExpiredMessages() {
    //
    //     long resetCount = 0;
    //     try {
    //         const auto now = std::chrono::system_clock::now();
    //         std::map<std::string, long> resetCountByQueue;
    //         std::map<std::string, long> delayedResetCountByQueue;
    //
    //    //         auto queueCollection = Database::instance().collection(QUEUE_COLLECTION);
    //         auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);
    //
    //         const auto filter = make_document(kvp("status", MessageStatusToString(Entity::EQS::MessageStatus::INVISIBLE)));
    //         for (auto cursor = messageCollection.find(filter.view()); auto doc: cursor) {
    //             Entity::EQS::Message message;
    //             message.FromDocument(doc);
    //             if (now < message.lastReceived + std::chrono::seconds(message.visibilityTimeout)) continue;
    //
    //             const auto resetFilter = make_document(
    //                     kvp("_id", bsoncxx::oid{message.oid}),
    //                     kvp("status", MessageStatusToString(Entity::EQS::MessageStatus::INVISIBLE)));
    //             const auto update = make_document(
    //                     kvp("$set", make_document(
    //                                 kvp("status", MessageStatusToString(Entity::EQS::MessageStatus::AVAILABLE)),
    //                                 kvp("receiptHandle", ""))),
    //                     kvp("$currentDate", make_document(
    //                                 kvp("modified", true),
    //                                 kvp("lastReceived", true))));
    //             const auto updateResult = messageCollection.update_one(resetFilter.view(), update.view());
    //
    //             // Message was concurrently deleted or already reset since the cursor read it; skip counting.
    //             if (!updateResult || updateResult->modified_count() == 0) continue;
    //
    //             resetCountByQueue[message.queueErn]++;
    //             resetCount++;
    //             log_debug << "Message visibility timeout expired, messageId: " << message.messageId << ", queueErn: " << message.queueErn;
    //         }
    //
    //         const auto delayedFilter = make_document(kvp("status", MessageStatusToString(Entity::EQS::MessageStatus::DELAYED)));
    //         for (auto cursor = messageCollection.find(delayedFilter.view()); auto doc: cursor) {
    //             Entity::EQS::Message message;
    //             message.FromDocument(doc);
    //             if (now < message.delayUntil) continue;
    //
    //             const auto resetFilter = make_document(
    //                     kvp("_id", bsoncxx::oid{message.oid}),
    //                     kvp("status", MessageStatusToString(Entity::EQS::MessageStatus::DELAYED)));
    //             const auto update = make_document(
    //                     kvp("$set", make_document(
    //                                 kvp("status", MessageStatusToString(Entity::EQS::MessageStatus::AVAILABLE)))),
    //                     kvp("$currentDate", make_document(
    //                                 kvp("modified", true))));
    //             const auto updateResult = messageCollection.update_one(resetFilter.view(), update.view());
    //
    //             // Message was concurrently deleted or already reset since the cursor read it; skip counting.
    //             if (!updateResult || updateResult->modified_count() == 0) continue;
    //
    //             delayedResetCountByQueue[message.queueErn]++;
    //             resetCount++;
    //             log_debug << "Message delay expired, messageId: " << message.messageId << ", queueErn: " << message.queueErn;
    //         }
    //
    //         for (const auto &[queueErn, count]: resetCountByQueue) {
    //             const auto queueUpdate = make_document(
    //                     kvp("$inc", make_document(
    //                                 kvp("invisible", -static_cast<int64_t>(count)),
    //                                 kvp("available", static_cast<int64_t>(count)))),
    //                     kvp("$currentDate", make_document(
    //                                 kvp("modified", true))));
    //             queueCollection.update_one(make_document(kvp("ern", queueErn)).view(), queueUpdate.view());
    //         }
    //
    //         for (const auto &[queueErn, count]: delayedResetCountByQueue) {
    //             const auto queueUpdate = make_document(
    //                     kvp("$inc", make_document(
    //                                 kvp("delayed", -static_cast<int64_t>(count)),
    //                                 kvp("available", static_cast<int64_t>(count)))),
    //                     kvp("$currentDate", make_document(
    //                                 kvp("modified", true))));
    //             queueCollection.update_one(make_document(kvp("ern", queueErn)).view(), queueUpdate.view());
    //         }
    //
    //         if (resetCount > 0)
    //             log_info << "Reset expired messages, count: " << resetCount;
    //
    //     } catch (const std::exception &e) {
    //         log_error << "Reset expired messages failed, error: " << e.what();
    //     }
    //     return resetCount;
    // }


    void MongoEnsRepository::recountTopics() {

        try {
            auto messageCollection = Database::instance().collection(MESSAGE_COLLECTION);
            auto topicCollection = Database::instance().collection(TOPIC_COLLECTION);

            struct Counts {
                long messages{};
                long size{};
            };
            std::unordered_map<std::string, Counts> counted;

            // Grouped, counted and summed through the neutral path, so a recount does not need a
            // server to evaluate a pipeline - see Collection::group_count.
            // Hinted, because a bare grouping is never planned on an index - see ensureRecountIndex().
            const auto recountIndex = make_document(kvp("topicErn", 1), kvp("size", 1));
            for (const auto &group: messageCollection.group_count({}, {"topicErn"}, "size", recountIndex.view())) {
                counted[group.key[0]] = {.messages = group.count, .size = group.sum};
            }

            // "send" and "resend" are deliberately not touched - they are lifetime totals, and
            // recomputing them from the messages still stored would make them fall on every purge.
            long topics = 0;
            for (auto cursor = topicCollection.find({}); auto doc: cursor) {
                const auto ernField = doc["ern"];
                if (!ernField || ernField.type() != bsoncxx::type::k_string) continue;
                const auto ern = std::string(ernField.get_string().value);

                const auto it = counted.find(ern);
                const Counts counts = it != counted.end() ? it->second : Counts{};
                topicCollection.update_one(make_document(kvp("ern", ern)).view(),
                                           make_document(kvp("$set", make_document(
                                                                     kvp("available", static_cast<int64_t>(counts.messages)),
                                                                     kvp("size", static_cast<int64_t>(counts.size)))))
                                           .view());
                ++topics;
            }

            log_debug << "Topic counts recounted, topics: " << topics;

        } catch (const std::exception &e) {
            log_error << "Topic recount failed, error: " << e.what();
        }
    }

    // ── Email outbox ─────────────────────────────────────────────────────────

    namespace {
        bsoncxx::types::b_date emailDate(const std::chrono::system_clock::time_point when) {
            return bsoncxx::types::b_date{std::chrono::duration_cast<std::chrono::milliseconds>(when.time_since_epoch())};
        }
    }// namespace

    void MongoEnsRepository::insertEmails(const std::vector<Entity::ENS::Email> &emails) {
        if (emails.empty()) return;
        try {
            std::vector<bsoncxx::document::value> documents;
            documents.reserve(emails.size());
            for (const auto &email: emails) documents.push_back(email.toDocument());
            Database::instance().collection(EMAIL_COLLECTION).insert_many(documents);
        } catch (const std::exception &e) {
            log_error << "Insert emails failed, count: " << emails.size() << ", error: " << e.what();
            throw;
        }
    }

    std::optional<Entity::ENS::Email> MongoEnsRepository::claimNextEmail(const std::chrono::seconds lease) {
        try {
            const auto now = std::chrono::system_clock::now();
            const auto filter = make_document(
                    kvp("status", make_document(kvp("$in", make_array(Entity::ENS::kEmailPending, Entity::ENS::kEmailSending)))),
                    kvp("nextAttemptAt", make_document(kvp("$lte", emailDate(now)))));
            const auto update = make_document(
                    kvp("$set", make_document(kvp("status", Entity::ENS::kEmailSending),
                                              kvp("nextAttemptAt", emailDate(now + lease)))),
                    kvp("$inc", make_document(kvp("attempts", static_cast<std::int64_t>(1)))));

            mongocxx::options::find_one_and_update opts;
            opts.sort(make_document(kvp("nextAttemptAt", 1)));
            opts.return_document(mongocxx::options::return_document::k_after);

            const auto result = Database::instance().collection(EMAIL_COLLECTION).find_one_and_update(filter.view(), update.view(), opts);
            if (!result) return std::nullopt;
            return Entity::ENS::Email::fromDocument(result->view());
        } catch (const std::exception &e) {
            log_error << "Claim email failed, error: " << e.what();
            return std::nullopt;
        }
    }

    void MongoEnsRepository::deleteEmail(const std::string &emailId) {
        try {
            Database::instance().collection(EMAIL_COLLECTION).delete_one(make_document(kvp("emailId", emailId)).view());
        } catch (const std::exception &e) {
            log_error << "Delete email failed, emailId: " << emailId << ", error: " << e.what();
        }
    }

    void MongoEnsRepository::rescheduleEmail(const std::string &emailId, const std::chrono::system_clock::time_point nextAttemptAt, const std::string &error) {
        try {
            const auto update = make_document(kvp("$set", make_document(kvp("status", Entity::ENS::kEmailPending),
                                                                        kvp("nextAttemptAt", emailDate(nextAttemptAt)),
                                                                        kvp("lastError", error))));
            Database::instance().collection(EMAIL_COLLECTION).update_one(make_document(kvp("emailId", emailId)).view(), update.view());
        } catch (const std::exception &e) {
            log_error << "Reschedule email failed, emailId: " << emailId << ", error: " << e.what();
        }
    }

    void MongoEnsRepository::failEmail(const std::string &emailId, const std::string &error, const std::chrono::system_clock::time_point expireAt) {
        try {
            const auto update = make_document(kvp("$set", make_document(kvp("status", Entity::ENS::kEmailFailed),
                                                                        kvp("lastError", error),
                                                                        kvp("expireAt", emailDate(expireAt)))));
            Database::instance().collection(EMAIL_COLLECTION).update_one(make_document(kvp("emailId", emailId)).view(), update.view());
        } catch (const std::exception &e) {
            log_error << "Fail email failed, emailId: " << emailId << ", error: " << e.what();
        }
    }

    std::vector<Entity::ENS::Email> MongoEnsRepository::listEmails(const std::string &topicErn, const std::string &status, const long limit) const {
        std::vector<Entity::ENS::Email> emails;
        try {
            document filter;
            if (!topicErn.empty()) filter.append(kvp("topicErn", topicErn));
            if (!status.empty()) filter.append(kvp("status", status));
            mongocxx::options::find opts;
            opts.sort(make_document(kvp("created", -1)));
            if (limit > 0) opts.limit(limit);
            for (auto cursor = Database::instance().collection(EMAIL_COLLECTION).find(filter.view(), opts); const auto &view: cursor) {
                emails.push_back(Entity::ENS::Email::fromDocument(view));
            }
        } catch (const std::exception &e) {
            log_error << "List emails failed, topicErn: " << topicErn << ", error: " << e.what();
        }
        return emails;
    }

}// namespace Euclid::Database
