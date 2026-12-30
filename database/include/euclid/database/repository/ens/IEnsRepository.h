// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//
// Created by vogje01 on 5/24/26.
//

#pragma once

// C++ includes
#include <chrono>
#include <map>
#include <optional>
#include <string>
#include <vector>

// Euclid includes
#include <euclid/database/entity/com/Variant.h>
#include <euclid/database/entity/ens/Email.h>
#include <euclid/database/entity/ens/Message.h>
#include <euclid/database/entity/ens/Subscription.h>
#include <euclid/database/entity/ens/Topic.h>
#include <euclid/database/MatchType.h>

namespace Euclid::Database {

    /**
     * @brief Interface for ENS repository operations.
     *
     * Provides an abstraction for storing, retrieving, and managing
     * ENS-related data.
     *
     * @author jensvogt47\@gmail.com
     */
    class IEnsRepository {

    public:

        /**
         * @brief Virtual destructor for the IEnsRepository interface.
         *
         * Ensures derived classes' destructor is invoked correctly
         * during object destruction to release resources.
         */
        virtual ~IEnsRepository() = default;

        /**
         * @brief Inserts a new topic or updates an existing one in the repository.
         *
         * If a module with the same identifier already exists, its data will be updated
         * with the provided queue information. Otherwise, a new queue will be added
         * to the repository.
         *
         * @param topic The topic to be inserted or updated in the repository.
         */
        virtual Entity::ENS::Topic upsertTopic(Entity::ENS::Topic &topic) = 0;

        /**
         * @brief Creates (or, for a matching existing sourceErn/type/targetErn, refreshes) a
         * subscription that fans out messages published to sourceErn to targetErn. The status
         * and the filter are only taken when it is created; an existing subscription keeps its own.
         *
         * @param subscription the subscription to be inserted or updated in the repository.
         */
        virtual Entity::ENS::Subscription upsertSubscription(Entity::ENS::Subscription &subscription) = 0;

        /**
         * @brief Lists every subscription fanning out from a topic.
         *
         * @param sourceErn ERN of the topic whose subscriptions are listed.
         * @return the topic's subscriptions; empty if it has none.
         */
        [[nodiscard]]
        virtual std::vector<Entity::ENS::Subscription> listSubscriptionsBySourceErn(const std::string &sourceErn) const = 0;

        /**
         * @brief listSubscriptionsBySourceErn() for the path that runs once per published message,
         * answered from a short-lived cache. Only for fanning a message out; anything that shows or
         * edits subscriptions reads the uncached one. The default is the uncached read.
         */
        [[nodiscard]]
        virtual std::vector<Entity::ENS::Subscription> listSubscriptionsBySourceErnCached(const std::string &sourceErn) const {
            return listSubscriptionsBySourceErn(sourceErn);
        }

        /**
         * @brief Switches a subscription's delivery on or off.
         *
         * @param ern subscription ERN
         * @param status Entity::ENS::kSubscriptionActive or kSubscriptionInactive
         * @return the subscription as it is afterwards, or nothing when there is none by that ERN.
         */
        virtual std::optional<Entity::ENS::Subscription> setSubscriptionStatus(const std::string &ern, const std::string &status) = 0;

        /**
         * @brief Replaces a subscription's filter.
         *
         * @param ern subscription ERN
         * @param filter see Entity::ENS::Subscription::filter; empty removes it. Not checked here.
         * @return the subscription as it is afterwards, or nothing when there is none by that ERN.
         */
        virtual std::optional<Entity::ENS::Subscription> setSubscriptionFilter(const std::string &ern, const std::map<std::string, std::string> &filter) = 0;

        /**
         * @brief Points every subscription delivering to one target at another - a bucket's new ERN
         * after a rename.
         *
         * @return how many were changed.
         */
        virtual long repointSubscriptionTargets(const std::string &oldTargetErn, const std::string &newTargetErn) = 0;

        /**
         * @brief Deletes a subscription by its ERN. Deleting an ERN with no matching subscription
         * is not an error.
         *
         * @param ern subscription ERN
         */
        virtual void deleteSubscriptionByErn(const std::string &ern) = 0;

        /**
         * @brief Removes the specified element or elements from the collection or data structure.
         *
         * @param name The name of the queue to be removed.
         */
        // virtual void removeQueueByName(const std::string &name) = 0;

