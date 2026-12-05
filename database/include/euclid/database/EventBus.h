// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

// C++ includes
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

// Boost includes
#include <boost/json.hpp>

// Mongodb includes
#include <bsoncxx/document/view.hpp>
#include <bsoncxx/oid.hpp>

// Euclid includes
#include <euclid/database/ChangeWaiters.h>

namespace Euclid::Database {

    using std::chrono::system_clock;

    /**
     * @brief One delivery of a published event to a subscribing module type.
     */
    struct EventEnvelope {

        /**
         * @brief ID of this delivery (not the same value across different target modules for the
         * same Publish() call - each fan-out target gets its own envelope/ID).
         */
        std::string eventId;

        /**
         * @brief Producer-namespaced event type, e.g. "esm.bucket.deleted".
         */
        std::string eventType;

        /**
         * @brief Module type that published the event, e.g. "esm".
         */
        std::string sourceModule;

        /**
         * @brief Arbitrary event payload - the message itself, and nothing about where it is going.
         */
        boost::json::value payload;

        /**
         * @brief Queue or topic this delivery is to be put into, or empty for a domain event.
         *
         * @par
         * A field of the envelope rather than of the payload, because it is not part of the
         * message - it is the address on the outside of it. Keeping it here is also what makes it
         * indexable: when a queue is deleted, everything still queued for it has to be found and
         * discarded, and searching inside a serialised payload would mean reading every pending
         * event in the installation.
         */
        std::string targetErn;

        /**
         * @brief Bucket or topic the delivery came from, or empty for a domain event.
         */
        std::string sourceErn;

        /**
         * @brief Identity of the message being delivered, or empty for a domain event.
         */
        std::string messageId;

        /**
         * @brief Number of times this delivery has been claimed (including the current claim).
         */
        long attempts = 0;

        /**
         * @brief When the event was published.
         */
        system_clock::time_point createdAt;
    };

    /**
     * @brief Internal, cross-process event bus for module-to-module notifications.
     *
     * @par
     * Every euclid module runs as its own OS process, and a module type may run several
     * instances at once (see RepositoryFactory/MongoEqsRepository's queue-claim pattern, which
     * this mirrors). EventBus lets module A publish a domain event (e.g. "esm.bucket.deleted")
     * that fans out to every subscribing module *type* exactly once each, while - within a
     * module type - only one of its running instances ever processes a given delivery. There is
     * no user-visible resource here: no queue or topic is exposed via CLI/DTO/HTTP, unlike
     * EQS/ENS. Two collections back this, both private to EventBus: "internal_event_subscriptions"
     * (who wants what) and "internal_events" (pending/claimed deliveries); failed deliveries that
     * exhaust their retry budget are moved to "internal_events_dlq".
     *
     * @par Delivery semantics
     * At-least-once, no ordering guarantee (same as an SQS standard queue). A delivery is claimed
     * via an atomic find-and-update (status PENDING -> CLAIMED, stamped with this process's
     * instance ID and a visibility deadline); if the handler doesn't ack in time - including on
     * a crash - a periodic reap resets it to PENDING for another instance to pick up. After
     * kMaxAttempts failed/timed-out attempts, a delivery is moved to the DLQ collection instead
     * of retried forever.
     *
     * @par Delivery trigger
     * A background thread watches "internal_events" via a MongoDB change stream (requires the
     * server to run as a replica set - even a single-node one - which is what enables change
     * streams at all), filtered server-side to inserts targeting this moduleType, and attempts a
     * claim the moment one arrives - this is what gives near-instant delivery instead of waiting
     * out a poll interval. The stream is only a wake-up signal though; the actual claim still
     * goes through the same atomic find-and-update either way, so correctness never depends on
     * the stream not missing anything. Start()'s pollInterval is a much slower safety-net sweep
     * layered on top, catching anything a dead/reconnecting stream would otherwise leave stranded
     * (e.g. the gap before the watch thread's first connection succeeds); it also intentionally
     * doesn't fire on updates (like reap()'s status reset), so a reaped delivery is picked up by
     * this sweep or the next stream event for a fresh insert, not necessarily instantly.
     *
     * @par Usage
     * @code
     * // In modules/esm/src/main.cpp, after Database::instance().initialize():
     * EventBus::instance().Subscribe("eqs", "esm.bucket.deleted", [](const EventEnvelope &e) {
     *     // handle e.payload; return true to ack, false to retry
     *     return true;
     * });
     * EventBus::instance().Start("eqs");
     *
     * // Anywhere, including from a different module's process:
     * EventBus::instance().Publish("esm.bucket.deleted", boost::json::value{{"ern", ern}}, "esm");
     * @endcode
     *
     * @author jensvogt47\@gmail.com
     */
    class EventBus {

