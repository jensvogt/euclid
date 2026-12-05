// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// C++ includes
#include <algorithm>
#include <optional>
#include <ranges>
#include <set>
#include <thread>
#include <utility>

// Mongodb includes
#include <bsoncxx/builder/basic/array.hpp>
#include <bsoncxx/builder/basic/document.hpp>
#include <bsoncxx/builder/basic/kvp.hpp>
#include <bsoncxx/types.hpp>
#include <mongocxx/change_stream.hpp>
#include <mongocxx/exception/exception.hpp>
#include <mongocxx/options/change_stream.hpp>
#include <mongocxx/options/find_one_and_update.hpp>
#include <mongocxx/options/index.hpp>
#include <mongocxx/pipeline.hpp>

// Euclid includes
#include <euclid/core/Configuration.h>
#include <euclid/core/EventPusher.h>
#include <euclid/core/LogStream.h>
#include <euclid/core/Scheduler.h>
#include <euclid/core/UuidUtils.h>
#include <euclid/database/Database.h>
#include <euclid/core/JsonUtils.h>
#include <euclid/database/EventBus.h>

namespace Euclid::Database {

    using namespace bsoncxx::builder::basic;

    namespace {

        constexpr auto kPending = "PENDING";
        constexpr auto kClaimed = "CLAIMED";
        // Stored and kept, and not to be delivered yet - see Delivery::heldBy. No query that claims
        // or receives an event asks for this status, which is all it takes to hold one.
        constexpr auto kHeld = "HELD";

        // An envelope as written, held or not. Held: no expiry, since a source may stay stopped for
        // longer than the retention period, and the whole point is that nothing is lost meanwhile;
        // ReleaseHeld() gives it one when it becomes deliverable.
        void appendStatus(bsoncxx::builder::basic::document &doc, const std::string &heldBy,
                          const std::chrono::system_clock::time_point expiresAt) {
            using bsoncxx::builder::basic::kvp;
            if (heldBy.empty()) {
                doc.append(kvp("status", kPending), kvp("expiresAt", bsoncxx::types::b_date{expiresAt}));
            } else {
                doc.append(kvp("status", kHeld), kvp("heldBy", heldBy));
            }
        }

    }// namespace

    void EventBus::ensureIndexes() {
        std::call_once(_indexesOnce, [this] {
            _instanceId = Core::UuidUtils::CreateRandomUuid();

            try {
                auto subscriptions = Database::instance().collection(SUBSCRIPTION_COLLECTION);
                auto events = Database::instance().collection(EVENT_COLLECTION);

                mongocxx::options::index subscriptionOpts;
                subscriptionOpts.unique(true);
                subscriptions.create_index(make_document(kvp("moduleType", 1), kvp("eventType", 1)), subscriptionOpts);
                events.create_index(make_document(kvp("targetModule", 1), kvp("status", 1), kvp("visibleAt", 1)));

                // ClaimEvents takes the OLDEST event a subscriber has, so its query sorts by
                // createdAt - and the index above stops at visibleAt. Without createdAt in an
                // index, the sort is a blocking one: Mongo matches every pending event the
                // subscriber has, sorts all of them, and returns one. Claiming a single event
                // therefore costs a scan of the whole backlog, which is fine at ten events and
                // ruinous at a hundred thousand - measured at ~400ms and 290,000 keys examined per
                // claim on a subscriber that had fallen behind. Worse, it compounds: the further
                // behind a consumer falls the slower each claim gets, so it falls further behind.
                //
                // With this, the common branch (status PENDING) is equality on targetModule and
                // status followed by createdAt in index order, so the first entry examined is the
                // answer. The visibleAt index above still serves the other branch - reclaiming an
                // event whose visibility timeout lapsed - where the candidate set is small.
                events.create_index(make_document(kvp("targetModule", 1), kvp("status", 1), kvp("createdAt", 1)));

                // pollOnce() claims a share per target rather than the oldest overall - see
                // selectBatch() - and walks the targets in targetErn order, oldest first within
                // each. That is equality on the first two keys and the sort in index order, so
                // finding where the next target starts is a seek, not a scan of the one before it.
                events.create_index(make_document(kvp("targetModule", 1), kvp("status", 1), kvp("targetErn", 1), kvp("createdAt", 1)));

                // Acknowledging deletes by eventId (see AckEvent), and nothing above indexes that
                // field: the targetModule prefix narrows the delete to one subscriber and then
                // every event it has is examined to find the one being acknowledged. A consumer
                // acknowledging fifty events in a batch therefore does fifty scans of its own
                // backlog - measured at a 33 SECOND average for ack-events against a backlog of
                // half a million, while every other action in the installation stayed under 20ms.
                //
                // It is also self-reinforcing in the worst way: acknowledging is how the backlog
                // shrinks, so the slower it gets the less it drains, and the less it drains the
                // slower it gets. An eventId is a UUID, so this seeks straight to the one document.
                events.create_index(make_document(kvp("eventId", 1)));

                // Deleting everything queued for a queue or topic that has just been removed. Rare
                // next to the traffic this collection carries, but it has to be a lookup rather
                // than a scan: without it, delete-queue reads every pending event in the
                // installation and the caller times out long before it finishes.
                events.create_index(make_document(kvp("targetErn", 1)));

                // What holds an event back, for a release to find them all and a count to say how
                // many are waiting. Sparse: almost no event is held, and an index over the rest
                // would be one entry per event for nothing.
                mongocxx::options::index heldOpts;
                heldOpts.sparse(true);
                events.create_index(make_document(kvp("heldBy", 1)), heldOpts);

                // Only external envelopes carry expiresAt, so this expires an abandoned
                // consumer's backlog and leaves module deliveries - which have no such field -
                // untouched.
                // A TTL index, and the one index here the in-memory store cannot honour - it keeps
                // documents, not a background expiry thread. An abandoned external subscriber's
                // backlog therefore stays until something removes it, which UnsubscribeExternal and
                // PurgeEphemeralSubscriptions both do; only the week-later sweep is missing.
                mongocxx::options::index expiryOpts;
                expiryOpts.expire_after(std::chrono::seconds(0));
                events.create_index(make_document(kvp("expiresAt", 1)), expiryOpts);

            } catch (const std::exception &e) {
                log_error << "Ensure EventBus indexes failed, error: " << e.what();
            }
        });
    }

    void EventBus::Subscribe(const std::string &moduleType, const std::string &eventType, std::function<bool(const EventEnvelope &)> handler) {

        ensureIndexes();

        {
            std::lock_guard lock(_handlersMutex);
            _handlers[eventType] = std::move(handler);
        }

        try {
            const auto filter = make_document(kvp("moduleType", moduleType), kvp("eventType", eventType));
            const auto update = make_document(kvp("$setOnInsert", make_document(kvp("moduleType", moduleType), kvp("eventType", eventType))));

            mongocxx::options::update opts;
            opts.upsert(true);

            Database::instance().collection(SUBSCRIPTION_COLLECTION).update_one(filter.view(), update.view(), opts);

            invalidateSubscribers(eventType);
            log_info << "EventBus subscription registered, moduleType: " << moduleType << ", eventType: " << eventType;

        } catch (const std::exception &e) {
            log_error << "EventBus subscribe failed, moduleType: " << moduleType << ", eventType: " << eventType << ", error: " << e.what();
        }
    }