        /**
         * @brief Removes the specified element or elements from the collection or data structure by ERN.
         *
         * @param ern The Euclid resource name (ERN) of the topic to be removed.
         */
        virtual void deleteTopicByErn(const std::string &ern) = 0;

        /**
         * @brief Searches for a topic by its name within the account and namespace that owns it.
         *
         * @par
         * A topic name is unique only within (accountId, nameSpace) - the same three fields the
         * unique index is built on - so all three are needed to name one topic.
         *
         * @param accountId account the topic belongs to.
         * @param nameSpace namespace within accountId the topic belongs to; empty means the
         * account's unscoped topics, not "any namespace".
         * @param name The name of the topic to search for.
         * @return The topic matching the given name, or an empty optional if no match is found.
         */
        [[nodiscard]]
        virtual std::optional<Entity::ENS::Topic> findTopicByName(const std::string &accountId, const std::string &nameSpace, const std::string &name) const = 0;

        /**
         * @brief Locates a queue in the repository by its unique identifier.
         *
         * Searches for a queue matching the specified identifier and returns it
         * if found. If no matching module exists, an empty optional is returned.
         *
         * @param oid The unique identifier of the queue to search for.
         * @return An optional containing the found queue, or an empty optional
         *         if no module with the given identifier exists.
         */
        // [[nodiscard]]
        // virtual std::optional<Entity::EQS::Queue> findQueueById(const std::string &oid) const = 0;

        /**
         * @brief Searches for a topic by its ERN.
         *
         * @param ern The Euclid resource name (ERN) of the topic to search for.
         * @return The item matching the given ERN, or an empty optional if no match is found.
         */
        [[nodiscard]]
        virtual std::optional<Entity::ENS::Topic> findTopicByErn(const std::string &ern) const = 0;

        /**
         * @brief Finds and retrieves all available entities or objects.
         *
         * @param accountId only queues belonging to this account are returned
         * @param namespaceName only queues in this namespace are returned; empty means don't filter by namespace
         * @param prefix only queues whose name starts with this prefix are returned; empty matches all queues
         * @param pageSize maximum number of queues to return; 0 or less means no limit
         * @param pageIndex zero-based page index, applied when pageSize is set
         * @param sortColumn field to sort by (e.g. "name", "arn"); empty means unsorted
         * @param sortDirection "asc" or "desc"; anything else is treated as "desc"
         * @param matchType how prefix is matched against the name; see MatchType
         * @return A collection containing all entities or objects found.
         */
        [[nodiscard]]
        virtual std::vector<Entity::ENS::Topic> listTopics(const std::string &accountId, const std::string &namespaceName, const std::string &prefix, long pageSize, long pageIndex, const std::string &sortColumn, const std::string &sortDirection = "asc", MatchType matchType = MatchType::Prefix) const = 0;

        /**
         * @brief Checks if a topic with the specified name exists in the given account and
         * namespace.
         *
         * @param accountId account the topic would belong to.
         * @param nameSpace namespace within accountId; empty means the account's unscoped topics.
         * @param name The name of the topic to check for existence.
         * @return True if a topic with the given name exists there, otherwise false.
         */
        [[nodiscard]]
        virtual bool topicExists(const std::string &accountId, const std::string &nameSpace, const std::string &name) const = 0;

        /**
         * @brief Retrieves the total count of topics in the repository.
         *
         * @param accountId only topics belonging to this account are counted
         * @param namespaceName only topics in this namespace are counted; empty means don't filter by namespace
         * @param prefix only topics whose name starts with this prefix are counted; empty means don't filter by name
         * @param matchType how prefix is matched against the name; see MatchType
         * @return The total number of topics as a long integer.
         */
        [[nodiscard]]
        virtual long countTopics(const std::string &accountId, const std::string &namespaceName, const std::string &prefix = "", MatchType matchType = MatchType::Prefix) const = 0;

        /**
         * @brief Removes all entries from the queue repository, leaving it in an empty state.
         *
         * This method is intended to clear all stored data, and the repository will contain no entities after its execution.
         *
         * This is a pure virtual function and must be implemented by derived classes.
         */
        // virtual void clearQueues() = 0;

        /**
         * @brief Inserts a new message or updates an existing one in the repository.
         *
         * If a message with the same identifier already exists, its data will be updated
         * with the provided message information. Otherwise, a new message will be added
         * to the repository.
         *
         * @param message The message to be inserted or updated in the repository.
         */
        virtual void upsertMessage(const Entity::ENS::Message &message) = 0;