    public:

        /**
         * @brief Singleton instance
         */
        static EventBus &instance() {
            static EventBus bus;
            return bus;
        }

        EventBus(const EventBus &) = delete;

        EventBus &operator=(const EventBus &) = delete;

        /**
         * @brief Registers this process's interest in an event type.
         *
         * Idempotent and persisted (upserted into "internal_event_subscriptions"), so a
         * publisher never needs to know its subscribers - and future modules can subscribe
         * without any change to the publishing module. Call before Start(); requires
         * Database::instance().initialize() to already have run.
         *
         * @param moduleType this process's module type, e.g. "eqs"
         * @param eventType event type to subscribe to, e.g. "esm.bucket.deleted"
         * @param handler invoked once per claimed delivery; return true to ack (delete the
         * delivery), false to retry it. Exceptions are caught and treated as a failed attempt.
         */
        void Subscribe(const std::string &moduleType, const std::string &eventType,
                       std::function<bool(const EventEnvelope &)> handler);

        /**
         * @brief Starts this process's change-stream watcher (the primary, low-latency delivery
         * path), a safety-net poll at pollInterval, and stuck-claim reaping. Call once, after all
         * Subscribe() calls for this process.
         *
         * @param pollInterval cadence of the safety-net sweep, not the normal delivery latency -
         * see the class-level "Delivery trigger" note. Defaults to a slow 30s since the change
         * stream handles the normal case.
         */
        void Start(const std::string &moduleType, std::chrono::milliseconds pollInterval = std::chrono::seconds(30));

        /**
         * @brief Claims and delivers one batch of a module's pending events, then returns.
         *
         * @par
         * What Start()'s change stream and safety-net poll both call. Public so that it can be
         * driven from a test: the alternative is to Start() a scheduler and wait, which pins
         * timing rather than behaviour, and this is the path that decides whether an event is
         * delivered once, delivered twice, or quietly lost. It had no coverage at all while it was
         * private.
         *
         * @par
         * One batch, not a drain - it claims up to kBatchSize and settles them. Call it again
         * while it reports work, which is what a poll loop does.
         *
         * @param moduleType the module whose events to deliver.
         */
        void pollOnce(const std::string &moduleType);

        /**
         * @brief Publishes an event, fanning it out to every module type currently subscribed to
         * eventType (one delivery per subscribing module type, regardless of how many instances
         * of that module type are running). A no-op if nobody is subscribed. Requires
         * Database::instance().initialize() to already have run.
         */
        /**
         * @brief Where a delivery is going, as opposed to what it carries.
         *
         * @par
         * Domain events ("esm.object.created" and the like) leave this empty: they are published to
         * whoever is interested and address nobody. A delivery ("esm.subscription.delivery",
         * "ens.message.published") is the opposite - it exists to put one message into one named
         * queue or topic, and that address belongs on the envelope rather than mixed into the
         * message a consumer will hand on unchanged.
         */
        struct Delivery {

            /**
             * @brief Queue or topic to deliver into.
             */
            std::string targetErn;

            /**
             * @brief Bucket or topic the message came from.
             */
            std::string sourceErn;

            /**
             * @brief Identity of the message being delivered.
             */
            std::string messageId;

            /**
             * @brief What is holding this event back, or empty to deliver it as usual.
             *
             * @par
             * Set by a stopped source - a bucket somebody ran "esm stop-bucket" on. The event is
             * stored as it always is, for every subscriber it always was, but HELD: nothing claims
             * it, nothing receives it, it is pushed to nobody, and it does not expire. ReleaseHeld()
             * with the same value makes it an ordinary pending event again. Usable on a domain event
             * too, which addresses nobody and so leaves the other three fields empty.
             */
            std::string heldBy;
        };