    std::shared_ptr<const std::vector<EventBus::SubscriberRecord> > EventBus::subscribersOf(const std::string &eventType) {

        // Five seconds by default. This was off by default once: measured against a local database
        // at ~800 messages/second the cache made no difference, the collection being small and the
        // query cheap next to the send around it. It is on now, with the queue and subscription
        // caches beside it, because every message sent, every object written and every publish
        // asks this, and against a replica set across a network a round trip per event is not
        // cheap. What it costs is immediacy: a subscription created in another process is seen
        // here when the entry runs out. Zero turns it off.
        const auto ttl = std::chrono::seconds(
                Core::Configuration::instance().getOr<long>("euclid.eventbus.subscription-cache-seconds", 5));
        const auto now = std::chrono::steady_clock::now();

        std::uint64_t generation = 0;
        {
            std::lock_guard lock(_cacheMutex);
            if (const auto it = _subscriberCache.find(eventType); it != _subscriberCache.end() && now - it->second.refreshedAt < ttl) {
                return it->second.subscribers;
            }
            generation = _cacheGeneration;
        }

        // Queried with the lock released: holding it here would make every publishing thread in
        // this process wait out one database round trip, which costs more than the occasional
        // duplicate refresh two threads may do when an entry expires under both of them.
        auto subscribers = std::make_shared<std::vector<SubscriberRecord> >();
        try {
            const auto selector = make_document(kvp("eventType", eventType));
            for (auto collection = Database::instance().collection(SUBSCRIPTION_COLLECTION);
                 const auto &doc: collection.find(selector.view())) {

                SubscriberRecord record;
                record.target = std::string(doc["moduleType"].get_string().value);
                record.external = record.target.starts_with(kExternalPrefix);
                if (!record.external) {
                    subscribers->push_back(std::move(record));
                    continue;
                }

                if (doc["accountId"] && doc["accountId"].type() == bsoncxx::type::k_string) {
                    record.accountId = std::string(doc["accountId"].get_string().value);
                }
                if (doc["mode"] && doc["mode"].type() == bsoncxx::type::k_string) {
                    record.mode = DeliveryModeFromString(std::string_view(doc["mode"].get_string().value));
                }
                // Parsed once here rather than on every publish. A filter that cannot be parsed
                // is treated as no filter, which errs towards delivering too much - the opposite
                // would silently drop the events a subscriber asked for.
                if (doc["filter"] && doc["filter"].type() == bsoncxx::type::k_string) {
                    try {
                        if (const auto parsed = boost::json::parse(std::string(doc["filter"].get_string().value)); parsed.is_object()) {
                            record.filter = parsed.as_object();
                        }
                    } catch (const std::exception &) {
                    }
                }
                subscribers->push_back(std::move(record));
            }

        } catch (const std::exception &e) {
            log_error << "EventBus subscriber lookup failed, eventType: " << eventType << ", error: " << e.what();
            return std::make_shared<const std::vector<SubscriberRecord> >();
        }

        std::shared_ptr<const std::vector<SubscriberRecord> > result = std::move(subscribers);
        {
            std::lock_guard lock(_cacheMutex);
            // Not stored if the subscriptions changed while this read them - see _cacheGeneration.
            if (ttl.count() > 0 && generation == _cacheGeneration) {
                _subscriberCache.insert_or_assign(eventType, CacheEntry{.refreshedAt = now, .subscribers = result});
            }
        }
        return result;
    }

    void EventBus::invalidateSubscribers(const std::string &eventType) {
        std::lock_guard lock(_cacheMutex);
        if (eventType.empty()) _subscriberCache.clear();
        else _subscriberCache.erase(eventType);
        ++_cacheGeneration;
    }

    void EventBus::PublishBatch(const std::string &eventType,
                                const std::vector<std::pair<boost::json::value, Delivery> > &batch,
                                const std::string &sourceModule) {

        if (batch.empty()) return;

        ensureIndexes();

        try {
            // Resolved once for the whole batch. Every event in it carries the same type, and the
            // subscriber list is a property of the type - asking per event was a round trip for an
            // answer that could not have changed between two of them.
            std::set<std::string> targets;
            std::set<std::string> externalTargets;
            std::set<std::string> liveTargets;

            const auto accountOf = [](const boost::json::value &payload) -> const boost::json::value * {
                if (!payload.is_object()) return nullptr;
                return payload.as_object().if_contains("accountId");
            };

            for (const auto subscribers = subscribersOf(eventType); const auto &record: *subscribers) {
                if (!record.external) {
                    targets.insert(record.target);
                    continue;
                }
                // Filters and account scoping are per payload, so an external subscriber is kept
                // only if at least one event in the batch is for it - and each envelope below is
                // written only for the events that actually matched.
                externalTargets.insert(record.target);
            }

            if (targets.empty() && externalTargets.empty()) {
                log_debug << "EventBus publish batch, no subscribers, eventType: " << eventType;
                return;
            }

            const auto subscribers = subscribersOf(eventType);
            const auto now = std::chrono::system_clock::now();

            std::vector<bsoncxx::document::value> documents;
            documents.reserve(batch.size() * (targets.size() + externalTargets.size()));

            for (const auto &[payload, delivery]: batch) {

                const auto payloadJson = boost::json::serialize(payload);
                const auto &payloadObject = payload.is_object() ? payload.as_object() : boost::json::object{};

                for (const auto &target: targets) {
                    bsoncxx::builder::basic::document doc;
                    doc.append(kvp("eventId", Core::UuidUtils::CreateRandomUuid()),
                               kvp("eventType", eventType),
                               kvp("sourceModule", sourceModule),
                               kvp("targetModule", target),
                               kvp("targetErn", delivery.targetErn),
                               kvp("sourceErn", delivery.sourceErn),
                               kvp("messageId", delivery.messageId),
                               kvp("payload", payloadJson),
                               kvp("claimedBy", ""),
                               kvp("attempts", static_cast<int64_t>(0)),
                               kvp("visibleAt", bsoncxx::types::b_date{now}),
                               kvp("createdAt", bsoncxx::types::b_date{now}));
                    appendStatus(doc, delivery.heldBy, now + std::chrono::seconds(kModuleRetentionSeconds));
                    documents.push_back(doc.extract());
                }

                for (const auto &record: *subscribers) {
                    if (!record.external || record.mode == DeliveryMode::Live) continue;

                    bool matches = true;
                    for (const auto &[key, expected]: record.filter) {
                        const auto *actual = payloadObject.if_contains(key);
                        if (actual == nullptr || *actual != expected) {
                            matches = false;
                            break;
                        }
                    }
                    if (!matches) continue;
                    if (const auto *eventAccount = accountOf(payload);
                        eventAccount != nullptr && eventAccount->is_string() && !record.accountId.empty()
                        && record.accountId != std::string(eventAccount->as_string().c_str())) {
                        continue;
                    }

                    bsoncxx::builder::basic::document doc;
                    doc.append(kvp("eventId", Core::UuidUtils::CreateRandomUuid()),
                               kvp("eventType", eventType),
                               kvp("sourceModule", sourceModule),
                               kvp("targetModule", record.target),
                               kvp("payload", payloadJson),
                               kvp("claimedBy", ""),
                               kvp("attempts", static_cast<int64_t>(0)),
                               kvp("visibleAt", bsoncxx::types::b_date{now}),
                               kvp("createdAt", bsoncxx::types::b_date{now}));
                    appendStatus(doc, delivery.heldBy, now + std::chrono::seconds(kExternalRetentionSeconds));
                    documents.push_back(doc.extract());
                }
            }

            const auto inserted = Database::instance().collection(EVENT_COLLECTION).insert_many(documents);

            // Every external target, whether or not an event in this batch matched it: a waiter
            // woken for nothing claims, finds nothing and waits again, which is cheaper than
            // working out here which ones matched.
            for (const auto &target: externalTargets) _receiveWaiters.Wake(target);

            // Live subscribers are deliberately not served here. A push is per event and goes over
            // a connection rather than into the store, so there is no round trip to batch away -
            // and a batch is by definition a bulk operation, where a consumer that wanted every
            // event pushed live would be the wrong consumer for it. Durable delivery is unaffected:
            // a live subscriber that also stores gets its envelope above.
            log_info << "EventBus published batch, eventType: " << eventType << ", events: " << batch.size()
                     << ", envelopes: " << inserted;

        } catch (const std::exception &e) {
            log_error << "EventBus publish batch failed, eventType: " << eventType << ", error: " << e.what();
        }
    }