        /**
         * @brief Replaces a message's body, keeping everything the body decides in step with it.
         *
         * @par
         * The body, @ref Entity::ENS::Message::size and @ref Entity::ENS::Message::contentType move
         * together: the size is what the topic's stored byte total is made of, and the content type
         * was derived from the body when the message was published. Writing the body alone through
         * @ref upsertMessage would leave a message reporting the length of what it used to hold, and
         * a topic counting it.
         *
         * @par
         * What this reaches is the copy ENS still holds - what list-messages and get-message answer
         * with, and what resend-messages would send. A topic fans a message out to its subscribers
         * when it is published, so the copies that already left are past changing. That is the whole
         * difference between this and correcting something before it is sent, and it is why this is
         * worth being explicit about rather than leaving a caller to assume either.
         *
         * @param messageId message to rewrite.
         * @param body the new body, which may be empty.
         * @return the message as stored afterwards, or nothing if no message has that ID.
         */
        virtual std::optional<Entity::ENS::Message> updateMessageBody(const std::string &messageId, const std::string &body) = 0;

        /**
         * @brief Publish a message to a topic.
         *
         * Builds a new message entity for the topic identified by its ERN, assigns it
         * a message ID, persists it in the repository, and returns the persisted entity.
         *
         * @param messageId message ID
         * @param ern ERN of the message
         * @param topicErn ERN of the topic the message is sent to.
         * @param body message body.
         * @param attributes message attributes.
         * @param priority priority the publisher asked for, empty if it asked for none.
         * @param systemAttributes euclid's own attributes, stored so that a held or resent message
         * is delivered with the envelope it arrived with.
         * @param bucketPriority priority of the bucket the message is a notification from, if any.
         * @return the newly created message entity.
         */
        virtual Entity::ENS::Message publishMessage(const std::string &messageId, const std::string &ern, const std::string &topicErn, const std::string &body, const std::map<std::string, Entity::COM::Variant> &attributes, const std::string &priority = "MEDIUM", const std::map<std::string, Entity::COM::Variant> &systemAttributes = {}, const std::string &bucketPriority = {}) = 0;

        /**
         * @brief The messages stored while a topic was stopped, oldest first.
         *
         * @par
         * What start-topic delivers. Oldest first because that is the order they were published
         * in, and a subscriber catching up on an evening's traffic should see it in the order it
         * happened.
         *
         * @param topicErn topic whose held messages to read.
         * @param limit most to return; a start reads them in pages rather than all at once, so a
         * topic that collected a fortnight of traffic does not have to fit in memory.
         * @return the held messages.
         */
        [[nodiscard]]
        virtual std::vector<Entity::ENS::Message> listHeldMessages(const std::string &topicErn, long limit) const = 0;

        /**
         * @brief How many messages a topic is holding.
         *
         * @param topicErn topic to count for.
         * @return the number held.
         */
        [[nodiscard]]
        virtual long countHeldMessages(const std::string &topicErn) const = 0;

        /**
         * @brief Marks one held message as delivered.
         *
         * @param messageId the message.
         */
        virtual void markMessageDelivered(const std::string &messageId) = 0;

        /**
         * @brief Deletes one message that has been handed to every subscription of its topic, and
         * takes it off the topic's counters - for a topic set to delete after delivery.
         *
         * @par
         * The counters move only when the delete removed something, so a message already gone -
         * expired, purged, deleted by another instance - is not subtracted twice.
         *
         * @param topicErn the message's topic, whose counters it was counted in.
         * @param messageId the message.
         * @param size the message's size, as it was added to the topic's.
         * @return whether a message was deleted.
         */
        virtual bool deleteDeliveredMessage(const std::string &topicErn, const std::string &messageId, long size) = 0;

        /**
         * @brief Adds to a topic's lifetime count of messages published into it.
         *
         * @par
         * The counterpart of recordResend(), and for a long time the half that was missing: the
         * field existed, every layer carried it and the RUI had a column for it, but nothing ever
         * incremented it - so it read 0 on every topic in the installation while the resend beside
         * it climbed into the millions, which reads as though the two had been swapped.
         *
         * @par
         * A targeted increment for the same reason as recordResend(): a resend arriving at the
         * same moment touches the same document, and a read-modify-write would drop one of them.
         *
         * @param topicErn topic to count against.
         * @param count how many were published.
         */
        virtual void recordSend(const std::string &topicErn, long count) = 0;