        void Publish(const std::string &eventType, const boost::json::value &payload, const std::string &sourceModule,
                     const Delivery &delivery = {});

        /**
         * @brief One event each for many payloads, written in a single round trip.
         *
         * @par
         * Same envelopes as Publish(), same subscribers, same order - the difference is entirely
         * in how they reach the store. A purge publishes one esm.object.deleted per object because
         * a subscriber keeping an index of keys has to be told which ones went, and doing that an
         * insert at a time made the announcing cost more than the deleting: 1,000 envelopes
         * measured 13,621 ms one at a time against 29 ms together, and the subscriber list was
         * queried once per event for an answer that does not change within a page.
         *
         * @par
         * Nothing here is atomic and it does not pretend to be. The insert is unordered, so one
         * rejected envelope does not stop the others - which is the same guarantee a caller had
         * when it wrote them in a loop.
         *
         * @param eventType the type every event in the batch carries.
         * @param batch the payload and delivery for each event, in order.
         * @param sourceModule the module publishing them.
         */
        void PublishBatch(const std::string &eventType,
                          const std::vector<std::pair<boost::json::value, Delivery> > &batch,
                          const std::string &sourceModule);

        // ── External subscribers ─────────────────────────────────────────────
        //
        // The same bus, for consumers that are not euclid modules: an application, an SDK, a
        // Spring service. They differ from a module type in three ways and in nothing else.
        //
        // They register a durable *name* rather than a module type, and get their own envelope
        // per event exactly as a module type does - so two applications watching the same bucket
        // both receive it, while two instances of one application share a name and whichever
        // claims it first processes it. That is what makes a queue per consumer unnecessary.
        //
        // They pull rather than being called: no handler exists in any process, so an envelope
        // waits until ClaimEvents() takes it and AckEvent() deletes it. Nothing else removes it,
        // and an unacked claim becomes visible again when its lease runs out.
        //
        // And they carry a filter, evaluated at publish time, so a subscriber only ever stores
        // the events it asked for rather than everything of that type in the installation.

        /**
         * @brief How a subscriber's events reach it.
         *
         * @par
         * DURABLE stores an envelope per event and keeps it until the subscriber acknowledges
         * it, so nothing is lost while the subscriber is away. When a websocket session is
         * attached to the name, a notification is pushed as well - not the event itself, because
         * two instances sharing a name must not both act on it, and the atomic claim in
         * ClaimEvents() is what decides which one does.
         *
         * @par
         * LIVE stores nothing: the event is pushed to whatever sessions are attached and is gone.
         * That is what a view wants - a UI showing a bucket has no use for the hour of events it
         * missed while nobody was looking at it, and paying a database write per event for them
         * is worse than not having them.
         */
        enum class DeliveryMode { Durable, Live };

        /**
         * @brief One external subscription, as returned by ListSubscriptions().
         */
        struct Subscription {
            std::string subscriber;
            std::string eventType;
            boost::json::object filter;
            std::string accountId;
            DeliveryMode mode = DeliveryMode::Durable;
            system_clock::time_point createdAt;
            system_clock::time_point lastSeenAt;
        };

        /**
         * @brief Registers a durable external subscription, or updates its filter.
         *
         * @param subscriber name the consumer claims events under; instances of one application
         * share it deliberately, so an event is processed once between them.
         * @param eventType event type to receive, e.g. "esm.object.created".
         * @param filter exact-match key/value pairs the event payload must satisfy; empty
         * receives every event of this type.
         * @param accountId account the subscriber belongs to - an event whose payload names a
         * different account is never stored for it.
         * @param mode whether events are kept until acknowledged or only pushed to whoever is
         * connected - see DeliveryMode.
         */
        void SubscribeExternal(const std::string &subscriber, const std::string &eventType,
                               const boost::json::object &filter, const std::string &accountId,
                               DeliveryMode mode = DeliveryMode::Durable, bool ephemeral = false);

        /**
         * @brief Removes every ephemeral subscription, i.e. every one that belonged to a
         * websocket connection rather than to a client that named itself.
         *
         * @par
         * Called by the manager as the gateway starts. An ephemeral subscription exists only for
         * as long as the connection that created it, and no connection can outlive the gateway
         * process - so any left in the database are from a previous run that ended without
         * cleaning up, and none can belong to a live session. They store nothing (ephemeral
         * subscriptions are live-mode), so this is tidiness rather than a leak, but a listing
         * full of dead names is its own kind of cost.
         *
         * @return number of subscriptions removed.
         */
        long PurgeEphemeralSubscriptions();