    void EventBus::Publish(const std::string &eventType, const boost::json::value &payload, const std::string &sourceModule,
                           const Delivery &delivery) {

        ensureIndexes();

        try {
            // A module type subscribes to everything of a type; an external subscriber may have
            // asked for a subset, so its filter is applied here rather than at delivery. Storing
            // an envelope only to drop it later would make a consumer's backlog depend on how
            // busy the whole installation is instead of on what it asked for.
            const auto &payloadObject = payload.is_object() ? payload.as_object() : boost::json::object{};

            const auto matchesFilter = [&payloadObject](const SubscriberRecord &record) {
                for (const auto &[key, expected]: record.filter) {
                    const auto *actual = payloadObject.if_contains(key);
                    if (actual == nullptr || *actual != expected) return false;
                }
                return true;
            };

            // Account scoping for external subscribers: an event whose payload names an account
            // is only ever stored for subscribers of that account. An event that names none is
            // delivered as before - which is why a module publishing user-visible events should
            // put accountId in the payload.
            const auto *eventAccount = payloadObject.if_contains("accountId");
            const auto matchesAccount = [&](const SubscriberRecord &record) {
                if (eventAccount == nullptr || !eventAccount->is_string()) return true;
                if (record.accountId.empty()) return true;
                return record.accountId == std::string(eventAccount->as_string().c_str());
            };

            std::set<std::string> targets;
            std::set<std::string> externalTargets;// durable: an envelope is stored for each
            std::set<std::string> liveTargets;    // live: pushed to whoever is connected, stored nowhere
            for (const auto subscribers = subscribersOf(eventType); const auto &record: *subscribers) {
                if (!record.external) {
                    targets.insert(record.target);
                    continue;
                }
                if (!matchesFilter(record) || !matchesAccount(record)) continue;
                if (record.mode == DeliveryMode::Live) liveTargets.insert(record.target);
                else externalTargets.insert(record.target);
            }

            if (targets.empty() && externalTargets.empty() && liveTargets.empty()) {
                log_debug << "EventBus publish, no subscribers, eventType: " << eventType;
                return;
            }

            const auto now = std::chrono::system_clock::now();
            const auto payloadJson = boost::json::serialize(payload);
            auto eventCollection = Database::instance().collection(EVENT_COLLECTION);

            const auto held = !delivery.heldBy.empty();

            for (const auto &target: targets) {
                bsoncxx::builder::basic::document doc;
                doc.append(kvp("eventId", Core::UuidUtils::CreateRandomUuid()),
                           kvp("eventType", eventType),
                           kvp("sourceModule", sourceModule),
                           kvp("targetModule", target),
                           kvp("targetErn", delivery.targetErn),
                           kvp("sourceErn", delivery.sourceErn),
                           kvp("messageId", delivery.messageId),
                           kvp("payload", payloadJson),
                           kvp("claimedBy", ""),
                           kvp("attempts", static_cast<int64_t>(0)),
                           kvp("visibleAt", bsoncxx::types::b_date{now}),
                           kvp("createdAt", bsoncxx::types::b_date{now}));
                // The expiry is the backstop. Acking is still what normally removes one of these;
                // this is what removes the ones nobody ever takes - see kModuleRetentionSeconds.
                appendStatus(doc, delivery.heldBy, now + std::chrono::seconds(kModuleRetentionSeconds));
                eventCollection.insert_one(doc.extract().view());
            }

            for (const auto &target: externalTargets) {
                bsoncxx::builder::basic::document doc;
                doc.append(kvp("eventId", Core::UuidUtils::CreateRandomUuid()),
                           kvp("eventType", eventType),
                           kvp("sourceModule", sourceModule),
                           kvp("targetModule", target),
                           kvp("payload", payloadJson),
                           kvp("claimedBy", ""),
                           kvp("attempts", static_cast<int64_t>(0)),
                           kvp("visibleAt", bsoncxx::types::b_date{now}),
                           kvp("createdAt", bsoncxx::types::b_date{now}));
                appendStatus(doc, delivery.heldBy, now + std::chrono::seconds(kExternalRetentionSeconds));
                eventCollection.insert_one(doc.extract().view());
                if (!held) _receiveWaiters.Wake(target);
            }

            // Pushed after the writes, never instead of them: for a durable subscriber the store
            // is the truth and this only saves it the trouble of asking. A push that fails costs
            // latency - the subscriber finds the event on its next receive-events - which is why
            // nothing here is retried or waited on.
            //
            // Not for a held event, which is not to be read yet. A live subscriber - pushed to,
            // stored nowhere - therefore does not get one at all: there is nothing to hold it in.
            if (!held) pushToSessions(eventType, payloadObject, externalTargets, liveTargets);

            log_info << "EventBus published, eventType: " << eventType << ", modules: " << targets.size()
                    << ", subscribers: " << externalTargets.size() << ", live: " << liveTargets.size();

        } catch (const std::exception &e) {
            log_error << "EventBus publish failed, eventType: " << eventType << ", error: " << e.what();
        }
    }

    // The live end of a subscription: the gateway holds the websocket connections, so a push goes
    // to it over the same one-shot ingest socket a module already uses, addressed to a subscriber
    // name rather than broadcast. A subscriber with nothing connected simply gets no push.
    //
    // What is sent differs by mode, and the difference is not cosmetic. A live subscriber gets the
    // event, because nothing else will ever carry it. A durable subscriber gets only a notice that
    // something is waiting, because two instances share a name and both would otherwise act on the
    // same event - the atomic claim in ClaimEvents() is what makes exactly one of them process it,
    // and a push that carried the payload would go around it.
    void EventBus::pushToSessions(const std::string &eventType, const boost::json::object &payload,
                                  const std::set<std::string> &durableTargets, const std::set<std::string> &liveTargets) {

        if (durableTargets.empty() && liveTargets.empty()) return;

        const auto stringField = [&payload](const char *key) {
            const auto *value = payload.if_contains(key);
            return value != nullptr && value->is_string() ? std::string(value->as_string().c_str()) : std::string();
        };
        const auto accountId = stringField("accountId");
        const auto region = stringField("region");

        const auto nameOf = [](const std::string &target) {
            return target.substr(std::string_view(kExternalPrefix).size());
        };

        for (const auto &target: liveTargets) {
            auto body = payload;
            body["delivery"] = "live";
            Core::EventPusher::PushToSubscriber(nameOf(target), eventType, accountId, region, body);
        }

        for (const auto &target: durableTargets) {
            notifySubscriber(PendingNotify{.subscriber = nameOf(target), .eventType = eventType,
                                           .accountId = accountId, .region = region});
        }
    }

    void EventBus::notifySubscriber(const PendingNotify &pending) {

        const auto interval = std::chrono::milliseconds(
                Core::Configuration::instance().getOr<long>("euclid.eventbus.notify-interval-ms", 100));
        const auto now = std::chrono::steady_clock::now();
        const auto key = pending.subscriber + "|" + pending.eventType;

        {
            std::lock_guard lock(_notifyMutex);
            if (const auto it = _lastNotifiedAt.find(key); it != _lastNotifiedAt.end() && now - it->second < interval) {
                // Already told about this recently: remember that there is more, and let the
                // flush say so once. A notice carries nothing, so the one that goes out stands
                // for all of them.
                _pendingNotifications.insert_or_assign(key, pending);
                return;
            }
            _lastNotifiedAt.insert_or_assign(key, now);
        }

        // Started on first use rather than in Start(): a module that only publishes - esm, for
        // one - never calls Start(), and it is exactly the module that produces bursts.
        std::call_once(_notifyFlushOnce, [this, interval] {
            auto &scheduler = Core::Scheduler::instance();
            scheduler.Start();
            scheduler.SchedulePeriodic("eventbus-notify-flush", [this] { flushNotifications(); }, interval);
        });

        Core::EventPusher::PushToSubscriber(pending.subscriber, pending.eventType, pending.accountId, pending.region,
                                            boost::json::object{{"delivery", "notify"}, {"eventType", pending.eventType}});
    }