        /**
         * @brief Adds to a topic's count of messages delivered a second time round.
         *
         * @par
         * A targeted increment rather than a write of the whole topic, because a publish arriving
         * at the same moment increments the same document - and a read-modify-write would drop
         * whichever of the two finished first.
         *
         * @param topicErn topic to count against.
         * @param count how many were delivered.
         */
        virtual void recordResend(const std::string &topicErn, long count) = 0;

        /**
         * @brief Deletes ENS topic messages from the repository.
         *
         * @param topicErn The topic ERN of the messages to delete.
         */
        // virtual void deleteMessages(const std::string &topicErn) = 0;

        /**
         * @brief Deletes all messages of a topic, and resets its counters - what it holds, and its
         * send and resend totals - to zero.
         *
         * @param topicErn The Euclid resource name (ERN) of the topic whose messages are to be purged.
         */
        virtual void purgeTopic(const std::string &topicErn) = 0;

        /**
         * @brief Deletes all messages of every topics in a region/account/nameSpace, and resets
         * each topic's counters, its send and resend totals included, to zero.
         *
         * @param region region of the topics to purge.
         * @param accountId account ID of the topics to purge.
         * @param nameSpace name space of the topics to purge.
         */
        virtual void purgeAllTopics(const std::string &region, const std::string &accountId, const std::string &nameSpace) = 0;

        /**
         * @brief Searches for a message by its name.
         *
         * @param name The name of the message to search for.
         * @return The item matching the given name, or nullptr if no match is found.
         */
        // [[nodiscard]]
        // virtual std::optional<Entity::EQS::Message> findMessageByName(const std::string &name) const = 0;

        /**
         * @brief Locates a message in the repository by its message ID.
         *
         * Searches for a message matching the specified identifier and returns it
         * if found. If no matching module exists, an empty optional is returned.
         *
         * @param messageId The message ID of the message to search for.
         * @return An optional containing the found message, or an empty optional
         *         if no module with the given identifier exists.
         */
        [[nodiscard]]
        virtual std::optional<Entity::ENS::Message> findMessageById(const std::string &messageId) const = 0;

        /**
         * @brief Finds and retrieves all available entities or objects.
         *
         * @return A collection containing all entities or objects found.
         */
        // [[nodiscard]]
        // virtual std::vector<Entity::EQS::Message> findAllMessages() const = 0;

        /**
         * @brief Lists the messages of a topic, without receiving them (i.e. without changing
         * their status or visibility), paginated and sorted.
         *
         * @param topicErn ERN of the topic whose messages are listed.
         * @param pageSize maximum number of messages to return, or <= 0 for no limit.
         * @param pageIndex zero-based page index, combined with pageSize to compute the offset.
         * @param sortColumn message field to sort ascending by, e.g. "created", "size",
         * "messageId"; unrecognized/empty leaves the order unspecified.
         * @param sortDirection "asc" or "desc"; anything else is treated as "desc"
         * @return the requested page of messages.
         */
        [[nodiscard]]
        virtual std::vector<Entity::ENS::Message> listMessages(const std::string &topicErn, long pageSize, long pageIndex, const std::string &sortColumn, const std::string &sortDirection = "asc") const = 0;

        /**
         * @brief One page of a topic's messages in publish order, starting after a known one.
         *
         * @par
         * What a whole-topic pass uses instead of listMessages(). Paging by index makes the
         * database re-walk everything before the page it wants, so walking a topic end to end
         * costs the square of its size - measured on a topic of 2.6 million messages at 2.5s for
         * an early page and 7.3s two million in, which is hours of paging for one resend. Starting
         * after the last message of the previous page is one index seek, whatever the depth.
         *
         * @par
         * Ordered by `_id`, not by a timestamp. Message::toDocument() writes no `created` field -
         * no message ever stored has one - so ordering by it orders by nothing, which is what the
         * old page-by-index walk was quietly doing. An ObjectId leads with its creation second, so
         * ascending `_id` is insertion order, and for a topic that is publish order.
         *
         * @param topicErn the topic.
         * @param pageSize how many to return.
         * @param afterOid the oid of the last message of the previous page; empty starts at the
         *        beginning.
         * @return the next page, empty at the end.
         */
        virtual std::vector<Entity::ENS::Message> listMessagesAfter(const std::string &topicErn, long pageSize,
                                                                    const std::string &afterOid) const = 0;