        /**
         * @brief The string a DeliveryMode is stored and reported as ("durable"/"live").
         */
        [[nodiscard]]
        static std::string_view DeliveryModeToString(DeliveryMode mode);

        /**
         * @brief Reads a DeliveryMode back, defaulting to durable for anything unrecognized -
         * losing events because a mode was misspelled would be the worse failure.
         */
        [[nodiscard]]
        static DeliveryMode DeliveryModeFromString(std::string_view mode);

        /**
         * @brief Removes an external subscription, and every event still waiting for it.
         *
         * @param subscriber subscriber name.
         * @param eventType event type to stop receiving; empty removes all of this subscriber's.
         * @return number of subscriptions removed.
         */
        long UnsubscribeExternal(const std::string &subscriber, const std::string &eventType);

        /**
         * @brief Discards every undelivered event addressed to one delivery target.
         *
         * @par
         * A delivery names where it is going in its payload - an EQS queue or an ENS topic - and
         * when that target is deleted, everything queued for it is undeliverable. Left alone the
         * backlog is not merely wasted: each event is claimed, found to have nowhere to go, warned
         * about and acked, so an application that restarts a few times during a busy run leaves
         * behind hundreds of thousands of log lines about queues nobody has referred to in hours.
         *
         * @par
         * Removed in one statement rather than one at a time, because the target is gone for all
         * of them at once - the first delivery to discover it can clear the rest.
         *
         * @param targetErn the queue or topic ERN the deliveries name.
         * @return how many were discarded.
         */
        long DiscardDeliveries(const std::string &targetErn);

        /**
         * @brief How many undelivered events are addressed to one delivery target.
         *
         * @par
         * DiscardDeliveries() asked the same question and answered it by deleting, which is no use
         * to a caller deciding whether deleting is allowed. delete-queue --if-empty needs to know
         * that events are still on their way into a queue: they are about to become messages in
         * it, so a queue with a delivery backlog is in use however empty the queue itself looks.
         *
         * @param targetErn the queue or topic ERN the deliveries name.
         * @return how many are waiting; 0 for an empty ERN, and -1 when the question could not be
         * answered. Not 0 for a failed query: this decides whether a destructive call may proceed,
         * and "the database did not answer" is not evidence that nothing is waiting - the same
         * reason Euclid::CLI::Exists has a third answer rather than folding could-not-tell into no.
         */
        [[nodiscard]] long PendingDeliveries(const std::string &targetErn) const;

        /**
         * @brief Holds the deliveries from one source that are still waiting, as though they had
         * been published while it was stopped - see Delivery::heldBy.
         *
         * @par
         * Only the pending ones. One claimed already is being delivered right now and is left to
         * finish; holding it would leave its delivery half done. Domain events cannot be found by
         * their source - it is inside a payload stored as text - so only those published after the
         * source stopped are held.
         *
         * @param sourceErn the bucket or topic the deliveries came from.
         * @return how many were held, or -1 when that could not be done.
         */
        long HoldDeliveries(const std::string &sourceErn);

        /**
         * @brief Makes every event held under this value an ordinary pending event again, with a
         * fresh retention period, and wakes whoever waits to receive one.
         *
         * @return how many were released, or -1 when that could not be done.
         */
        long ReleaseHeld(const std::string &heldBy);

        /**
         * @brief How many events are held under this value.
         *
         * @return the count, or -1 when it could not be counted.
         */
        [[nodiscard]] long CountHeld(const std::string &heldBy) const;

        /**
         * @brief Lists a subscriber's subscriptions.
         *
         * @param subscriber subscriber name.
         * @return its subscriptions.
         */
        [[nodiscard]]
        std::vector<Subscription> ListSubscriptions(const std::string &subscriber) const;