    void EventBus::flushNotifications() {

        std::map<std::string, PendingNotify> pending;
        {
            std::lock_guard lock(_notifyMutex);
            pending.swap(_pendingNotifications);

            const auto now = std::chrono::steady_clock::now();
            for (const auto &[key, notify]: pending) _lastNotifiedAt.insert_or_assign(key, now);

            // Subscribers that have gone quiet are forgotten, so this does not grow with every
            // name that ever received one.
            std::erase_if(_lastNotifiedAt, [&now](const auto &entry) {
                return now - entry.second > std::chrono::minutes(5);
            });
        }

        for (const auto &[key, notify]: pending) {
            Core::EventPusher::PushToSubscriber(notify.subscriber, notify.eventType, notify.accountId, notify.region,
                                                boost::json::object{{"delivery", "notify"}, {"eventType", notify.eventType}});
        }
    }

    // ── External subscribers ─────────────────────────────────────────────────
    //
    // Everything below works on the same two collections as the module path, with the subscriber
    // name standing where a module type stands - see kExternalPrefix.

    namespace {
        std::string externalTarget(const std::string &subscriber) {
            return std::string(EventBus::kExternalPrefixValue()) + subscriber;
        }
    }// namespace

    std::string_view EventBus::DeliveryModeToString(const DeliveryMode mode) {
        return mode == DeliveryMode::Live ? "live" : "durable";
    }

    EventBus::DeliveryMode EventBus::DeliveryModeFromString(const std::string_view mode) {
        return mode == "live" ? DeliveryMode::Live : DeliveryMode::Durable;
    }

    void EventBus::SubscribeExternal(const std::string &subscriber, const std::string &eventType,
                                     const boost::json::object &filter, const std::string &accountId,
                                     const DeliveryMode mode, const bool ephemeral) {

        ensureIndexes();

        try {
            const auto target = externalTarget(subscriber);
            const auto now = std::chrono::system_clock::now();

            // Upserted, so re-subscribing with a different filter changes the subscription rather
            // than failing or quietly creating a second one - an application that redeploys with
            // a narrower filter should end up narrower.
            const auto selector = make_document(kvp("moduleType", target), kvp("eventType", eventType));
            const auto update = make_document(
                    kvp("$set", make_document(
                                kvp("filter", boost::json::serialize(filter)),
                                kvp("accountId", accountId),
                                kvp("mode", std::string(DeliveryModeToString(mode))),
                                kvp("external", true),
                                kvp("ephemeral", ephemeral),
                                kvp("lastSeenAt", bsoncxx::types::b_date{now}))),
                    kvp("$setOnInsert", make_document(
                                kvp("moduleType", target),
                                kvp("eventType", eventType),
                                kvp("createdAt", bsoncxx::types::b_date{now}))));

            mongocxx::options::update opts;
            opts.upsert(true);

            Database::instance().collection(SUBSCRIPTION_COLLECTION).update_one(selector.view(), update.view(), opts);

            invalidateSubscribers(eventType);
            log_info << "EventBus external subscription registered, subscriber: " << subscriber << ", eventType: " << eventType
                    << ", mode: " << DeliveryModeToString(mode);

        } catch (const std::exception &e) {
            log_error << "EventBus external subscribe failed, subscriber: " << subscriber << ", error: " << e.what();
        }
    }

    long EventBus::UnsubscribeExternal(const std::string &subscriber, const std::string &eventType) {

        ensureIndexes();

        try {
            const auto target = externalTarget(subscriber);

            bsoncxx::builder::basic::document selector;
            selector.append(kvp("moduleType", target));
            if (!eventType.empty()) selector.append(kvp("eventType", eventType));

            const auto removed = Database::instance().collection(SUBSCRIPTION_COLLECTION).delete_many(selector.view());

            // The events go with the subscription: keeping a backlog for something nobody is
            // listening to any more is what the retention index exists to prevent, and doing it
            // now is better than waiting a week for it.
            bsoncxx::builder::basic::document eventSelector;
            eventSelector.append(kvp("targetModule", target));
            if (!eventType.empty()) eventSelector.append(kvp("eventType", eventType));
            Database::instance().collection(EVENT_COLLECTION).delete_many(eventSelector.view());

            invalidateSubscribers(eventType);
            const auto count = removed ? static_cast<long>(removed->deleted_count()) : 0;
            log_info << "EventBus external subscription removed, subscriber: " << subscriber << ", count: " << count;
            return count;

        } catch (const std::exception &e) {
            log_error << "EventBus external unsubscribe failed, subscriber: " << subscriber << ", error: " << e.what();
            return 0;
        }
    }

    long EventBus::PurgeEphemeralSubscriptions() {

        ensureIndexes();

        try {
            // The events go too, for the same reason UnsubscribeExternal() takes them: a
            // subscription that no longer exists must not leave a backlog behind. An ephemeral
            // one should have none - it is live-mode, so nothing was ever stored for it - but a
            // subscription that was switched to durable while attached would.
            std::vector<std::string> targets;
            const auto ephemeralSelector = make_document(kvp("ephemeral", true));
            for (auto subscriptions = Database::instance().collection(SUBSCRIPTION_COLLECTION);
                 const auto &doc: subscriptions.find(ephemeralSelector.view())) {
                targets.emplace_back(doc["moduleType"].get_string().value);
            }
            if (targets.empty()) return 0;

            bsoncxx::builder::basic::array names;
            for (const auto &target: targets) names.append(target);

            const auto removed = Database::instance().collection(SUBSCRIPTION_COLLECTION).delete_many(make_document(kvp("ephemeral", true)).view());
            Database::instance().collection(EVENT_COLLECTION).delete_many(make_document(kvp("targetModule", make_document(kvp("$in", names)))).view());

            const auto count = removed ? static_cast<long>(removed->deleted_count()) : 0;
            invalidateSubscribers("");
            if (count > 0) log_info << "EventBus removed ephemeral subscriptions left by a previous run, count: " << count;
            return count;

        } catch (const std::exception &e) {
            log_error << "EventBus purge of ephemeral subscriptions failed, error: " << e.what();
            return 0;
        }
    }

    std::vector<EventBus::Subscription> EventBus::ListSubscriptions(const std::string &subscriber) const {

        std::vector<Subscription> result;
        try {
            const auto selector = make_document(kvp("moduleType", externalTarget(subscriber)));
            for (auto subscriptions = Database::instance().collection(SUBSCRIPTION_COLLECTION);
                 const auto &doc: subscriptions.find(selector.view())) {

                Subscription subscription;
                subscription.subscriber = subscriber;
                subscription.eventType = std::string(doc["eventType"].get_string().value);
                subscription.accountId = doc["accountId"] && doc["accountId"].type() == bsoncxx::type::k_string
                                                 ? std::string(doc["accountId"].get_string().value)
                                                 : "";
                if (doc["filter"] && doc["filter"].type() == bsoncxx::type::k_string) {
                    try {
                        if (const auto parsed = boost::json::parse(std::string(doc["filter"].get_string().value)); parsed.is_object()) {
                            subscription.filter = parsed.as_object();
                        }
                    } catch (const std::exception &) {
                        // A filter that cannot be parsed is reported as none rather than failing
                        // the listing.
                    }
                }
                if (doc["mode"] && doc["mode"].type() == bsoncxx::type::k_string) {
                    subscription.mode = DeliveryModeFromString(std::string_view(doc["mode"].get_string().value));
                }
                if (doc["createdAt"]) subscription.createdAt = system_clock::time_point{doc["createdAt"].get_date().value};
                if (doc["lastSeenAt"]) subscription.lastSeenAt = system_clock::time_point{doc["lastSeenAt"].get_date().value};
                result.push_back(std::move(subscription));
            }

        } catch (const std::exception &e) {
            log_error << "EventBus list subscriptions failed, subscriber: " << subscriber << ", error: " << e.what();
        }
        return result;
    }