        /**
         * @brief Checks if a message with the specified name exists in the repository.
         *
         * @param name The name of the message to check for existence.
         * @return True if a message with the given name exists, otherwise false.
         */
        // [[nodiscard]]
        // virtual bool messageExists(const std::string &name) const = 0;

        /**
         * @brief Retrieves the total count of messages in the repository.
         *
         * @return The total number of messages as a long integer.
         */
        [[nodiscard]]
        virtual long countMessages() const = 0;

        /**
         * @brief Retrieves the total count of messages of a topic.
         *
         * @param topicErn The Euclid resource name (ERN) of the topic whose messages are to be counted.
         * @return The total number of messages of the topic as a long integer.
         */
        [[nodiscard]]
        virtual long countMessages(const std::string &topicErn) const = 0;

        /**
         * @brief Removes all entries from the message repository, leaving it in an empty state.
         *
         * This method is intended to clear all stored data, and the repository will contain no entities after its execution.
         *
         * This is a pure virtual function and must be implemented by derived classes.
         */
        // virtual void clearMessages() = 0;

        /**
         * @brief Makes messages available again once their visibility timeout or delay has elapsed.
         *
         * A message that was handed out by receiveMessages() is in status "INVISIBLE" so other
         * receivers don't get it too. If the receiver never deletes it (e.g. it crashed before
         * acknowledging it), the message must become receivable again once its visibilityTimeout
         * has passed since it was claimed. Likewise, a message sent to a queue with delay > 0 is
         * in status "DELAYED" and must become receivable once its delayUntil has passed.
         * Called periodically by a background task.
         *
         * @return number of messages that were reset to status "AVAILABLE"
         */
        // virtual long resetExpiredMessages() = 0;

        /**
         * @brief Recounts every topic's messages and stores the result on the topics.
         *
         * @par
         * The counters a topic reports - the message total and the byte total - are measured
         * periodically rather than maintained per message, for the same reasons as EQS's
         * recountQueues(): incrementing them on every publish made every publisher of a topic
         * serialise on one row, and a process that died between writing a message and counting it
         * left the counters permanently wrong with nothing able to correct them. They are
         * approximate in the useful sense - right as of the last pass, self-correcting on the next.
         *
         * @par
         * Only "available" and "size" are recomputed. "send" and "resend" are totals since the
         * topic was created or last purged, and deriving those from the messages still stored would
         * make them fall every time retention removed one.
         *
         * @par
         * Called by EMO, which runs as a single instance and already owns the installation's
         * periodic measurement. Deliberately not called by the notification module itself: that
         * runs many instances, and each would repeat the same scan.
         */
        virtual void recountTopics() = 0;

        // ── Email outbox ─────────────────────────────────────────────────────
        //
        // What EMAIL subscriptions deliver into - see Entity::ENS::Email for why this is not the
        // EventBus an SQS subscription goes through.

        /**
         * @brief Queues emails to be sent, in one write.
         *
         * @param emails new emails; each needs its emailId, status and nextAttemptAt set.
         */
        virtual void insertEmails(const std::vector<Entity::ENS::Email> &emails) = 0;

        /**
         * @brief Claims the email that has waited longest of those due, for this caller alone.
         *
         * @par
         * Due means pending with its nextAttemptAt passed, or sending with its claim run out - an
         * instance that died mid-send. The claim sets it SENDING until now + lease and counts the
         * attempt, in one atomic update, so two instances never send the same email at once.
         *
         * @param lease how long the claim lasts; longer than a send can take.
         * @return the claimed email as it is after the claim, or nothing when none is due.
         */
        virtual std::optional<Entity::ENS::Email> claimNextEmail(std::chrono::seconds lease) = 0;

        /**
         * @brief Deletes a sent email.
         */
        virtual void deleteEmail(const std::string &emailId) = 0;

        /**
         * @brief Puts a claimed email back to be tried again at nextAttemptAt.
         */
        virtual void rescheduleEmail(const std::string &emailId, std::chrono::system_clock::time_point nextAttemptAt, const std::string &error) = 0;

        /**
         * @brief Gives up on an email, keeping it until expireAt.
         */
        virtual void failEmail(const std::string &emailId, const std::string &error, std::chrono::system_clock::time_point expireAt) = 0;

        /**
         * @brief Emails in a status, all of them when status is empty, newest first.
         *
         * @param topicErn only this topic's, or every topic's when empty.
         */
        virtual std::vector<Entity::ENS::Email> listEmails(const std::string &topicErn, const std::string &status, long limit) const = 0;
    };

}// namespace Euclid::Database