        /**
         * @brief Claims up to maxEvents of a subscriber's waiting events.
         *
         * @par
         * The same atomic claim a module instance makes: an event handed out here is invisible to
         * any other claimer until the lease expires, and comes back if it is never acked - so a
         * consumer that crashes mid-work loses nothing.
         *
         * @par
         * Claimed as a batch, the way pollOnce() claims for a module: about three round trips
         * however many events come back, where it used to be one find_one_and_update per event.
         *
         * @param subscriber subscriber name.
         * @param maxEvents largest number of events to claim, capped at kBatchSize.
         * @param visibility how long the claim holds before the events become claimable again.
         * @return the claimed events, oldest first.
         */
        [[nodiscard]]
        std::vector<EventEnvelope> ClaimEvents(const std::string &subscriber, long maxEvents, std::chrono::seconds visibility);

        /**
         * @brief ClaimEvents(), waiting until deadline for something to arrive when nothing is there.
         *
         * @par
         * The long poll behind receive-events. It used to be a loop around ClaimEvents() with a
         * 250 ms sleep, which is eighty queries for one idle twenty-second wait, per client, all
         * of them answering nothing. This waits on a condition variable instead, woken when an
         * event for the subscriber is inserted - by StartExternalWatch()'s change stream for one
         * published in another process, or by Publish() directly for one published in this one.
         *
         * @par
         * The wake-up only says "look again"; the claim is still the atomic one, so two instances
         * woken by the same insert cannot both get the event. Without a change stream - a
         * standalone MongoDB, the in-memory or EMD backend, or one that is reconnecting - it looks
         * again every 250 ms, as it always did; with one, every 2 s as a safety net for what an
         * insert-only stream cannot see, such as a lease running out.
         *
         * @param subscriber subscriber name.
         * @param maxEvents largest number of events to claim.
         * @param visibility how long the claim holds.
         * @param deadline when to give up and answer with nothing; one already passed claims once.
         * @return the claimed events, oldest first, or none if the deadline passed first.
         */
        [[nodiscard]]
        std::vector<EventEnvelope> ReceiveEvents(const std::string &subscriber, long maxEvents, std::chrono::seconds visibility,
                                                 std::chrono::steady_clock::time_point deadline);

        /**
         * @brief Starts the change stream that wakes ReceiveEvents() waiters in this process.
         *
         * @par
         * One per process, whatever number of subscribers it serves, and filtered on the server
         * to inserts for external subscribers - module deliveries never reach it. Idempotent. A
         * no-op on the in-memory and EMD backends, which have no change stream; waiters there
         * fall back to polling.
         */
        void StartExternalWatch();

        /**
         * @brief Deletes a claimed event, which is what "processed" means here.
         *
         * @param subscriber subscriber name the event was claimed under.
         * @param eventId ID from the claimed envelope.
         * @return true if an event was deleted.
         */
        bool AckEvent(const std::string &subscriber, const std::string &eventId);

        /**
         * @brief AckEvent() for many events in one statement.
         *
         * @param subscriber subscriber name the events were claimed under.
         * @param eventIds IDs from the claimed envelopes.
         * @return how many were deleted; an ID that is no longer there is not counted and is not
         * an error.
         */
        long AckEvents(const std::string &subscriber, const std::vector<std::string> &eventIds);

        /**
         * @brief Number of events waiting for a subscriber, claimed or not.
         *
         * @param subscriber subscriber name.
         * @return the count.
         */
        [[nodiscard]]
        long CountEvents(const std::string &subscriber) const;

        /**
         * @brief The prefix an external subscriber's name carries internally - see kExternalPrefix.
         */
        [[nodiscard]]
        static constexpr std::string_view kExternalPrefixValue() { return "client:"; }

        /**
         * @brief Does now the setup the first Subscribe/Publish would otherwise do.
         *
         * @par
         * The indexes are ensured lazily, on whichever call happens to be first. That call is a
         * client's, and it pays for the setup - which is the wrong moment when the client is an
         * application that has just started and is holding a request timeout open. Called once at
         * process start, this moves that cost to where nobody is waiting on it, and makes a
         * module's socket appearing mean rather more than it did.
         *
         * @par
         * Idempotent and cheap after the first call in a process (a std::call_once), and it
         * swallows a database that is not there - a module whose indexes could not be ensured
         * still starts, exactly as it did when the first request found out instead.
         */
        void Warm() { ensureIndexes(); }

    private:

        EventBus() = default;

        void ensureIndexes();

        void pruneStaleSubscriptions(const std::string &moduleType);

        /**
         * @brief One target's share of the backlog, as pollOnce() sees it.
         *
         * @par
         * A lane is everything waiting for one targetErn. Envelopes published before targetErn was
         * an envelope field have none at all, and those form a lane of their own: they sort before
         * every string, and a range over strings never reaches them.
         */
        struct LaneKey {
            bool missing = false;
            std::string targetErn;
            bool operator==(const LaneKey &) const = default;
        };

        /**
         * @brief Which events pollOnce() claims next: a share for every target that is waiting,
         * rather than the oldest kBatchSize overall.
         *
         * @par
         * Oldest-first across the whole module was a single line for every queue and topic at
         * once, so one target's burst delayed every other target by however long the burst took
         * to drain. Seen on 2026-12-05: 67,000 protokollierung-topic fan-outs arrived in eight
         * minutes, and six bucket notifications for an unrelated application waited nineteen
         * minutes behind them, with EQS healthy and draining at 7,200 a minute the whole time.
         *
         * @par
         * Now each target waiting gets a turn per pass, round robin, oldest first within the
         * target - which is the only order a consumer can observe, since every target is a
         * separate queue. A lone busy target still gets the whole batch, so the drain rate of a
         * single backlog is what it was.
         *
         * @return the _ids to claim, at most kBatchSize.
         */
        std::vector<bsoncxx::oid> selectBatch(const std::string &moduleType);

        /**
         * @brief One subscription as Publish() needs it: the filter already parsed, the mode
         * already decoded, no BSON left.
         */
        struct SubscriberRecord {
            std::string target;// moduleType, or "client:<name>" for an external subscriber
            bool external = false;
            boost::json::object filter;
            std::string accountId;
            DeliveryMode mode = DeliveryMode::Durable;
        };

        /**
         * @brief The subscribers of one event type, as of shortly ago.
         *
         * @par
         * Disabled by default (euclid.eventbus.subscription-cache-seconds = 0), because it was
         * not worth its cost when measured: publishing queries the subscription collection every
         * time, and at ~800 messages/second against a local database that query did not show up
         * next to the send itself. Enabling it trades immediacy for fewer queries - a change made
         * in this process still takes effect at once (the entry is dropped), but one made in
         * another process takes up to the configured lifetime to be seen, which for a client that
         * subscribes and immediately triggers an event means missing it.
         * @par
         * Handed out as a shared_ptr to an immutable list rather than as a reference into the
         * cache: another thread refreshing the same event type would otherwise replace the
         * vector a publisher is still walking.
         */
        [[nodiscard]]
        std::shared_ptr<const std::vector<SubscriberRecord>> subscribersOf(const std::string &eventType);

        void invalidateSubscribers(const std::string &eventType);

        void pushToSessions(const std::string &eventType, const boost::json::object &payload,
                            const std::set<std::string> &durableTargets, const std::set<std::string> &liveTargets);

        /**
         * @brief One pending "you have events" notice, and what it needs to be delivered.
         */
        struct PendingNotify {
            std::string subscriber;
            std::string eventType;
            std::string accountId;
            std::string region;
        };

        /**
         * @brief Sends a durable subscriber's notice now, or remembers it for the next flush.
         *
         * @par
         * A notice carries no payload - it says only that something is waiting - so collapsing a
         * thousand of them into one loses nothing at all, and a purge of a bucket with a durable
         * subscriber attached is exactly that thousand. The first is sent immediately, because a
         * client should hear about a single event without waiting for a timer; further ones for
         * the same subscriber and event type are held until the flush interval passes, which is
         * what turns a burst into one notice rather than one per event.
         */
        void notifySubscriber(const PendingNotify &pending);

        void flushNotifications();

        void watchLoop(const std::string &moduleType);

        static void reap();

        static void moveToDlq(const bsoncxx::document::view &doc, const std::string &reason);