    std::vector<EventEnvelope> EventBus::ClaimEvents(const std::string &subscriber, const long maxEvents, const std::chrono::seconds visibility) {

        ensureIndexes();

        std::vector<EventEnvelope> claimed;
        try {
            const auto target = externalTarget(subscriber);
            const auto now = std::chrono::system_clock::now();

            auto eventCollection = Database::instance().collection(EVENT_COLLECTION);

            // Pending, or claimed by somebody whose lease has run out. Asked twice - once to find
            // candidates and again in the claim itself - because a sibling instance can claim a
            // candidate in between, and the second asking is what stops this one taking it back.
            const auto claimable = [&now] {
                return make_array(
                        make_document(kvp("status", kPending)),
                        make_document(kvp("status", kClaimed), kvp("visibleAt", make_document(kvp("$lte", bsoncxx::types::b_date{now})))));
            };

            // ── 1. what is waiting ──────────────────────────────────────────
            mongocxx::options::find findOpts;
            findOpts.sort(make_document(kvp("createdAt", 1)));
            findOpts.limit(std::clamp<long>(maxEvents, 1, kBatchSize));

            bsoncxx::builder::basic::array candidateIds;
            long candidates = 0;
            for (const auto filter = make_document(kvp("targetModule", target), kvp("$or", claimable()));
                 const auto &doc: eventCollection.find(filter.view(), findOpts)) {
                candidateIds.append(doc["_id"].get_oid());
                ++candidates;
            }
            if (candidates == 0) return claimed;

            // ── 2. claim them ───────────────────────────────────────────────
            // A token per call, for the same reason pollOnce() uses one: two instances of one
            // subscriber share its name, so claimedBy cannot tell this call's events from a
            // sibling's, and the token can.
            const auto claimToken = Core::UuidUtils::CreateRandomUuid();
            const auto selector = make_document(
                    kvp("_id", make_document(kvp("$in", candidateIds))),
                    kvp("$or", claimable()));
            const auto update = make_document(
                    kvp("$set", make_document(
                                kvp("status", kClaimed),
                                kvp("claimedBy", subscriber),
                                kvp("claimToken", claimToken),
                                kvp("visibleAt", bsoncxx::types::b_date{now + visibility}))),
                    kvp("$inc", make_document(kvp("attempts", static_cast<int64_t>(1)))));

            const auto claimResult = eventCollection.update_many(selector.view(), update.view());
            if (!claimResult || claimResult->modified_count() == 0) return claimed;// every one lost to a sibling

            // ── 3. read back exactly what was won ───────────────────────────
            const auto mine = make_document(
                    kvp("_id", make_document(kvp("$in", candidateIds))),
                    kvp("claimToken", claimToken));
            mongocxx::options::find mineOpts;
            mineOpts.sort(make_document(kvp("createdAt", 1)));

            for (const auto &view: eventCollection.find(mine.view(), mineOpts)) {

                EventEnvelope envelope;
                envelope.eventId = std::string(view["eventId"].get_string().value);
                envelope.eventType = std::string(view["eventType"].get_string().value);
                envelope.sourceModule = std::string(view["sourceModule"].get_string().value);

                // Absent on events published before these were envelope fields, and on domain
                // events, which address nobody.
                if (const auto field = view["targetErn"]; field && field.type() == bsoncxx::type::k_string) envelope.targetErn = std::string(field.get_string().value);
                if (const auto field = view["sourceErn"]; field && field.type() == bsoncxx::type::k_string) envelope.sourceErn = std::string(field.get_string().value);
                if (const auto field = view["messageId"]; field && field.type() == bsoncxx::type::k_string) envelope.messageId = std::string(field.get_string().value);
                envelope.attempts = static_cast<long>(view["attempts"].get_int64().value);
                envelope.createdAt = system_clock::time_point{view["createdAt"].get_date().value};
                try {
                    envelope.payload = boost::json::parse(std::string(view["payload"].get_string().value));
                } catch (const std::exception &) {
                    envelope.payload = boost::json::value{};
                }
                claimed.push_back(std::move(envelope));
            }

            if (!claimed.empty()) {
                Database::instance().collection(SUBSCRIPTION_COLLECTION).update_many(
                        make_document(kvp("moduleType", target)).view(),
                        make_document(kvp("$set", make_document(kvp("lastSeenAt", bsoncxx::types::b_date{now})))).view());
            }

        } catch (const std::exception &e) {
            log_error << "EventBus claim failed, subscriber: " << subscriber << ", error: " << e.what();
        }
        return claimed;
    }

    bool EventBus::AckEvent(const std::string &subscriber, const std::string &eventId) {

        try {
            const auto result = Database::instance().collection(EVENT_COLLECTION).delete_one(
                    make_document(kvp("targetModule", externalTarget(subscriber)), kvp("eventId", eventId)).view());
            return result && result->deleted_count() > 0;

        } catch (const std::exception &e) {
            log_error << "EventBus ack failed, subscriber: " << subscriber << ", eventId: " << eventId << ", error: " << e.what();
            return false;
        }
    }

    long EventBus::AckEvents(const std::string &subscriber, const std::vector<std::string> &eventIds) {

        if (eventIds.empty()) return 0;

        try {
            bsoncxx::builder::basic::array ids;
            for (const auto &eventId: eventIds) ids.append(eventId);

            // One statement for the batch, served by the eventId index; the targetModule term is
            // what keeps one subscriber from acknowledging another's events by ID.
            const auto result = Database::instance().collection(EVENT_COLLECTION).delete_many(
                    make_document(kvp("targetModule", externalTarget(subscriber)), kvp("eventId", make_document(kvp("$in", ids)))).view());
            return result ? static_cast<long>(result->deleted_count()) : 0;

        } catch (const std::exception &e) {
            log_error << "EventBus ack failed, subscriber: " << subscriber << ", events: " << eventIds.size() << ", error: " << e.what();
            return 0;
        }
    }

    std::vector<EventEnvelope> EventBus::ReceiveEvents(const std::string &subscriber, const long maxEvents, const std::chrono::seconds visibility,
                                                       const std::chrono::steady_clock::time_point deadline) {

        // Enrolled before the first claim, not after it comes back empty: an insert between the
        // two would otherwise wake nobody, and this would sleep through the event it was waiting for.
        const auto waiter = _receiveWaiters.Enroll(externalTarget(subscriber));

        while (true) {
            const auto seen = waiter.Generation();
            auto events = ClaimEvents(subscriber, maxEvents, visibility);
            if (!events.empty() || std::chrono::steady_clock::now() >= deadline) return events;
            waiter.Wait(seen, deadline);
        }
    }

    void EventBus::StartExternalWatch() {

        ensureIndexes();

        // Inserts for external subscribers only, filtered on the server: a module delivery never
        // crosses the wire. The regex is copied into the document, so the string need not outlive it.
        const std::string externalPattern = "^" + std::string(kExternalPrefix);
        _receiveWaiters.Watch(EVENT_COLLECTION,
                              make_document(
                                      kvp("operationType", "insert"),
                                      kvp("fullDocument.targetModule", bsoncxx::types::b_regex{externalPattern})),
                              "targetModule");
    }

    long EventBus::CountEvents(const std::string &subscriber) const {

        try {
            return static_cast<long>(Database::instance().collection(EVENT_COLLECTION).count_documents(
                    make_document(kvp("targetModule", externalTarget(subscriber)),
                                                           // Not what is held: those cannot be received yet, and a backlog
                                                           // that counted them would keep a consumer polling for nothing.
                                                           kvp("status", make_document(kvp("$in", make_array(kPending, kClaimed))))).view()));

        } catch (const std::exception &e) {
            log_error << "EventBus count failed, subscriber: " << subscriber << ", error: " << e.what();
            return 0;
        }
    }