        static constexpr auto SUBSCRIPTION_COLLECTION = "ees_subscriptions";
        static constexpr auto EVENT_COLLECTION = "ees_events";
        static constexpr auto DLQ_COLLECTION = "ees_events_dlq";
        /**
         * @brief Prefix an external subscriber's name carries in an event's targetModule.
         *
         * External subscribers share the module fan-out's key space rather than getting one of
         * their own: a subscription is still (targetModule, eventType), and no module can be
         * called "client:..." - which keeps publish, claim and reap one code path instead of two.
         */
        static constexpr auto kExternalPrefix = "client:";

        /**
         * @brief How long an unclaimed external event is kept before MongoDB expires it.
         *
         * A consumer that never comes back must not accumulate events forever. Module deliveries
         * carry no expiry field at all and are unaffected by the TTL index.
         */
        static constexpr auto kExternalRetentionSeconds = 7 * 24 * 3600;

        /**
         * @brief How long an undelivered module envelope is kept before the TTL index removes it.
         *
         * @par
         * A module envelope is removed when its target module claims and acks it, and for a long
         * time that was the *only* thing that removed one - external envelopes carried an
         * expiresAt and these did not, so a backlog a consumer could not drain stayed until
         * somebody deleted it by hand. That happened: an ESM purge published one delivery per
         * removed object faster than EQS could claim them, and the remainder sat in the collection
         * indefinitely.
         *
         * @par
         * Much longer than the external retention on purpose. A module that is merely behind must
         * be given room to catch up - this is a backstop against envelopes nobody will ever take,
         * not a delivery deadline.
         */
        static constexpr auto kModuleRetentionSeconds = 30 * 24 * 3600;

        static constexpr int kMaxAttempts = 5;
        // Claimed and settled in bulk - see pollOnce() - so a batch costs about five round trips
        // whatever its size, where it used to cost two per event. Ten was the right number when
        // each one was a separate find_one_and_update and a separate delete; it is far too small
        // now, and it was the ceiling on how fast a consumer could ever drain a backlog.
        static constexpr int kBatchSize = 200;
        static constexpr auto kVisibilityTimeout = std::chrono::seconds(30);
        static constexpr auto kWatchReconnectDelay = std::chrono::seconds(2);
        // "The $changeStream stage is only supported on replica sets or mongos" - see watchLoop(),
        // which stops watching rather than reconnecting when the server says this.
        static constexpr int kChangeStreamUnsupported = 40573;

        // How many range scans selectBatch() may spend finding the targets that are waiting. A
        // scan returns every lane with a short backlog at once, and only a lane with kBatchSize or
        // more waiting costs a scan of its own - so this is, in effect, how many *busy* targets one
        // pass looks at. Those beyond it are reached on later passes: see _laneCursors.
        static constexpr int kMaxLaneScans = 8;

        // Per module type, where the last pass stopped looking when it ran out of scans, so the
        // next one carries on from there instead of serving the same first eight busy targets for
        // ever. Absent means start at the beginning.
        std::mutex _laneMutex;
        std::unordered_map<std::string, LaneKey> _laneCursors;

        std::once_flag _indexesOnce;
        std::string _instanceId;

        std::mutex _cacheMutex;

        struct CacheEntry {
            std::chrono::steady_clock::time_point refreshedAt;
            std::shared_ptr<const std::vector<SubscriberRecord>> subscribers;
        };

        std::unordered_map<std::string, CacheEntry> _subscriberCache;

        // Bumped by every invalidateSubscribers(), so a lookup that read the subscription
        // collection before the change does not put what it read back afterwards.
        std::uint64_t _cacheGeneration = 0;

        std::mutex _notifyMutex;
        std::map<std::string, PendingNotify> _pendingNotifications;// keyed by subscriber + event type
        std::map<std::string, std::chrono::steady_clock::time_point> _lastNotifiedAt;
        std::once_flag _notifyFlushOnce;

        std::mutex _handlersMutex;
        std::unordered_map<std::string, std::function<bool(const EventEnvelope &)> > _handlers;// keyed by eventType

        // ReceiveEvents() waiters, keyed by targetModule ("client:<name>"). Looked at again every
        // 2 s without a wake-up while the change stream runs - a safety net for what an
        // insert-only stream cannot see, such as a lease running out - and every 250 ms, the old
        // poll rate, while it does not.
        ChangeWaiters _receiveWaiters{"EventBus external receive", std::chrono::seconds(2), std::chrono::milliseconds(250)};
    };

}// namespace Euclid::Database