    // A module's subscriptions are the ones it registered on this startup, and nothing else. They
    // outlive the process that wrote them, so an event type a module used to handle and no longer
    // does would otherwise keep being fanned out to it forever - deliveries nothing will ever
    // claim, and after an event type is renamed, deliveries in a shape the module can no longer
    // read. Removing them here means a rename needs no migration: the old name stops being
    // subscribed the first time the new binary starts.
    void EventBus::pruneStaleSubscriptions(const std::string &moduleType) {

        std::vector<std::string> handled;
        {
            std::lock_guard lock(_handlersMutex);
            handled.reserve(_handlers.size());
            for (const auto &eventType: _handlers | std::views::keys) handled.push_back(eventType);
        }

        // A process that registered no handler at all says nothing about what it wants, and must
        // not be read as saying it wants nothing.
        if (handled.empty()) return;

        try {
            bsoncxx::builder::basic::array current;
            for (const auto &eventType: handled) current.append(eventType);

            const auto selector = make_document(
                    kvp("moduleType", moduleType),
                    kvp("eventType", make_document(kvp("$nin", current))));

            if (const auto removed = Database::instance().collection(SUBSCRIPTION_COLLECTION).delete_many(selector.view());
                removed && removed->deleted_count() > 0) {
                invalidateSubscribers("");
                log_info << "EventBus removed stale subscriptions, moduleType: " << moduleType << ", count: " << removed->deleted_count();
            }

        } catch (const std::exception &e) {
            log_error << "EventBus prune failed, moduleType: " << moduleType << ", error: " << e.what();
        }
    }

    void EventBus::Start(const std::string &moduleType, const std::chrono::milliseconds pollInterval) {

        ensureIndexes();
        pruneStaleSubscriptions(moduleType);

        auto &scheduler = Core::Scheduler::instance();
        scheduler.Start();
        scheduler.SchedulePeriodic("eventbus-poll-" + moduleType, [this, moduleType] { pollOnce(moduleType); }, pollInterval);
        scheduler.SchedulePeriodic("eventbus-reap", [this] { reap(); }, std::chrono::seconds(10));

        // The change stream is a latency shortcut over the poll above, not the delivery mechanism:
        // it carries no payload and does nothing but call pollOnce() sooner than the timer would.
        // A change stream needs a replica set to tail an oplog, which the in-memory store has
        // neither of - so on that backend the poll simply runs alone, and the only thing lost is
        // the sub-second wake-up. Started only where it can work, rather than started and left to
        // throw: an exception per reconnect delay, for the life of the process, is how a log
        // becomes unreadable.
        if (Database::instance().inMemory()) {
            log_info << "EventBus polling only, no change stream on the in-memory backend, interval: " << pollInterval.count() << "ms";
        } else {
            std::thread([this, moduleType] { watchLoop(moduleType); }).detach();
        }

        log_info << "EventBus started, moduleType: " << moduleType << ", instanceId: " << _instanceId;
    }

    void EventBus::watchLoop(const std::string &moduleType) {

        while (true) {
            try {
                const auto entry = Database::instance().client();
                auto eventCollection = (*entry)[Database::instance().databaseName()][EVENT_COLLECTION];

                // Server-side filter: only inserts targeting this moduleType wake this watcher up,
                // so many module types can share the collection without waking each other for
                // irrelevant traffic. Deliberately insert-only (not update) - reap()'s status reset
                // is covered by the next safety-net sweep instead, which keeps this filter simple
                // and avoids needing full_document(updateLookup) for update events.
                mongocxx::pipeline pipeline;
                pipeline.match(make_document(
                        kvp("operationType", "insert"),
                        kvp("fullDocument.targetModule", moduleType)));

                mongocxx::options::change_stream options;
                options.max_await_time(std::chrono::seconds(30));

                auto stream = eventCollection.watch(pipeline, options);
                log_info << "EventBus change stream opened, moduleType: " << moduleType;

                // Catches anything inserted in the gap between a previous stream dying (or this
                // being the first connection ever) and this watch() call taking effect.
                pollOnce(moduleType);

                // begin() == end() just means "no notification within max_await_time" - it does
                // NOT mean the stream died, so the fix is to keep re-checking the *same* stream
                // (calling begin() again), not to tear it down and reconnect from scratch. Only a
                // thrown exception (an actual network/cursor error) falls through to the reconnect
                // below. Runs until that happens - this loop has no other exit.
                for (auto it = stream.begin();; it = stream.begin()) {
                    for (; it != stream.end(); ++it) {
                        pollOnce(moduleType);// pure wake-up signal - the claim re-reads status from the DB itself
                    }
                }

            } catch (const mongocxx::exception &e) {

                // 40573 is not a failure to retry - it is the deployment saying it has no oplog to
                // tail, which is true of every standalone mongod and stays true until somebody
                // restarts it as a replica set. Retrying costs an error line every
                // kWatchReconnectDelay per module type, for the life of the process, which is the
                // unreadable log Start() takes care to avoid on the in-memory backend. Delivery is
                // unaffected: the change stream only ever called pollOnce() sooner than the poll
                // timer would have, so dropping it here leaves the poll running alone.
                if (e.code().value() == kChangeStreamUnsupported) {
                    log_warning << "EventBus polling only, this MongoDB deployment is a standalone and has no oplog to"
                                   " tail; start it as a replica set to get sub-second delivery, moduleType: " << moduleType;
                    return;
                }
                log_error << "EventBus change stream failed, moduleType: " << moduleType << ", error: " << e.what() << ", reconnecting";

            } catch (const std::exception &e) {
                log_error << "EventBus change stream failed, moduleType: " << moduleType << ", error: " << e.what() << ", reconnecting";
            }

            std::this_thread::sleep_for(kWatchReconnectDelay);
        }
    }

    long EventBus::PendingDeliveries(const std::string &targetErn) const {

        if (targetErn.empty()) return 0;

        try {
            return static_cast<long>(Database::instance().collection(EVENT_COLLECTION)
                                             .count_documents(make_document(kvp("targetErn", targetErn)).view()));

        } catch (const std::exception &e) {
            log_error << "EventBus could not count deliveries, targetErn: " << targetErn << ", error: " << e.what();
        }
        return -1;
    }

    long EventBus::DiscardDeliveries(const std::string &targetErn) {

        if (targetErn.empty()) return 0;

        try {
            const auto removed = Database::instance().collection(EVENT_COLLECTION)
                                         .delete_many(make_document(kvp("targetErn", targetErn)).view());
            return removed ? static_cast<long>(removed->deleted_count()) : 0;

        } catch (const std::exception &e) {
            log_error << "EventBus could not discard deliveries, targetErn: " << targetErn << ", error: " << e.what();
        }
        return 0;
    }

    long EventBus::HoldDeliveries(const std::string &sourceErn) {

        if (sourceErn.empty()) return 0;

        try {
            // The expiry goes with the hold: a held event waits for as long as its source is
            // stopped, which may be longer than any retention period.
            const auto result = Database::instance().collection(EVENT_COLLECTION).update_many(
                    make_document(kvp("sourceErn", sourceErn), kvp("status", kPending)).view(),
                    make_document(kvp("$set", make_document(kvp("status", kHeld), kvp("heldBy", sourceErn))),
                                  kvp("$unset", make_document(kvp("expiresAt", "")))).view());
            return result ? static_cast<long>(result->modified_count()) : 0;

        } catch (const std::exception &e) {
            log_error << "EventBus could not hold deliveries, sourceErn: " << sourceErn << ", error: " << e.what();
        }
        return -1;
    }

    long EventBus::ReleaseHeld(const std::string &heldBy) {

        if (heldBy.empty()) return 0;

        try {
            auto eventCollection = Database::instance().collection(EVENT_COLLECTION);
            const auto now = std::chrono::system_clock::now();

            // One update per event rather than one for all: each gets the retention of its own kind
            // back - a module's envelope and an external subscriber's are kept for different times -
            // and which it is, is only known by reading it. In pages, so a source stopped for a
            // long time does not come back as one enormous statement.
            constexpr long kPage = 1000;
            long released = 0;
            std::set<std::string> woken;
            for (;;) {
                mongocxx::options::find opts;
                opts.limit(kPage);
                std::vector<std::pair<bsoncxx::document::value, bsoncxx::document::value> > updates;
                for (const auto &doc: eventCollection.find(make_document(kvp("heldBy", heldBy), kvp("status", kHeld)).view(), opts)) {
                    const auto target = std::string(doc["targetModule"].get_string().value);
                    const auto external = target.starts_with(kExternalPrefixValue());
                    const auto retention = std::chrono::seconds(external ? kExternalRetentionSeconds : kModuleRetentionSeconds);
                    if (external) woken.insert(target);
                    updates.emplace_back(make_document(kvp("_id", doc["_id"].get_oid())),
                                         make_document(kvp("$set", make_document(kvp("status", kPending),
                                                                                 kvp("visibleAt", bsoncxx::types::b_date{now}),
                                                                                 kvp("expiresAt", bsoncxx::types::b_date{now + retention}))),
                                                       kvp("$unset", make_document(kvp("heldBy", "")))));
                }
                if (updates.empty()) break;
                const auto result = eventCollection.update_each(updates);
                released += result ? static_cast<long>(result->modified_count()) : 0;
                if (static_cast<long>(updates.size()) < kPage) break;
            }

            // Whoever is waiting on a receive is told now, rather than finding out on its next
            // poll; module pollers find them on their own next pass.
            for (const auto &target: woken) _receiveWaiters.Wake(target);
            return released;

        } catch (const std::exception &e) {
            log_error << "EventBus could not release held events, heldBy: " << heldBy << ", error: " << e.what();
        }
        return -1;
    }

    long EventBus::CountHeld(const std::string &heldBy) const {

        if (heldBy.empty()) return 0;

        try {
            return static_cast<long>(Database::instance().collection(EVENT_COLLECTION)
                                             .count_documents(make_document(kvp("heldBy", heldBy), kvp("status", kHeld)).view()));
        } catch (const std::exception &e) {
            log_error << "EventBus could not count held events, heldBy: " << heldBy << ", error: " << e.what();
        }
        return -1;
    }

    std::vector<bsoncxx::oid> EventBus::selectBatch(const std::string &moduleType) {

        auto events = Database::instance().collection(EVENT_COLLECTION);

        struct Lane {
            LaneKey key;
            std::vector<bsoncxx::oid> ids;
        };

        const auto keyOf = [](const bsoncxx::document::view &doc) {
            const auto field = doc["targetErn"];
            if (!field || field.type() != bsoncxx::type::k_string) return LaneKey{.missing = true};
            return LaneKey{.targetErn = std::string(field.get_string().value)};
        };

        // Where the previous pass stopped looking, if it stopped before the end.
        std::optional<LaneKey> after;
        {
            std::lock_guard lock(_laneMutex);
            if (const auto it = _laneCursors.find(moduleType); it != _laneCursors.end()) after = it->second;
        }
        const bool resumed = after.has_value();
        bool wrapped = false;
        bool exhausted = false;// every waiting lane has been looked at

        // Pages in (targetErn, createdAt) order, so each page is whole lanes, oldest first within
        // each, and the next lane starts where the last page's last lane ended. Only _id and the
        // lane are wanted; the payload is the heavy part of an envelope and is read once, after the
        // claim, for the events actually won.
        mongocxx::options::find findOpts;
        findOpts.sort(make_document(kvp("targetErn", 1), kvp("createdAt", 1)));
        findOpts.limit(kBatchSize);
        findOpts.projection(make_document(kvp("_id", 1), kvp("targetErn", 1)));

        std::vector<Lane> lanes;
        for (int scans = 0; scans < kMaxLaneScans && std::cmp_less(lanes.size(), kBatchSize); ++scans) {

            bsoncxx::builder::basic::document filter;
            filter.append(kvp("targetModule", moduleType), kvp("status", kPending));
            if (after.has_value()) {
                // After the lane with no targetErn comes every lane that has one - any string at
                // all, "" included, which is where domain events live.
                if (after->missing) filter.append(kvp("targetErn", make_document(kvp("$gte", ""))));
                else filter.append(kvp("targetErn", make_document(kvp("$gt", after->targetErn))));
            }

            std::vector<Lane> page;
            long returned = 0;
            const auto cursor = events.find(filter.extract(), findOpts);
            for (const auto &doc: cursor) {
                ++returned;
                auto key = keyOf(doc);
                if (page.empty() || !(page.back().key == key)) page.push_back(Lane{.key = std::move(key), .ids = {}});
                page.back().ids.push_back(doc["_id"].get_oid().value);
            }

            if (returned == 0) {
                // The end of the range. A pass that began part way along goes round once to the
                // beginning for the lanes before its starting point.
                if (resumed && !wrapped) {
                    wrapped = true;
                    after.reset();
                    continue;
                }
                exhausted = true;
                break;
            }

            // A full page has most likely cut its last lane short. That lane is left for the next
            // scan to start on, so it gets a page of its own rather than whatever was left of this
            // one - unless it is the only lane on the page, in which case a page is its share.
            if (returned == kBatchSize && page.size() > 1) page.pop_back();

            bool cameRound = false;
            for (auto &lane: page) {
                // Having wrapped, reaching a lane this pass already has means every lane has been
                // seen once.
                if (std::ranges::any_of(lanes, [&lane](const Lane &known) { return known.key == lane.key; })) {
                    cameRound = true;
                    break;
                }
                lanes.push_back(std::move(lane));
            }
            if (cameRound) {
                exhausted = true;
                break;
            }
            after = lanes.back().key;
        }

        // More lanes than slots: the ones past the batch get nothing this pass and are where the
        // next one starts.
        if (std::cmp_greater(lanes.size(), kBatchSize)) {
            lanes.resize(kBatchSize);
            exhausted = false;
        }

        {
            std::lock_guard lock(_laneMutex);
            if (exhausted || lanes.empty()) _laneCursors.erase(moduleType);
            else _laneCursors[moduleType] = lanes.back().key;
        }

        // Round robin: the oldest of every lane, then the second oldest of every lane, and so on.
        // A target with one event waiting is served on the first round however much another target
        // has queued, and a target alone takes the whole batch.
        std::vector<bsoncxx::oid> selected;
        selected.reserve(kBatchSize);
        for (std::size_t round = 0; std::cmp_less(selected.size(), kBatchSize); ++round) {
            bool any = false;
            for (const auto &lane: lanes) {
                if (round >= lane.ids.size()) continue;
                selected.push_back(lane.ids[round]);
                any = true;
                if (std::cmp_greater_equal(selected.size(), kBatchSize)) break;
            }
            if (!any) break;
        }
        return selected;
    }

    void EventBus::pollOnce(const std::string &moduleType) {

        // A batch, claimed and settled together.
        //
        // This used to be a loop of find_one_and_update, and a delete_one after each handler - two
        // synchronous round trips per event. On a loaded installation a round trip is about 13.6
        // ms, so the consumer drained at roughly 37 events a second no matter what was waiting for
        // it, and kBatchSize=10 capped each wake-up below even that. Measured against it: an ESM
        // purge publishing one delivery per removed object filled the collection at about 1,600 a
        // minute faster than this could empty it, and the remainder had to be deleted by hand.
        //
        // Now it is about five round trips for the whole batch however large the batch is. The
        // producer side of the same path was batched first; this is the half that makes that
        // worth doing rather than merely moving the pile.

        try {
            auto eventCollection = Database::instance().collection(EVENT_COLLECTION);
            const auto now = std::chrono::system_clock::now();

            // ── 1. what is waiting, a share per target ──────────────────────
            const auto selected = selectBatch(moduleType);
            if (selected.empty()) return;

            bsoncxx::builder::basic::array candidateIds;
            for (const auto &id: selected) candidateIds.append(id);

            // ── 2. claim them ───────────────────────────────────────────────
            // A token per batch rather than the instance id alone. Two instances of a module poll
            // the same events, and "claimedBy me" cannot tell this batch from one of mine that
            // timed out and was reaped back to PENDING in between - the token can, so what is read
            // back in step 3 is exactly what this pass won and nothing else.
            const auto claimToken = Core::UuidUtils::CreateRandomUuid();
            const auto claimed = make_document(
                    kvp("_id", make_document(kvp("$in", candidateIds))),
                    kvp("status", kPending));
            const auto claim = make_document(
                    kvp("$set", make_document(
                                kvp("status", kClaimed),
                                kvp("claimedBy", _instanceId),
                                kvp("claimToken", claimToken),
                                kvp("visibleAt", bsoncxx::types::b_date{now + kVisibilityTimeout}))),
                    kvp("$inc", make_document(kvp("attempts", static_cast<int64_t>(1)))));

            const auto claimResult = eventCollection.update_many(claimed.view(), claim.view());
            if (!claimResult || claimResult->modified_count() == 0) return;// every one lost to a sibling

            // ── 3. read back exactly what was won ───────────────────────────
            // Filtered on _id as well as the token so it is served by the _id index rather than
            // needing one of its own.
            const auto mine = make_document(
                    kvp("_id", make_document(kvp("$in", candidateIds))),
                    kvp("claimToken", claimToken));

            // Sorted, because the batch is no longer one oldest-first run and the read-back was
            // never ordered anyway: without a sort MongoDB returns whatever order it finds them in,
            // and a target's events have to reach its handler in the order they were made.
            mongocxx::options::find readBackOpts;
            readBackOpts.sort(make_document(kvp("createdAt", 1)));

            std::vector<bsoncxx::document::value> batch;
            batch.reserve(static_cast<size_t>(claimResult->modified_count()));
            for (const auto &doc: eventCollection.find(mine.view(), readBackOpts)) batch.emplace_back(doc);

            // ── 4. hand each one to its handler ─────────────────────────────
            bsoncxx::builder::basic::array acked;
            bsoncxx::builder::basic::array requeue;
            long ackedCount = 0;
            long requeueCount = 0;

            for (const auto &document: batch) {
                const auto view = document.view();

                EventEnvelope envelope;
                envelope.eventId = std::string(view["eventId"].get_string().value);
                envelope.eventType = std::string(view["eventType"].get_string().value);
                envelope.sourceModule = std::string(view["sourceModule"].get_string().value);

                // Absent on events published before these were envelope fields, and on domain
                // events, which address nobody.
                if (const auto field = view["targetErn"]; field && field.type() == bsoncxx::type::k_string) envelope.targetErn = std::string(field.get_string().value);
                if (const auto field = view["sourceErn"]; field && field.type() == bsoncxx::type::k_string) envelope.sourceErn = std::string(field.get_string().value);
                if (const auto field = view["messageId"]; field && field.type() == bsoncxx::type::k_string) envelope.messageId = std::string(field.get_string().value);

                envelope.attempts = view["attempts"].get_int64().value;
                envelope.createdAt = system_clock::time_point{view["createdAt"].get_date().value};
                try {
                    envelope.payload = boost::json::parse(std::string(view["payload"].get_string().value));
                } catch (const std::exception &e) {
                    log_error << "EventBus payload parse failed, eventId: " << envelope.eventId << ", error: " << e.what();
                }

                std::function<bool(const EventEnvelope &)> handler;
                {
                    std::lock_guard lock(_handlersMutex);
                    if (const auto it = _handlers.find(envelope.eventType); it != _handlers.end()) handler = it->second;
                }

                bool ok = false;
                if (!handler) {

                    // Acked and left alone, deliberately. It is tempting to also delete the
                    // subscription record that caused the delivery - no handler looks like proof
                    // that it is stale - but this runs on watchLoop's detached thread, which has
                    // no exit and keeps polling while the process tears down around it. A handler
                    // map that has already been destroyed is indistinguishable from one that never
                    // had the entry, so a shutting-down instance would delete a record every other
                    // instance of its module still depends on.
                    //
                    // Stale records are removed by pruneStaleSubscriptions() at start-up instead,
                    // where the process is whole and its handlers are all registered.
                    log_warning << "EventBus no local handler for eventType: " << envelope.eventType << ", acking to avoid poison delivery";
                    ok = true;

                } else {
                    try {
                        ok = handler(envelope);
                    } catch (const std::exception &e) {
                        log_error << "EventBus handler threw, eventType: " << envelope.eventType << ", error: " << e.what();
                        ok = false;
                    }
                }

                if (ok) {
                    acked.append(view["_id"].get_oid());
                    ++ackedCount;
                } else if (envelope.attempts >= kMaxAttempts) {
                    // Per document, and left that way: a delivery that has failed five times is
                    // rare enough that batching its move would be complexity bought with nothing.
                    moveToDlq(view, "max attempts exceeded");
                } else {
                    requeue.append(view["_id"].get_oid());
                    ++requeueCount;
                }
            }

            // ── 5. settle the batch ─────────────────────────────────────────
            // Two statements rather than one per event. A handler that took a while ran between
            // the claim and here, which is exactly what the visibility timeout is for: if this
            // process dies in between, reap() puts the whole batch back.
            if (ackedCount > 0) {
                eventCollection.delete_many(make_document(kvp("_id", make_document(kvp("$in", acked)))).view());
            }
            if (requeueCount > 0) {
                eventCollection.update_many(
                        make_document(kvp("_id", make_document(kvp("$in", requeue)))).view(),
                        make_document(kvp("$set", make_document(
                                                  kvp("status", kPending),
                                                  kvp("visibleAt", bsoncxx::types::b_date{std::chrono::system_clock::now()})))).view());
            }

        } catch (const std::exception &e) {
            log_error << "EventBus poll failed, moduleType: " << moduleType << ", error: " << e.what();
        }
    }

    void EventBus::reap() {

        try {
            const auto now = std::chrono::system_clock::now();
            auto eventCollection = Database::instance().collection(EVENT_COLLECTION);

            const auto filter = make_document(kvp("status", kClaimed), kvp("visibleAt", make_document(kvp("$lte", bsoncxx::types::b_date{now}))));
            const auto update = make_document(kvp("$set", make_document(kvp("status", kPending))));

            if (const auto result = eventCollection.update_many(filter.view(), update.view()); result && result->modified_count() > 0) {
                log_warning << "EventBus reaped stuck deliveries, count: " << result->modified_count();
            }

        } catch (const std::exception &e) {
            log_error << "EventBus reap failed, error: " << e.what();
        }
    }

    void EventBus::moveToDlq(const bsoncxx::document::view &doc, const std::string &reason) {

        try {
            document dlqDoc;
            for (const auto &field: doc) {

                // Not simply kvp(key, field.get_value()): re-appending a value view turns an empty
                // string into a null, and a delivery carries several - targetErn, sourceErn and
                // messageId are all empty on a domain event, which addresses nobody. This copy is
                // what an operator reads to work out what was lost, so it has to be the document
                // that was there rather than an approximation of it.
                if (field.type() == bsoncxx::type::k_string) {
                    dlqDoc.append(kvp(field.key(), std::string(field.get_string().value)));
                    continue;
                }
                dlqDoc.append(kvp(field.key(), field.get_value()));
            }
            dlqDoc.append(kvp("dlqReason", reason));

            Database::instance().collection(DLQ_COLLECTION).insert_one(dlqDoc.view());
            Database::instance().collection(EVENT_COLLECTION).delete_one(make_document(kvp("_id", doc["_id"].get_oid())).view());

            log_error << "EventBus moved delivery to DLQ, eventId: " << std::string(doc["eventId"].get_string().value) << ", reason: " << reason;

        } catch (const std::exception &e) {
            log_error << "EventBus moveToDlq failed, error: " << e.what();
        }
    }

}// namespace Euclid::Database