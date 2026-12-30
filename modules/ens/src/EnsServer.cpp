// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// C++ includes
#include <algorithm>
#include <cctype>
#include <chrono>
#include <thread>

// Euclid includes
#include <BucketDelivery.h>
#include <EnsEmail.h>
#include <EnsServer.h>
#include <SubscriptionFilter.h>

#include <euclid/database/entity/eap/InfrastructureApply.h>
#include <euclid/database/PeriodicClaim.h>
#include <euclid/database/BackgroundWork.h>

#include "euclid/core/HttpUtils.h"

namespace Euclid::ENS {

    namespace beast = boost::beast;
    namespace http = beast::http;

    // ── Helpers ──────────────────────────────────────────────────────────────

    namespace {
        // Looks up the caller identity resolved by EnsServer::Authenticate(), by user ID.
        // Distinguishing an expired token lets handlers return a more specific error than a plain 401.
        struct AuthResult {
            std::optional<Database::Entity::EAM::User> user;
            bool tokenExpired{false};
            std::string denialReason;
            // The subject verified but names nobody this installation knows - distinct from a
            // credential that did not verify, which is what unauthorized() would otherwise report.
            bool unknownSubject{false};
        };

        // Timer/counter names shared by every handler below - one series per action, labeled
        // "method"=<action>, e.g. name="queues-service-time" labelName="method" labelValue="send-message".
        constexpr auto kServiceTimer = "ens-service-time";
        constexpr auto kServiceCounter = "ens-service-count";

        // Message and byte volume per topic, the counterpart of EQS's per-queue counters and read
        // the same way round: "sent" is what was published into a topic, "received" is what came
        // back out of it - here that means what was handed to its subscriptions, since a topic has
        // no consumers of its own to pull from it. One publish to three subscriptions therefore
        // counts once as sent and three times as received, which is exactly the fan-out factor.
        //
        // Labelled by ERN rather than by topic name, for the same reason EQS labels by queue ERN:
        // it is what these call sites already hold, and it stays unique across accounts and
        // namespaces.
        constexpr auto kTopicLabel = "topic";
        constexpr auto kMessagesSent = "ens-messages-sent";
        constexpr auto kMessagesReceived = "ens-messages-received";
        constexpr auto kBytesSent = "ens-bytes-sent";
        constexpr auto kBytesReceived = "ens-bytes-received";

        // One event carrying its own count rather than one signal per message: sigMetricCounter
        // sums amounts into the same rate metric sigMetricRate counts occurrences in.
        void recordMessages(const char *messageMetric, const char *byteMetric, const std::string &topicErn, const long messages, const long bytes) {
            if (messages <= 0) return;
            auto &bus = Core::Monitoring::MetricEventBus::instance();
            bus.sigMetricCounter(messageMetric, kTopicLabel, topicErn, static_cast<double>(messages));
            if (bytes > 0) bus.sigMetricCounter(byteMetric, kTopicLabel, topicErn, static_cast<double>(bytes));
        }
    }// namespace

    static AuthResult authenticate(const request<string_body> &req) {
        const auto auth = EnsServer::Authenticate(req);
        if (!auth.subject.has_value()) {
            return {.user = std::nullopt, .tokenExpired = auth.tokenExpired, .denialReason = auth.denialReason};
        }

        // Resolved rather than looked up by user ID: kSystemPrincipal is a constant and not a row,
        // so a lookup finds nothing for euclid's own inter-module traffic - which the gate has
        // already allowed by the time this runs. See Database::ResolveCaller.
        auto user = Database::ResolveCaller(*auth.subject, req);
        const auto unknown = !user.has_value();
        return {.user = std::move(user), .unknownSubject = unknown};
    }

    static response<string_body> unauthorized(const request<string_body> &req, const AuthResult &auth) {
        return EnsServer::Unauthorized(req, {.subject = std::nullopt, .tokenExpired = auth.tokenExpired, .denialReason = auth.denialReason, .unknownSubject = auth.unknownSubject});
    }

    // ── Action handlers ──────────────────────────────────────────────────────
    // Each handler parses whatever fields it needs out of the JSON request body.
    // Return a fully formed HTTP response.

    static response<string_body> handleCreateTopic(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "create-topic");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EnsServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ENS::CreateTopicRequest>(jv);
        const auto ns = std::string(req["x-euclid-namespace"]);

        Database::Entity::ENS::Topic topic;
        topic.accountId = auth.user->accountId;
        topic.nameSpace = ns;
        topic.name = request.name;
        topic.ern = Core::createEnsTopicErn(auth.user->accountId, ns, request.name);
        topic.maxMessageLength = request.maxMessageLength;
        topic.region = auth.user->region;
        topic.owner = auth.user->userId;

        const auto saved = Database::RepositoryFactory::instance().ensRepository()->upsertTopic(topic);

        Dto::ENS::CreateTopicResponse response;
        response.name = saved.name;
        response.ern = saved.ern;
        return EnsServer::JsonResponse(req, status::ok, response.toJson());
    }

    static response<string_body> handleDeleteTopic(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "delete-topic");

        if (const auto auth = authenticate(req); !auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EnsServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ENS::DeleteTopicRequest>(jv);
        log_info << "ENS DeleteTopic, ern: " << request.ern;

        Database::RepositoryFactory::instance().ensRepository()->deleteTopicByErn(request.ern);

        return EnsServer::JsonResponse(req, status::ok);
    }


    static response<string_body> handleGetTopicErn(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "get-topic-ern");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EnsServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ENS::GetTopicErnRequest>(jv);
        log_info << "ENS GetTopicErn, name: " << request.name;

        // Resolved against the caller's own account and namespace, the same pair create-topic
        // built the ERN from - a bare name means "my topic of that name", and cannot reach into
        // another account's or another namespace's topic of the same name.
        const auto ns = std::string(req["x-euclid-namespace"]);
        const std::optional<Database::Entity::ENS::Topic> topic = Database::RepositoryFactory::instance().ensRepository()->findTopicByName(auth.user->accountId, ns, request.name);
        log_debug << "Got ENS topic ern, name: " << request.name << ", ern: " << (topic.has_value() ? topic->ern : "(none)");

        if (!topic.has_value()) {
            return EnsServer::ErrorResponse(req, status::not_found, "Topic not found, name: " + request.name);
        }

        Dto::ENS::GetTopicErnResponse response;
        response.name = topic->name;
        response.ern = topic->ern;

        return EnsServer::JsonResponse(req, status::ok, response.toJson());
    }

    static response<string_body> handleGetTopic(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "get-topic");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EnsServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ENS::GetTopicRequest>(jv);
        if (request.ern.empty() && request.name.empty()) {
            return EnsServer::ErrorResponse(req, status::bad_request, "Either ern or name is required");
        }

        // A name is resolved against the caller's own account and namespace, the pair create-topic
        // built the ERN from, so it means "my topic of that name"; an ERN names one topic in the
        // installation and is taken as given.
        const auto ns = std::string(req["x-euclid-namespace"]);
        const auto repo = Database::RepositoryFactory::instance().ensRepository();
        const auto topic = request.ern.empty()
                                   ? repo->findTopicByName(auth.user->accountId, ns, request.name)
                                   : repo->findTopicByErn(request.ern);

        if (!topic.has_value()) {
            return EnsServer::ErrorResponse(req, status::not_found,
                                            request.ern.empty() ? "Topic not found, name: " + request.name
                                                                : "Topic not found, ern: " + request.ern);
        }

        log_debug << "ENS get topic, ern: " << topic->ern;

        Dto::ENS::GetTopicResponse response;
        response.topic = Dto::ENS::EnsMapper::toDto(*topic);

        return EnsServer::JsonResponse(req, status::ok, response.toJson());
    }

    static response<string_body> handleGetMessage(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "get-message");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EnsServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ENS::GetMessageRequest>(jv);
        if (request.messageId.empty()) {
            return EnsServer::ErrorResponse(req, status::bad_request, "messageId is required");
        }

        const auto message = Database::RepositoryFactory::instance().ensRepository()->findMessageById(request.messageId);
        if (!message.has_value()) {
            return EnsServer::ErrorResponse(req, status::not_found, "Message not found, messageId: " + request.messageId);
        }

        log_debug << "ENS get message, messageId: " << request.messageId;

        Dto::ENS::GetMessageResponse response;
        response.message = Dto::ENS::EnsMapper::toDto(*message);

        return EnsServer::JsonResponse(req, status::ok, response.toJson());
    }

    static response<string_body> handleListTopics(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "list-topics");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EnsServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ENS::ListTopicsRequest>(jv);

        Database::MatchType matchType{};
        if (const auto error = Database::ParseMatch(request.prefix, request.matchType, matchType)) {
            return EnsServer::ErrorResponse(req, status::bad_request, *error);
        }
        log_info << "ENS ListTopics" << (!request.prefix.empty() ? ", prefix: " + request.prefix : "");

        const auto ns = std::string(req["x-euclid-namespace"]);
        const auto repo = Database::RepositoryFactory::instance().ensRepository();
        const std::vector<Database::Entity::ENS::Topic> topics = repo->listTopics(auth.user->accountId, ns, request.prefix, request.pageSize, request.pageIndex, request.sortColumn, request.sortDirection, matchType);
        log_info << "ENS ListTopics count, count: " << topics.size();

        Dto::ENS::ListTopicsResponse response;
        response.topics = Dto::ENS::EnsMapper::toDto(topics);
        response.total = repo->countTopics(auth.user->accountId, ns, request.prefix, matchType);

        return EnsServer::JsonResponse(req, status::ok, response.toJson());
    }

    static response<string_body> handleListMessages(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "list-messages");

        if (const auto auth = authenticate(req); !auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EnsServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ENS::ListMessagesRequest>(jv);
        log_debug << "ENS ListMessages, topicErn: " << request.topicErn;

        const auto repo = Database::RepositoryFactory::instance().ensRepository();
        const std::vector<Database::Entity::ENS::Message> messages = repo->listMessages(request.topicErn, request.pageSize, request.pageIndex, request.sortColumn, request.sortDirection);
        log_info << "Got message list, count: " << messages.size();

        Dto::ENS::ListMessagesResponse response;
        response.messages = Dto::ENS::EnsMapper::toDto(messages);
        response.total = repo->countMessages(request.topicErn);

        return EnsServer::JsonResponse(req, status::ok, response.toJson());
    }

    // Creates a message on topicErn and fans it out to every subscription of that topic. An SQS
    // subscription gets one EventBus event, so an eqs instance (any one of them, via the claim
    // mechanism) creates the corresponding queue message; an ESM subscription gets one the same way,
    // from which an esm instance creates an object in the bucket; an EMAIL subscription gets one row in
    // the email outbox, which SendDueEmails() works through. An inactive subscription, or one
    // whose filter the message does not match, gets nothing, now or later. Says how many deliveries
    // that was.
    //
    // The only place a topic message becomes a queue message. Shared by a publish and by a start,
    // so a message delivered late is delivered exactly as it would have been at the time - same
    // payload, same attributes, same priority.
    static long deliverToSubscriptions(const std::string &topicErn, const Database::Entity::ENS::Message &message,
                                       const boost::json::object &attributesJson, const boost::json::object &systemAttributes,
                                       const std::string &priority, const std::string &bucketPriority = {}) {

        const auto repo = Database::RepositoryFactory::instance().ensRepository();
        const auto &messageId = message.messageId;
        const auto &body = message.body;

        const auto subscriptions = repo->listSubscriptionsBySourceErnCached(topicErn);

        // Queued before the queues are delivered to, in one write, so that the email outbox costs
        // a topic with no EMAIL subscription nothing but this loop over its subscriptions.
        long delivered = QueueEmails(subscriptions, topicErn, messageId, body, attributesJson);

        for (const auto &subscription: subscriptions) {
            if (subscription.type != kBucketSubscriptionType || !WantsMessage(subscription, attributesJson)) continue;

            const auto stamped = StampTopic(topicErn, systemAttributes);
            if (!stamped.has_value()) {
                log_debug << "ENS message not stored, it has been through this topic before, topicErn: " << topicErn << ", messageId: " << messageId
                          << ", bucketErn: " << subscription.targetErn;
                continue;
            }
            const boost::json::value payload = boost::json::object{
                    {"body", body},
                    {"attributes", attributesJson},
                    {"systemAttributes", *stamped},
                    {"key", BucketObjectKey(topicErn, message)},
                    {"owner", subscription.owner},
                    {"subscriptionErn", subscription.ern},
            };
            // An event type of its own: "ens.message.published" is delivered to EQS as well, which
            // would look for a queue by the bucket's ERN.
            Database::EventBus::instance().Publish("ens.bucket.delivery", payload, "ens",
                                                   {.targetErn = subscription.targetErn,
                                                    .sourceErn = topicErn,
                                                    .messageId = messageId});
            ++delivered;
        }

        for (const auto &subscription: subscriptions) {
            if (subscription.type != "SQS" || !WantsMessage(subscription, attributesJson)) continue;
            boost::json::object payloadObject{
                    {"body", body},
                    {"attributes", attributesJson},
                    // Carried straight through: a topic in the middle of a chain must not be where
                    // the envelope stops, or a correlation id identifies only the hops before it.
                    {"systemAttributes", systemAttributes},
            };

            // Only when somebody asked for one. It outranks everything else EqsServer weighs, so a
            // made-up MEDIUM here would bury the priority of the object or the bucket the message
            // came from.
            if (!priority.empty()) payloadObject["priority"] = priority;

            // Forwarded rather than folded into the priority above, so that a bucket's default keeps
            // its rank across the hop. It is weaker than the object's own priority, and "priority"
            // here is the strongest thing EqsServer weighs - putting a bucket default in it would
            // make the same bucket outrank an object through a topic and lose to it through a queue.
            if (!bucketPriority.empty()) payloadObject["bucketPriority"] = bucketPriority;
            const boost::json::value payload = payloadObject;
            Database::EventBus::instance().Publish("ens.message.published", payload, "ens",
                                                   {.targetErn = subscription.targetErn,
                                                    .sourceErn = topicErn,
                                                    .messageId = messageId});
            ++delivered;
        }
        return delivered;
    }

    // Shared by handlePublishMessage (a direct client publish) and
    // handleObjectPublishedNotification (an ESM object-created notification arriving via an
    // SNS-type ESM subscription), so a topic behaves the same regardless of who published to it.
    //
    // The priority is the publisher's and belongs to the queue messages this fans out to, not to
    // the topic message: a topic is not consumed from, so there is nothing for a priority to mean
    // on it. Empty for a caller that has none to pass on - an ESM object notification is not caused
    // by a message and so inherits nothing - and then left out of the delivery altogether.
    static Database::Entity::ENS::Message publishToTopic(const std::string &topicErn, const std::string &body,
                                                         const std::map<std::string, Dto::COM::Variant> &attributes,
                                                         const std::string &accountId,
                                                         const std::string &priority = {},
                                                         const boost::json::object &systemAttributes = {},
                                                         const std::string &bucketPriority = {},
                                                         const bool deleteAfterDelivery = false) {

        const std::string messageId = Core::UuidUtils::CreateRandomUuid();
        const std::string ern = Core::createEnsMessageErn(accountId, messageId);
        std::map<std::string, Database::Entity::COM::Variant> entityAttributes;
        for (const auto &[key, variant]: attributes) {
            entityAttributes[key] = Dto::ENS::EnsMapper::toEntity(variant);
        }

        // Stored with the message, because a held or resent one is delivered from what is stored.
        // One at a time, as EQS reads them: one that cannot be read must not cost the message.
        std::map<std::string, Database::Entity::COM::Variant> entitySystemAttributes;
        for (const auto &attribute: systemAttributes) {
            try {
                entitySystemAttributes[attribute.key()] = Dto::ENS::EnsMapper::toEntity(boost::json::value_to<Dto::COM::Variant>(attribute.value()));
            } catch (const std::exception &e) {
                log_warning << "ENS publish: not storing unreadable system attribute, name: " << attribute.key() << ", error: " << e.what();
            }
        }
        const auto repo = Database::RepositoryFactory::instance().ensRepository();
        const Database::Entity::ENS::Message message = repo->publishMessage(messageId, ern, topicErn, body, entityAttributes, priority,
                                                                                 entitySystemAttributes, bucketPriority);

        // Counted here rather than in handlePublishMessage, so that a message arriving from an
        // ESM object notification counts the same as one a client published - both reach a topic
        // only through this function.
        recordMessages(kMessagesSent, kBytesSent, topicErn, 1, message.size);

        // And on the topic itself. The line above only feeds EMO, which is a five-minute rolling
        // window; "send" on the topic is the lifetime total the RUI shows beside "resend", and
        // without this it stayed at 0 forever while resend counted into the millions.
        repo->recordSend(topicErn, 1);

        // Held rather than handed on: the topic is stopped, and what was published while it was
        // stopped is delivered by start-topic instead - see handleStartTopic.
        if (message.status == Database::Entity::ENS::kStatusHeld) {
            log_debug << "ENS message held, topicErn: " << topicErn << ", messageId: " << message.messageId;
            return message;
        }

        boost::json::object attributesJson;
        for (const auto &[key, variant]: attributes) {
            attributesJson[key] = boost::json::value_from(variant);
        }

        const auto delivered = deliverToSubscriptions(topicErn, message, attributesJson, systemAttributes, priority, bucketPriority);
        recordMessages(kMessagesReceived, kBytesReceived, topicErn, delivered, delivered * message.size);

        // A topic set to delete after delivery keeps nothing it has handed on - see
        // Topic::deleteAfterDelivery. Only once something was handed on: a message with no
        // subscription to go to is kept, as on any topic, rather than lost undelivered.
        if (deleteAfterDelivery && delivered > 0) {
            repo->deleteDeliveredMessage(topicErn, message.messageId, message.size);
        }

        return message;
    }

    static response<string_body> handlePublishMessage(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "publish-message");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EnsServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ENS::PublishMessageRequest>(jv);
        log_info << "ENS PublishMessage topicErn: " << request.ern;

        // Checked before anything is stored. Without this a publish to a topic that does not exist
        // was accepted and kept: the message landed in the collection carrying whatever the caller
        // called the topic, no subscription matched it, and nothing ever said so - which is how a
        // misspelled or unresolved topic name becomes a pile of rows belonging to no topic. The
        // EventBus path below has always checked; this is the same check on the client path.
        const auto repo = Database::RepositoryFactory::instance().ensRepository();
        const auto topic = repo->findTopicByErn(request.ern);
        if (!topic.has_value()) {
            return EnsServer::ErrorResponse(req, status::not_found, "Topic not found, ern: " + request.ern);
        }

        // The body alone, which is what Message::size counts and what get-topic-metadata reports -
        // so the limit an operator sets is measured in the same units as the numbers they compare
        // it against. Attributes travel alongside and are not counted.
        //
        // A topic carrying no limit of its own is measured against the default rather than refused:
        // a create-topic that omitted the field used to store zero, and every topic made that way
        // would otherwise stop accepting anything the moment this check arrived.
        //
        // Checked here rather than inside publishToTopic(), which is also the path an ESM
        // object-created notification takes: that one is euclid's own envelope rather than a
        // caller's payload, there is nobody to return a 400 to, and refusing it would leave the
        // event to be retried forever or dropped without a word.
        const auto maxMessageLength = Database::Entity::ENS::EffectiveMaxMessageLength(topic->maxMessageLength);
        if (const auto length = static_cast<long>(request.body.size()); length > maxMessageLength) {
            return EnsServer::ErrorResponse(req, status::bad_request,
                                            "message is " + std::to_string(length) + " bytes, and this topic accepts " +
                                                    std::to_string(maxMessageLength) + " - see set-topic-max-message-length");
        }

        // Checked here for the same reason send-message checks it: a topic message's priority only
        // matters once it reaches a queue, so a typo would be absorbed now and discovered as slow
        // work much later, somewhere else.
        if (!request.priority.empty() && !Database::Entity::EQS::TryMessagePriorityFromString(request.priority).has_value()) {
            return EnsServer::ErrorResponse(req, status::bad_request,
                                            R"(priority must be "LOW", "MEDIUM" or "HIGH", not ")" + request.priority + R"(")");
        }

        const auto message = publishToTopic(request.ern, request.body, request.attributes, auth.user->accountId, request.priority,
                                            {}, {}, topic->deleteAfterDelivery);

        Dto::ENS::PublishMessageResponse response;
        response.messageId = message.messageId;

        return EnsServer::JsonResponse(req, status::ok, response.toJson());
    }

    // ── EventBus ─────────────────────────────────────────────────────────────
    // Consumer side of ESM's SNS-type bucket subscriptions: an object-created notification
    // targeting an ENS topic (EsmServer::notifyBucketSubscriptions, event "esm.subscription.publication") is
    // published as a regular topic message here, so it flows through the topic's own subscription
    // fan-out (publishToTopic above) exactly like a client-published message would.

    static bool handleObjectPublishedNotification(const Database::EventEnvelope &envelope) {

        // Envelope first, payload second - see EqsServer::handleSubscriptionDelivery. An event
        // published by the previous binary carries the target in its payload, and is still being
        // consumed by this one until the backlog drains.
        const auto targetErn = !envelope.targetErn.empty() ? envelope.targetErn : Core::GetStringValue(envelope.payload, "targetErn");
        const auto body = Core::GetStringValue(envelope.payload, "body");

        const auto repo = Database::RepositoryFactory::instance().ensRepository();
        const auto topic = repo->findTopicByErn(targetErn);
        if (!topic.has_value()) {
            log_warning << "ENS EventBus object-published notification: target topic not found, ern: " << targetErn;
            return true;// ack - topic is gone, nothing to retry
        }

        boost::json::object systemAttributes;
        if (envelope.payload.is_object()) {
            if (const auto *value = envelope.payload.as_object().if_contains("systemAttributes"); value && value->is_object()) {
                systemAttributes = value->as_object();
            }
        }

        // No priority of the message's own: nobody asked for one, and naming one here would outrank
        // the object's, which travels in the system attributes, and the bucket's, which travels
        // beside them at the rank EqsServer gives a default - see deliverToSubscriptions.
        const auto bucketPriority = Core::GetStringValue(envelope.payload, "bucketPriority");
        const auto message = publishToTopic(targetErn, body, {}, Core::accountIdFromErn(targetErn), {},
                                            systemAttributes, bucketPriority, topic->deleteAfterDelivery);

        log_info << "ENS created message from ESM object-published notification, source: " << envelope.sourceModule << ", targetErn: " << targetErn
                  << ", messageId: " << message.messageId;
        return true;
    }

    //
    // static response<string_body> handleReceiveMessage(const request<string_body> &req) {
    //
    //     Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "receive-messages");
    //
    //     if (const auto auth = authenticate(req); !auth.user.has_value()) return unauthorized(req, auth);
    //
    //     boost::json::value jv;
    //     if (const auto err = EnsServer::ParseJsonBody(req, jv)) return *err;
    //
    //     const auto request = boost::json::value_to<Dto::ENS::ReceiveMessagesRequest>(jv);
    //     log_info << "ENS ReceiveMessages ern: " << request.queueErn;
    //
    //     const auto repo = Database::RepositoryFactory::instance().ensRepository();
    //     std::vector<Database::Entity::ENS::Message> messages = repo->receiveMessages(request.queueErn, request.maxCount, request.waitTime);
    //
    //     Dto::ENS::ReceiveMessagesResponse response;
    //     response.messages = Dto::ENS::EnsMapper::toDto(messages);
    //     response.total = repo->countMessages(request.queueErn);
    //
    //     log_info << "ENS ReceiveMessages ern: " << request.queueErn << ", count: " << response.messages.size() << ", total: " << response.total;
    //
    //     return EnsServer::JsonResponse(req, status::ok, response.toJson());
    // }
    //
    // static response<string_body> handleDeleteMessage(const request<string_body> &req) {
    //
    //     Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "delete-message");
    //
    //     if (const auto auth = authenticate(req); !auth.user.has_value()) return unauthorized(req, auth);
    //
    //     boost::json::value jv;
    //     if (const auto err = EnsServer::ParseJsonBody(req, jv)) return *err;
    //
    //     const auto request = boost::json::value_to<Dto::ENS::DeleteMessageRequest>(jv);
    //     log_info << "ENS DeleteMessage receiptHandle: " << request.receiptHandle;
    //
    //     const auto repo = Database::RepositoryFactory::instance().ensRepository();
    //     repo->deleteMessage(request.receiptHandle);
    //
    //     return EnsServer::JsonResponse(req, status::ok);
    // }

    static response<string_body> handlePurgeTopic(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "purge-topic");

        if (const auto auth = authenticate(req); !auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EnsServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ENS::PurgeTopicRequest>(jv);
        log_info << "ENS PurgeTopic ern: " << request.ern;

        const auto repo = Database::RepositoryFactory::instance().ensRepository();

        if (request.async) {
            // Answered before the work is done, the same trade EQS's purge-queue and ESM's
            // purge-bucket make: a topic holding a retention period's worth of messages takes
            // longer to empty than the gateway will wait, so doing it inline hands the caller a
            // timeout while the purge runs on regardless. Detached rather than tracked because
            // there is nothing to resume - a purge interrupted halfway has removed part of the
            // topic, and asking again removes the rest.
            //
            // Read before the thread starts, not inside it: by the time it runs the count is on
            // its way to zero, and the number that means anything is the one from when the purge
            // was accepted.
            const auto existing = repo->findTopicByErn(request.ern);
            const auto ern = request.ern;
            std::thread([ern] {
                try {
                    log_info << "ENS background purge started, ern: " << ern;
                    Database::RepositoryFactory::instance().ensRepository()->purgeTopic(ern);
                    log_info << "ENS background purge finished, ern: " << ern;
                } catch (const std::exception &e) {
                    log_error << "ENS background purge failed, ern: " << ern << ", error: " << e.what();
                }
            }).detach();

            return EnsServer::JsonResponse(req, status::accepted,
                                           boost::json::serialize(boost::json::object{
                                                   {"ern", request.ern},
                                                   {"async", true},
                                                   {"messages", existing.has_value() ? existing->available : 0}}));
        }

        repo->purgeTopic(request.ern);

        return EnsServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                               {"ern", request.ern},
                                               {"async", false}}));
    }

    static response<string_body> handlePurgeAllTopics(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "purge-all-topics");

        if (const auto auth = authenticate(req); !auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EnsServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ENS::PurgeAllTopicsRequest>(jv);
        log_info << "ENS PurgeAllTopics";

        const auto repo = Database::RepositoryFactory::instance().ensRepository();
        repo->purgeAllTopics(request.region, request.accountId, request.nameSpace);

        return EnsServer::JsonResponse(req, status::ok);
    }

    static response<string_body> handleGetMessageCount(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "get-message-count");

        if (const auto auth = authenticate(req); !auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EnsServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ENS::GetMessageCountRequest>(jv);
        log_info << "ENS GetMessageCount, ern: " << request.ern;

        const auto repo = Database::RepositoryFactory::instance().ensRepository();
        const std::optional<Database::Entity::ENS::Topic> queue = repo->findTopicByErn(request.ern);
        if (!queue.has_value()) {
            return EnsServer::ErrorResponse(req, status::not_found, "Topic not found, ern: " + request.ern);
        }

        Dto::ENS::GetMessageCountResponse response;
        response.ern = request.ern;
        response.available = queue->available;
        response.send = queue->send;
        response.resend = queue->resend;
        return EnsServer::JsonResponse(req, status::ok, response.toJson());
    }

    static response<string_body> handleGetTopicMetadata(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "get-topic-metadata");

        if (const auto auth = authenticate(req); !auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EnsServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ENS::GetTopicMetadataRequest>(jv);
        log_info << "ENS GetTopicMetadata, ern: " << request.ern;

        const auto repo = Database::RepositoryFactory::instance().ensRepository();
        const std::optional<Database::Entity::ENS::Topic> topic = repo->findTopicByErn(request.ern);
        if (!topic.has_value()) {
            return EnsServer::ErrorResponse(req, status::not_found, "Topic not found, ern: " + request.ern);
        }

        Dto::ENS::GetTopicMetadataResponse response;
        response.region = topic->region;
        response.accountId = Core::accountIdFromErn(topic->ern);
        response.owner = topic->owner;
        response.nameSpace = topic->nameSpace;
        response.name = topic->name;
        response.ern = topic->ern;
        response.size = topic->size;
        // The messages the topic holds now. "send" and "resend" are lifetime totals that survive
        // a purge, so adding them in would count the same message again on every delivery.
        response.messages = topic->available;
        response.status = topic->status();
        response.retentionPeriod = topic->retentionPeriod;
        response.deleteAfterDelivery = topic->deleteAfterDelivery;

        // Counted only for a topic that is stopped: for a running one it is always zero, and the
        // query is not worth making to say so.
        response.held = topic->delivering ? 0 : repo->countHeldMessages(topic->ern);

        return EnsServer::JsonResponse(req, status::ok, response.toJson());
    }

    static response<string_body> handleGetMessageAttribute(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "get-message-attribute");

        if (const auto auth = authenticate(req); !auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EnsServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ENS::GetMessageAttributeRequest>(jv);
        log_info << "ENS GetMessageAttribute, messageId: " << request.messageId << ", key: " << request.key;

        // Get the message
        const auto repo = Database::RepositoryFactory::instance().ensRepository();
        const std::optional<Database::Entity::ENS::Message> message = repo->findMessageById(request.messageId);
        if (!message.has_value()) {
            return EnsServer::ErrorResponse(req, status::not_found, "Message not found, messageId: " + request.messageId);
        }

        // Check attribute
        const auto attribute = message->attributes.find(request.key);
        if (attribute == message->attributes.end()) {
            return EnsServer::ErrorResponse(req, status::not_found, "Attribute not found, messageId: " + request.messageId + ", key: " + request.key);
        }

        // Return the attribute
        Dto::ENS::GetMessageAttributeResponse response;
        response.messageId = request.messageId;
        response.key = request.key;
        response.value = Dto::ENS::EnsMapper::toDto(attribute->second);

        return EnsServer::JsonResponse(req, status::ok, response.toJson());
    }

    // Rewrites the body of a message already published to a topic.
    //
    // What it reaches is the copy ENS still holds - what list-messages and get-message answer with,
    // and what resend-messages would send. The copies a subscriber already received left when the
    // message was published and are past changing, so this corrects the record rather than the
    // delivery. Said plainly here because the opposite is the natural thing to assume.
    //
    // The topic's length limit applies exactly as it does to a publish: a body that could not have
    // been published must not be reachable by publishing something short and then growing it.
    static response<string_body> handleUpdateMessageBody(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "update-message-body");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EnsServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ENS::UpdateMessageBodyRequest>(jv);
        if (request.messageId.empty()) {
            return EnsServer::ErrorResponse(req, status::bad_request, "messageId is required");
        }

        const auto repo = Database::RepositoryFactory::instance().ensRepository();
        const auto message = repo->findMessageById(request.messageId);
        if (!message.has_value()) {
            return EnsServer::ErrorResponse(req, status::not_found, "Message not found, messageId: " + request.messageId);
        }

        // A topic that has gone missing under its messages is not a reason to refuse - the limit is
        // the topic's to set, and the default is what a topic carrying no figure of its own is
        // measured against anyway.
        const auto topic = repo->findTopicByErn(message->topicErn);
        const auto maxMessageLength = Database::Entity::ENS::EffectiveMaxMessageLength(
                topic.has_value() ? topic->maxMessageLength : 0);
        if (const auto length = static_cast<long>(request.body.size()); length > maxMessageLength) {
            return EnsServer::ErrorResponse(req, status::bad_request,
                                            "message is " + std::to_string(length) + " bytes, and this topic accepts " +
                                                    std::to_string(maxMessageLength) + " - see set-topic-max-message-length");
        }

        const auto updated = repo->updateMessageBody(request.messageId, request.body);
        if (!updated.has_value()) {
            // Between the read above and the write, which is a purge or a retention sweep rather
            // than anything the caller did wrong.
            return EnsServer::ErrorResponse(req, status::not_found, "Message not found, messageId: " + request.messageId);
        }

        log_info << "ENS UpdateMessageBody, messageId: " << request.messageId
                 << ", topicErn: " << updated->topicErn
                 << ", size: " << message->size << " -> " << updated->size;

        return EnsServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                               {"messageId", updated->messageId},
                                               {"topicErn", updated->topicErn},
                                               {"size", updated->size},
                                               // What it was, because the one thing a caller cannot
                                               // check afterwards is what they replaced.
                                               {"previousSize", message->size},
                                               {"contentType", updated->contentType}}));
    }

    static response<string_body> handleSetMessageAttribute(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "set-message-attribute");

        if (const auto auth = authenticate(req); !auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EnsServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ENS::SetMessageAttributeRequest>(jv);
        log_info << "ENS SetMessageAttribute, messageId: " << request.messageId << ", key: " << request.key;

        // Get the message
        const auto repo = Database::RepositoryFactory::instance().ensRepository();
        std::optional<Database::Entity::ENS::Message> message = repo->findMessageById(request.messageId);
        if (!message.has_value()) {
            return EnsServer::ErrorResponse(req, status::not_found, "Message not found, messageId: " + request.messageId);
        }

        // Set attribute and update in database
        message->attributes[request.key] = Dto::ENS::EnsMapper::toEntity(request.value);
        repo->upsertMessage(message.value());

        // Return the attribute
        Dto::ENS::GetMessageAttributeResponse response;
        response.messageId = request.messageId;
        response.key = request.key;
        response.value = Dto::ENS::EnsMapper::toDto(message->attributes[request.key]);

        return EnsServer::JsonResponse(req, status::ok, response.toJson());
    }

    //
    // static response<string_body> handleGetMessageMetadata(const request<string_body> &req) {
    //
    //     Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "get-message-metadata");
    //
    //     if (const auto auth = authenticate(req); !auth.user.has_value()) return unauthorized(req, auth);
    //
    //     boost::json::value jv;
    //     if (const auto err = EnsServer::ParseJsonBody(req, jv)) return *err;
    //
    //     const auto request = boost::json::value_to<Dto::ENS::GetMessageMetadataRequest>(jv);
    //     log_info << "ENS GetMessageMetadata, messageId: " << request.messageId;
    //
    //     const auto repo = Database::RepositoryFactory::instance().ensRepository();
    //     const std::optional<Database::Entity::ENS::Message> message = repo->findMessageByName(request.messageId);
    //     if (!message.has_value()) {
    //         return EnsServer::ErrorResponse(req, status::not_found, "Message not found, messageId: " + request.messageId);
    //     }
    //
    //     Dto::ENS::GetMessageMetadataResponse response;
    //     response.messageId = message->messageId;
    //     response.queueErn = message->queueErn;
    //     response.receiptHandle = message->receiptHandle;
    //     response.status = Database::Entity::ENS::MessageStatusToString(message->status);
    //     response.priority = Database::Entity::ENS::MessagePriorityToString(message->priority);
    //     response.size = message->size;
    //     response.receivedCount = message->receivedCount;
    //     response.visibilityTimeout = message->visibilityTimeout;
    //     response.contentType = message->contentType;
    //    //    //     response.created = Core::DateTimeUtils::ToISO8601(message->created);
    //     response.modified = Core::DateTimeUtils::ToISO8601(message->modified);
    //     return EnsServer::JsonResponse(req, status::ok, response.toJson());
    // }
    //
    // static response<string_body> handleGetQueueAttributes(const request<string_body> &req) {
    //
    //     Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "get-metadata");
    //
    //     if (const auto auth = authenticate(req); !auth.user.has_value()) return unauthorized(req, auth);
    //
    //     boost::json::value jv;
    //     if (const auto err = EnsServer::ParseJsonBody(req, jv)) return *err;
    //
    //     log_info << "ENS GetQueueAttributes url=" << Core::GetStringValue(jv, "QueueUrl");
    //
    //     const boost::json::object body{
    //             {"Attributes", boost::json::object{}},
    //             {"ResponseMetadata", boost::json::object{{"RequestId", EnsServer::RequestId()}}}
    //     };
    //     return EnsServer::JsonResponse(req, status::ok, boost::json::serialize(body));
    // }
    //
    // static response<string_body> handleSetQueueAttributes(const request<string_body> &req) {
    //
    //     Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "add-metadata");
    //
    //     if (const auto auth = authenticate(req); !auth.user.has_value()) return unauthorized(req, auth);
    //
    //     boost::json::value jv;
    //     if (const auto err = EnsServer::ParseJsonBody(req, jv)) return *err;
    //
    //     log_info << "ENS SetQueueAttributes url=" << Core::GetStringValue(jv, "QueueUrl");
    //
    //     const boost::json::object body{
    //             {"ResponseMetadata", boost::json::object{{"RequestId", EnsServer::RequestId()}}}
    //     };
    //     return EnsServer::JsonResponse(req, status::ok, boost::json::serialize(body));
    // }
    //
    // The tag that records which application owns an object - see
    // Entity::EAP::Infrastructure::kOwnerTag. `eap apply` writes it, and what it says decides what an
    // apply adopts, refuses and removes; anybody who could write it could take an object over or
    // hand one to another application to delete. So only an administrator may write or remove it
    // through the API, whatever else their role allows on the object.
    static std::optional<response<string_body> > refuseOwnerTag(const request<string_body> &req, const std::string &userId,
                                                               const std::string &key) {
        if (key != Database::Entity::EAP::Infrastructure::kOwnerTag) return std::nullopt;
        if (Database::IsEamAdmin(*Database::RepositoryFactory::instance().eamRepository(), userId)) return std::nullopt;
        return EnsServer::ErrorResponse(req, status::forbidden,
                                     std::string("The tag ") + Database::Entity::EAP::Infrastructure::kOwnerTag
                                             + " records which application owns this, and is written by \"eap apply\"");
    }

    static response<string_body> handleAddTopicTag(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "add-topic-tag");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EnsServer::ParseJsonBody(req, jv)) return *err;

        const auto [ern, key, value] = boost::json::value_to<Dto::ENS::AddTopicTagRequest>(jv);
        log_info << "ENS AddTopicTag, ern: " << ern << ", key: " << key;
        if (const auto refused = refuseOwnerTag(req, auth.user->userId, key)) return *refused;

        const auto repo = Database::RepositoryFactory::instance().ensRepository();
        std::optional<Database::Entity::ENS::Topic> topic = repo->findTopicByErn(ern);
        if (!topic.has_value()) {
            return EnsServer::ErrorResponse(req, status::not_found, "Topic not found, ern: " + ern);
        }
        topic->tags[key] = value;
        topic = repo->upsertTopic(topic.value());

        return EnsServer::JsonResponse(req, status::ok);
    }

    static response<string_body> handleSetTopicTag(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "set-topic-tag");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EnsServer::ParseJsonBody(req, jv)) return *err;

        const auto [ern, key, value] = boost::json::value_to<Dto::ENS::AddTopicTagRequest>(jv);
        log_info << "ENS SetTopicTag, ern: " << ern << ", key: " << key;
        if (const auto refused = refuseOwnerTag(req, auth.user->userId, key)) return *refused;

        const auto repo = Database::RepositoryFactory::instance().ensRepository();
        std::optional<Database::Entity::ENS::Topic> topic = repo->findTopicByErn(ern);
        if (!topic.has_value()) {
            return EnsServer::ErrorResponse(req, status::not_found, "Topic not found, ern: " + ern);
        }
        if (!topic.value().tags.contains(key)) {
            return EnsServer::ErrorResponse(req, status::not_found, "Tag not found, key: " + key);
        }
        topic->tags[key] = value;
        topic = repo->upsertTopic(topic.value());

        return EnsServer::JsonResponse(req, status::ok);
    }

    // Sets how long a topic keeps what is published to it.
    //
    // Takes effect for messages published afterwards. The ones already stored keep the expiry they
    // were given, because that is what a TTL index acts on and rewriting every message of a busy
    // topic to shorten its history is not something one call should quietly do.
    // Stops a topic delivering, or starts it again and hands over what it held meanwhile.
    //
    // Sharing one function because the two differ in one flag and in what follows from it, and
    // because a start that did not deliver the backlog would make a stop a quiet way of losing
    // messages rather than a way of holding them.
    static response<string_body> setTopicDelivering(const request<string_body> &req, const bool delivering) {

        const auto action = delivering ? "start-topic" : "stop-topic";
        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", action);

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EnsServer::ParseJsonBody(req, jv)) return *err;

        const auto ern = Core::GetStringValue(jv, "ern");
        if (ern.empty()) return EnsServer::ErrorResponse(req, status::bad_request, "ern is required");

        const auto repo = Database::RepositoryFactory::instance().ensRepository();
        std::optional<Database::Entity::ENS::Topic> topic = repo->findTopicByErn(ern);
        if (!topic.has_value()) {
            return EnsServer::ErrorResponse(req, status::not_found, "Topic not found, ern: " + ern);
        }

        const bool wasDelivering = topic->delivering;
        topic->delivering = delivering;
        topic = repo->upsertTopic(topic.value());
        log_info << "ENS " << action << ", ern: " << ern << ", wasDelivering: " << std::boolalpha << wasDelivering;

        long released = 0;
        if (delivering) {

            // A page at a time, and each message marked as it goes: a topic that collected a
            // fortnight of traffic does not have to fit in memory, and a start interrupted halfway
            // through has delivered a prefix of the backlog rather than none of it. Running it
            // again picks up where it stopped.
            constexpr long kPage = 500;
            while (true) {

                const auto held = repo->listHeldMessages(ern, kPage);
                if (held.empty()) break;

                for (const auto &message: held) {

                    boost::json::object attributesJson;
                    for (const auto &[key, variant]: message.attributes) {
                        attributesJson[key] = boost::json::value_from(Dto::ENS::EnsMapper::toDto(variant));
                    }
                    boost::json::object systemAttributes;
                    for (const auto &[key, variant]: message.systemAttributes) {
                        systemAttributes[key] = boost::json::value_from(Dto::ENS::EnsMapper::toDto(variant));
                    }

                    const auto delivered = deliverToSubscriptions(ern, message, attributesJson, systemAttributes, message.priority, message.bucketPriority);

                    // Marked whatever the fan-out found: a topic with no subscriptions left has
                    // nothing to deliver to, and leaving its held messages held would mean every
                    // later start walked past them again.
                    //
                    // Or deleted, on a topic set to delete after delivery, by the rule a publish
                    // follows - see publishToTopic().
                    if (topic->deleteAfterDelivery && delivered > 0) {
                        repo->deleteDeliveredMessage(ern, message.messageId, message.size);
                    } else {
                        repo->markMessageDelivered(message.messageId);
                    }
                    ++released;
                }

                if (static_cast<long>(held.size()) < kPage) break;
            }

            repo->recordResend(ern, released);
            if (released > 0) log_info << "ENS start-topic delivered held messages, ern: " << ern << ", messages: " << released;
        }

        return EnsServer::JsonResponse(req, status::ok,
                                       boost::json::serialize(boost::json::object{
                                               {"ern", topic->ern},
                                               {"status", topic->status()},
                                               {"released", released}}));
    }

    // Hands one stored message to the topic's subscriptions again, exactly as the publish did.
    //
    // Shared by the whole-topic resend and the single-message one, so the two cannot drift about
    // what a resent message looks like: same body, same attributes, same priority, same messageId.
    // EQS mints a fresh id for the queue message it creates and only logs the source one, so a
    // subscriber genuinely receives it again rather than the delivery being deduplicated away.
    static void resendMessage(const std::string &topicErn, const Database::Entity::ENS::Message &message) {

        boost::json::object attributesJson;
        for (const auto &[key, variant]: message.attributes) {
            attributesJson[key] = boost::json::value_from(Dto::ENS::EnsMapper::toDto(variant));
        }
        boost::json::object systemAttributes;
        for (const auto &[key, variant]: message.systemAttributes) {
            systemAttributes[key] = boost::json::value_from(Dto::ENS::EnsMapper::toDto(variant));
        }

        deliverToSubscriptions(topicErn, message, attributesJson, systemAttributes, message.priority, message.bucketPriority);
    }

    // What one whole-topic resend came to.
    struct ResendCounts {

        // Messages handed to the subscriptions again.
        long resent = 0;

        // Messages passed over because they have never been delivered at all; see below.
        long held = 0;
    };

    // Hands every message a topic still holds to its subscriptions, oldest first.
    //
    // Shared by the inline and the --async paths so the two cannot drift: an operator who adds
    // --async because the topic got big must not get different behaviour along with it.
    //
    // A page at a time and in publish order, the same shape start-topic uses: a topic that
    // collected a fortnight of traffic does not have to fit in memory, and a subscriber receiving
    // the backlog out of order would be worse than not receiving it.
    //
    // Walked from where the last page stopped rather than by page number. Paging by index makes
    // the database re-walk everything before the page it wants, so a whole-topic pass costs the
    // square of the topic's size: on a topic of 2.6 million messages a page cost 2.5s early and
    // 7.3s two million in, which is hours of paging for one resend and gets worse as the topic
    // grows. This costs one index seek per page wherever it starts - see
    // IEnsRepository::listMessagesAfter().
    //
    // Nothing is removed as this goes, unlike a purge, so the message after the last one handed
    // over really is the next one.
    static ResendCounts resendAllMessages(const std::string &ern) {

        const auto repo = Database::RepositoryFactory::instance().ensRepository();

        ResendCounts counts;
        constexpr long kPage = 500;

        std::string afterOid;

        for (;;) {

            const auto messages = repo->listMessagesAfter(ern, kPage, afterOid);
            if (messages.empty()) break;

            for (const auto &message: messages) {
                if (message.status == Database::Entity::ENS::kStatusHeld) {
                    ++counts.held;
                    continue;
                }
                resendMessage(ern, message);
                ++counts.resent;
            }

            // Held messages move the cursor too. They are passed over, not skipped: leaving one
            // out of the position would start the next page on it again and never finish.
            afterOid = messages.back().oid;

            // A short page is the last one. Checked rather than relying on the next call coming
            // back empty, which would cost one more query per resend for nothing.
            if (static_cast<long>(messages.size()) < kPage) break;
        }

        return counts;
    }

    // Delivers what a topic still holds to its subscriptions again.
    //
    // @par What it is for
    // A topic keeps what was published to it for its retention period, and that record is the only
    // copy once a queue message has been consumed. A subscriber that was down, that was subscribed
    // after the fact, or that acknowledged something it then failed to process has no way back to
    // those messages - the topic fanned them out once and moved on. This is that way back.
    //
    // @par Held messages are not resent
    // A held message was published while the topic was stopped and has never been delivered at all;
    // releasing it is start-topic's job, and it is start-topic that marks it delivered afterwards.
    // Delivering one from here would hand it over without marking it, so the next start-topic would
    // deliver it a second time. They are counted and reported instead, so an operator who sees a
    // non-zero "held" knows to run start-topic.
    static response<string_body> handleResendMessages(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "resend-messages");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EnsServer::ParseJsonBody(req, jv)) return *err;

        const auto ern = Core::GetStringValue(jv, "ern");
        if (ern.empty()) return EnsServer::ErrorResponse(req, status::bad_request, "ern is required");
        const auto messageId = Core::GetStringValue(jv, "messageId");

        const auto repo = Database::RepositoryFactory::instance().ensRepository();
        const auto topic = repo->findTopicByErn(ern);
        if (!topic.has_value()) {
            return EnsServer::ErrorResponse(req, status::not_found, "Topic not found, ern: " + ern);
        }

        // A stopped topic is one somebody stopped delivering from. Resending into it would be the
        // one way to get a message out of it while it is stopped, which would make stop-topic mean
        // less than it says.
        if (!topic->delivering) {
            return EnsServer::ErrorResponse(req, status::conflict,
                                            "Topic is stopped and delivers nothing - start it first, which also releases "
                                            "whatever was published while it was stopped; see start-topic");
        }

        // Answered at once and carried on afterwards, for a topic holding more messages than a
        // request can resend within the gateway's backend timeout. Inline, the caller waits for all
        // of it, gets a timeout anyway, and the resending carries on invisibly behind the abandoned
        // request; --async makes that honest.
        //
        // Not resumable, unlike a purge, and it does not need to be: a resend removes nothing, so a
        // run that stops halfway has simply handed over fewer messages, and asking again hands over
        // all of them - the ones already sent for a second time. That is the same replay this
        // command always is, and why its subscribers have to be idempotent whether it finishes or
        // not. What it does need is the background-work count, or the autoscaler stops the instance
        // partway through for want of any request to see.
        //
        // Refused for a single message: one delivery is not worth a 202 the caller then has to
        // chase, and silently ignoring the flag would be worse.
        if (Core::GetBoolValue(jv, "async")) {

            if (!messageId.empty()) {
                return EnsServer::ErrorResponse(req, status::bad_request,
                                                "async resends a whole topic; a single --message-id is one delivery and is done inline");
            }

            // Counted rather than listed, so the answer can say how much was started without
            // paying for the listing twice - the thread does its own.
            const auto pending = repo->countMessages(ern);

            const auto work = Database::BackgroundWork::Begin("ens");
            std::thread([ern, work] {
                try {
                    log_info << "ENS background resend started, ern: " << ern;
                    const auto [resent, held] = resendAllMessages(ern);

                    // Recorded here because the request that asked for this returned long ago:
                    // the inline path's recordResend() never runs for an async resend.
                    Database::RepositoryFactory::instance().ensRepository()->recordResend(ern, resent);
                    log_info << "ENS background resend finished, ern: " << ern << ", resent: " << resent << ", held: " << held;

                } catch (const std::exception &e) {
                    // Nothing above this catch: an exception escaping a detached thread's entry
                    // function calls std::terminate() and takes the whole module down.
                    log_error << "ENS background resend failed, ern: " << ern << ", error: " << e.what();
                }
            }).detach();

            return EnsServer::JsonResponse(req, status::accepted,
                                           boost::json::serialize(boost::json::object{
                                                   {"ern", topic->ern},
                                                   {"async", true},
                                                   {"messages", pending}}));
        }

        long resent = 0;
        long held = 0;

        if (!messageId.empty()) {

            const auto message = repo->findMessageById(messageId);
            if (!message.has_value()) {
                return EnsServer::ErrorResponse(req, status::not_found, "Message not found, messageId: " + messageId);
            }
            // Checked rather than assumed: resending by id alone would let a caller fan a message
            // out to the subscriptions of a topic it was never published to.
            if (message->topicErn != ern) {
                return EnsServer::ErrorResponse(req, status::bad_request,
                                                "Message " + messageId + " belongs to another topic");
            }
            if (message->status == Database::Entity::ENS::kStatusHeld) {
                ++held;
            } else {
                resendMessage(ern, *message);
                ++resent;
            }

        } else {

            const auto counted = resendAllMessages(ern);
            resent = counted.resent;
            held = counted.held;
        }

        repo->recordResend(ern, resent);
        log_info << "ENS resend-messages, ern: " << ern << ", resent: " << resent << ", held: " << held;

        return EnsServer::JsonResponse(req, status::ok,
                                       boost::json::serialize(boost::json::object{
                                               {"ern", topic->ern},
                                               {"resent", resent},
                                               {"held", held}}));
    }

    static response<string_body> handleStartTopic(const request<string_body> &req) {
        return setTopicDelivering(req, true);
    }

    static response<string_body> handleStopTopic(const request<string_body> &req) {
        return setTopicDelivering(req, false);
    }

    static response<string_body> handleSetTopicRetention(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "set-topic-retention");

        if (const auto auth = authenticate(req); !auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EnsServer::ParseJsonBody(req, jv)) return *err;

        const auto [ern, retentionPeriod] = boost::json::value_to<Dto::ENS::SetTopicRetentionRequest>(jv);
        log_info << "ENS SetTopicRetention, ern: " << ern << ", retentionPeriod: " << retentionPeriod;

        // -1 is the one negative that means something: keep everything published here. Anything
        // below it is a typo or an underflow, and stamping messages with a date in the past would
        // delete them as fast as they arrived.
        if (retentionPeriod < Database::Entity::ENS::kRetentionForever) {
            return EnsServer::ErrorResponse(req, status::bad_request,
                                            "retentionPeriod has to be seconds, 0 to follow the installation default, "
                                            "or -1 to keep messages forever");
        }

        const auto repo = Database::RepositoryFactory::instance().ensRepository();
        std::optional<Database::Entity::ENS::Topic> topic = repo->findTopicByErn(ern);
        if (!topic.has_value()) {
            return EnsServer::ErrorResponse(req, status::not_found, "Topic not found, ern: " + ern);
        }

        topic->retentionPeriod = retentionPeriod;
        topic = repo->upsertTopic(topic.value());

        return EnsServer::JsonResponse(req, status::ok,
                                       boost::json::serialize(boost::json::object{
                                               {"ern", topic->ern},
                                               {"retentionPeriod", topic->retentionPeriod}}));
    }

    static response<string_body> handleSetTopicMaxMessageLength(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "set-topic-max-message-length");

        if (const auto auth = authenticate(req); !auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EnsServer::ParseJsonBody(req, jv)) return *err;

        const auto [ern, maxMessageLength] = boost::json::value_to<Dto::ENS::SetTopicMaxMessageLengthRequest>(jv);
        log_info << "ENS SetTopicMaxMessageLength, ern: " << ern << ", maxMessageLength: " << maxMessageLength;

        // Zero is not "no limit", it is a topic that accepts nothing, and a negative one is a typo.
        // Taking nothing for a while is what stop-topic is for, and it says so reversibly.
        if (maxMessageLength <= 0) {
            return EnsServer::ErrorResponse(req, status::bad_request,
                                            "maxMessageLength has to be a positive number of bytes");
        }

        const auto repo = Database::RepositoryFactory::instance().ensRepository();
        std::optional<Database::Entity::ENS::Topic> topic = repo->findTopicByErn(ern);
        if (!topic.has_value()) {
            return EnsServer::ErrorResponse(req, status::not_found, "Topic not found, ern: " + ern);
        }

        // What is published from here on, and nothing else: a message already in the topic was
        // accepted under the rule in force when it arrived, and lowering the limit is not a reason
        // to go back and lose it.
        topic->maxMessageLength = maxMessageLength;
        topic = repo->upsertTopic(topic.value());

        return EnsServer::JsonResponse(req, status::ok,
                                       boost::json::serialize(boost::json::object{
                                               {"ern", topic->ern},
                                               {"maxMessageLength", topic->maxMessageLength}}));
    }

    // Whether a topic deletes each message once it has handed it to every subscription, or keeps
    // it for the retention period as every topic does by default - see Topic::deleteAfterDelivery.
    static response<string_body> handleSetTopicDeleteAfterDelivery(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "set-topic-delete-after-delivery");

        if (const auto auth = authenticate(req); !auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EnsServer::ParseJsonBody(req, jv)) return *err;

        const auto [ern, deleteAfterDelivery] = boost::json::value_to<Dto::ENS::SetTopicDeleteAfterDeliveryRequest>(jv);
        log_info << "ENS SetTopicDeleteAfterDelivery, ern: " << ern << ", deleteAfterDelivery: " << std::boolalpha << deleteAfterDelivery;

        const auto repo = Database::RepositoryFactory::instance().ensRepository();
        std::optional<Database::Entity::ENS::Topic> topic = repo->findTopicByErn(ern);
        if (!topic.has_value()) {
            return EnsServer::ErrorResponse(req, status::not_found, "Topic not found, ern: " + ern);
        }

        // What is published from here on. The messages the topic already holds were delivered
        // under the old rule and stay until their retention runs out; turning this on is not a
        // purge - purge-topic is, and says so.
        topic->deleteAfterDelivery = deleteAfterDelivery;
        topic = repo->upsertTopic(topic.value());

        return EnsServer::JsonResponse(req, status::ok,
                                       boost::json::serialize(boost::json::object{
                                               {"ern", topic->ern},
                                               {"deleteAfterDelivery", topic->deleteAfterDelivery}}));
    }

    static response<string_body> handleDeleteTopicTag(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "delete-topic-tag");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EnsServer::ParseJsonBody(req, jv)) return *err;

        const auto [ern, key] = boost::json::value_to<Dto::ENS::DeleteTopicTagRequest>(jv);
        log_info << "ENS DeleteTopicTag, ern: " << ern << ", key: " << key;
        if (const auto refused = refuseOwnerTag(req, auth.user->userId, key)) return *refused;

        const auto repo = Database::RepositoryFactory::instance().ensRepository();
        std::optional<Database::Entity::ENS::Topic> topic = repo->findTopicByErn(ern);
        if (!topic.has_value()) {
            return EnsServer::ErrorResponse(req, status::not_found, "Topic not found, ern: " + ern);
        }
        topic->tags.erase(key);
        topic = repo->upsertTopic(topic.value());

        return EnsServer::JsonResponse(req, status::ok);
    }

    namespace {
        bool isEnsTopicErn(const std::string &ern) {
            return ern.starts_with("ern:ens:") && ern.find(":topic:") != std::string::npos;
        }

        bool isEqsQueueErn(const std::string &ern) {
            return ern.starts_with("ern:eqs:") && ern.find(":queue:") != std::string::npos;
        }

        bool isEsmBucketErn(const std::string &ern) {
            return ern.starts_with("ern:esm:") && ern.find(":bucket:") != std::string::npos;
        }
    }// namespace

    // Why a request's "filter" cannot be read, or nothing when it is absent or an object of strings.
    // Converting anything else throws, which would answer the caller's mistake with a 500.
    static std::optional<std::string> checkFilterShape(const boost::json::value &jv) {
        const auto *object = jv.if_object();
        const auto *filter = object == nullptr ? nullptr : object->if_contains("filter");
        if (filter == nullptr || filter->is_null()) return std::nullopt;
        if (!filter->is_object()) return "filter must be a JSON object of attribute name to regular expression";
        for (const auto &entry: filter->as_object()) {
            if (!entry.value().is_string()) return "The filter pattern for attribute " + std::string(entry.key()) + " must be a string";
        }
        return std::nullopt;
    }

    static response<string_body> handleSubscribe(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "subscribe");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EnsServer::ParseJsonBody(req, jv)) return *err;

        if (const auto problem = checkFilterShape(jv)) return EnsServer::ErrorResponse(req, status::bad_request, *problem);

        const auto request = boost::json::value_to<Dto::ENS::SubscribeRequest>(jv);
        log_info << "ENS Subscribe, sourceErn: " << request.sourceErn << ", type: " << request.type << ", targetErn: " << request.targetErn;

        const bool email = request.type == kEmailSubscriptionType;
        const bool toBucket = request.type == kBucketSubscriptionType;
        if (request.type != "SQS" && !email && !toBucket) {
            return EnsServer::ErrorResponse(req, status::bad_request, "Unsupported subscription type (SQS, ESM or EMAIL): " + request.type);
        }
        if (!isEnsTopicErn(request.sourceErn)) {
            return EnsServer::ErrorResponse(req, status::bad_request, "sourceErn is not an ENS topic ERN: " + request.sourceErn);
        }
        if (email) {
            // An email address rather than an ERN: what an EMAIL subscription delivers to is not a
            // euclid resource. Checked against what the installation allows here, once, rather
            // than at every send - a subscription that could never be delivered is refused now.
            if (const auto problem = CheckEmailRecipient(LoadEmailSettings(), request.targetErn)) {
                return EnsServer::ErrorResponse(req, status::bad_request, *problem);
            }
        } else if (toBucket) {
            if (!isEsmBucketErn(request.targetErn)) {
                return EnsServer::ErrorResponse(req, status::bad_request, "targetErn is not an ESM bucket ERN: " + request.targetErn);
            }
        } else if (!isEqsQueueErn(request.targetErn)) {
            return EnsServer::ErrorResponse(req, status::bad_request, "targetErn is not an EQS queue ERN: " + request.targetErn);
        }

        if (const auto problem = CheckSubscriptionFilter(request.filter)) {
            return EnsServer::ErrorResponse(req, status::bad_request, *problem);
        }

        const auto repo = Database::RepositoryFactory::instance().ensRepository();
        if (!repo->findTopicByErn(request.sourceErn).has_value()) {
            return EnsServer::ErrorResponse(req, status::not_found, "Topic not found, ern: " + request.sourceErn);
        }
        if (toBucket) {
            if (!Database::RepositoryFactory::instance().esmRepository()->findBucketByErn(request.targetErn).has_value()) return EnsServer::ErrorResponse(req, status::not_found, "Bucket not found, ern: " + request.targetErn);
            // What put-object would ask. Subscribing the bucket is standing permission for ENS to
            // write to it, and must not be a way around not having that yourself.
            if (!EnsServer::IsResourceAuthorized(req, "esm", "put-object", request.targetErn)) {
                return EnsServer::ErrorResponse(req, status::forbidden, "Subscribing a bucket needs esm:put-object on it, ern: " + request.targetErn);
            }
        }
        if (request.type == "SQS" && !Database::RepositoryFactory::instance().eqsRepository()->findQueueByErn(request.targetErn).has_value()) {
            return EnsServer::ErrorResponse(req, status::not_found, "Queue not found, ern: " + request.targetErn);
        }

        // Derived from the (sourceErn, type, targetErn) triple rather than randomly generated, so
        // that re-subscribing the same triple upserts the same document with a stable ERN instead
        // of silently reassigning its identity on every call.
        const auto subscriptionId = Core::CryptoUtils::md5Sum(request.sourceErn + ":" + request.type + ":" + request.targetErn);

        Database::Entity::ENS::Subscription subscription;
        subscription.accountId = auth.user->accountId;
        subscription.nameSpace = std::string(req["x-euclid-namespace"]);
        subscription.region = auth.user->region;
        subscription.owner = auth.user->userId;
        subscription.ern = Core::createEnsSubscriptionErn(auth.user->accountId, subscriptionId);
        subscription.sourceErn = request.sourceErn;
        subscription.type = request.type;
        subscription.targetErn = request.targetErn;

        subscription.filter = request.filter;

        auto saved = repo->upsertSubscription(subscription);

        // An existing subscription kept the filter it had. A caller that named one means it; one that
        // did not is usually an application subscribing again on start, and leaves it alone.
        if (!request.filter.empty() && saved.filter != request.filter) {
            if (const auto updated = repo->setSubscriptionFilter(saved.ern, request.filter)) saved = *updated;
        }

        Dto::ENS::SubscribeResponse response;
        response.ern = saved.ern;
        response.sourceErn = saved.sourceErn;
        response.type = saved.type;
        response.targetErn = saved.targetErn;
        response.status = saved.status;
        response.filter = saved.filter;

        return EnsServer::JsonResponse(req, status::ok, response.toJson());
    }

    static response<string_body> handleUnsubscribe(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "unsubscribe");

        if (const auto auth = authenticate(req); !auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EnsServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ENS::UnsubscribeRequest>(jv);
        log_info << "ENS Unsubscribe, ern: " << request.ern;

        Database::RepositoryFactory::instance().ensRepository()->deleteSubscriptionByErn(request.ern);

        return EnsServer::JsonResponse(req, status::ok);
    }

    // Switches one subscription's delivery off and on again, leaving the topic and its other
    // subscriptions alone. Unlike stop-topic, nothing is held: what is published while it is
    // inactive is not delivered to it later.
    static response<string_body> handleSetSubscriptionStatus(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "set-subscription-status");

        if (const auto auth = authenticate(req); !auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EnsServer::ParseJsonBody(req, jv)) return *err;

        auto request = boost::json::value_to<Dto::ENS::SetSubscriptionStatusRequest>(jv);
        std::ranges::transform(request.status, request.status.begin(), [](const unsigned char c) { return static_cast<char>(std::toupper(c)); });
        log_info << "ENS SetSubscriptionStatus, ern: " << request.ern << ", status: " << request.status;

        if (request.ern.empty()) return EnsServer::ErrorResponse(req, status::bad_request, "ern is required");
        if (request.status != Database::Entity::ENS::kSubscriptionActive && request.status != Database::Entity::ENS::kSubscriptionInactive) {
            return EnsServer::ErrorResponse(req, status::bad_request, "status must be ACTIVE or INACTIVE, not " + request.status);
        }

        const auto subscription = Database::RepositoryFactory::instance().ensRepository()->setSubscriptionStatus(request.ern, request.status);
        if (!subscription.has_value()) {
            return EnsServer::ErrorResponse(req, status::not_found, "Subscription not found, ern: " + request.ern);
        }
        return EnsServer::JsonResponse(req, status::ok, Dto::ENS::EnsMapper::toDto(*subscription).toJson());
    }

    // Replaces one subscription's filter; an empty one removes it.
    static response<string_body> handleSetSubscriptionFilter(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "set-subscription-filter");

        if (const auto auth = authenticate(req); !auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EnsServer::ParseJsonBody(req, jv)) return *err;

        // Required, because left out it would read as empty and remove the filter.
        if (!jv.is_object() || !jv.as_object().contains("filter") || !jv.as_object().at("filter").is_object()) {
            return EnsServer::ErrorResponse(req, status::bad_request, "filter is required, a JSON object of attribute name to regular expression; {} removes the filter");
        }

        if (const auto problem = checkFilterShape(jv)) return EnsServer::ErrorResponse(req, status::bad_request, *problem);

        const auto request = boost::json::value_to<Dto::ENS::SetSubscriptionFilterRequest>(jv);
        log_info << "ENS SetSubscriptionFilter, ern: " << request.ern << ", attributes: " << request.filter.size();

        if (request.ern.empty()) return EnsServer::ErrorResponse(req, status::bad_request, "ern is required");
        if (const auto problem = CheckSubscriptionFilter(request.filter)) {
            return EnsServer::ErrorResponse(req, status::bad_request, *problem);
        }

        const auto subscription = Database::RepositoryFactory::instance().ensRepository()->setSubscriptionFilter(request.ern, request.filter);
        if (!subscription.has_value()) {
            return EnsServer::ErrorResponse(req, status::not_found, "Subscription not found, ern: " + request.ern);
        }
        return EnsServer::JsonResponse(req, status::ok, Dto::ENS::EnsMapper::toDto(*subscription).toJson());
    }

    static response<string_body> handleListSubscriptions(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "list-subscriptions");

        if (const auto auth = authenticate(req); !auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EnsServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ENS::ListSubscriptionsRequest>(jv);
        log_info << "ENS ListSubscriptions, topicErn: " << request.topicErn;

        const auto subscriptions = Database::RepositoryFactory::instance().ensRepository()->listSubscriptionsBySourceErn(request.topicErn);

        Dto::ENS::ListSubscriptionsResponse response;
        response.subscriptions = Dto::ENS::EnsMapper::toDto(subscriptions);
        response.total = static_cast<long>(subscriptions.size());

        return EnsServer::JsonResponse(req, status::ok, response.toJson());
    }

    // What a topic's EMAIL subscriptions have not sent: waiting, being sent, or given up on. Sent
    // emails are deleted, so an empty list is the healthy answer. The bodies are left out - they
    // are the topic's messages, which list-messages already shows.
    static response<string_body> handleListEmails(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "list-emails");

        if (const auto auth = authenticate(req); !auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EnsServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EnsServer::ErrorResponse(req, status::bad_request, "Request body must be a JSON object");
        const auto &obj = jv.as_object();

        const auto text = [&obj](const char *name) {
            const auto *value = obj.if_contains(name);
            return value != nullptr && value->is_string() ? std::string(value->as_string()) : std::string();
        };
        const auto topicErn = text("topicErn");
        auto wanted = text("status");
        std::ranges::transform(wanted, wanted.begin(), [](const unsigned char c) { return static_cast<char>(std::toupper(c)); });
        long limit = 100;
        if (const auto *value = obj.if_contains("limit"); value != nullptr && value->is_int64()) limit = std::clamp<long>(value->as_int64(), 1, 1000);

        if (topicErn.empty()) return EnsServer::ErrorResponse(req, status::bad_request, "topicErn is required");
        if (!wanted.empty() && wanted != Database::Entity::ENS::kEmailPending && wanted != Database::Entity::ENS::kEmailSending &&
            wanted != Database::Entity::ENS::kEmailFailed) {
            return EnsServer::ErrorResponse(req, status::bad_request, "status must be PENDING, SENDING or FAILED, not " + wanted);
        }
        log_info << "ENS ListEmails, topicErn: " << topicErn << ", status: " << wanted;

        const auto repo = Database::RepositoryFactory::instance().ensRepository();
        if (!repo->findTopicByErn(topicErn).has_value()) {
            return EnsServer::ErrorResponse(req, status::not_found, "Topic not found, ern: " + topicErn);
        }

        boost::json::array emails;
        for (const auto &email: repo->listEmails(topicErn, wanted, limit)) {
            boost::json::object entry{
                    {"emailId", email.emailId},
                    {"messageId", email.messageId},
                    {"subscriptionErn", email.subscriptionErn},
                    {"recipient", email.recipient},
                    {"subject", email.subject},
                    {"status", email.status},
                    {"attempts", email.attempts},
                    {"lastError", email.lastError},
                    {"created", Core::DateTimeUtils::ToISO8601(email.created)},
            };
            // A failed email is not tried again; a sending one's is when its claim runs out.
            if (email.status == Database::Entity::ENS::kEmailPending) entry["nextAttemptAt"] = Core::DateTimeUtils::ToISO8601(email.nextAttemptAt);
            if (email.expireAt.has_value()) entry["expireAt"] = Core::DateTimeUtils::ToISO8601(*email.expireAt);
            emails.push_back(std::move(entry));
        }
        const auto total = static_cast<long>(emails.size());
        return EnsServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{{"emails", std::move(emails)}, {"total", total}}));
    }

    // ── Request dispatcher ───────────────────────────────────────────────────

    namespace {
        // Commands the ENS service accepts via the "x-euclid-action" header.
        enum class Command {
            Unknown,
            CreateTopic,
            DeleteTopic,
            GetTopic,
            GetMessage,
            GetTopicErn,
            GetMessageCount,
            GetQueueMetadata,
            GetMessageAttribute,
            SetMessageAttribute,
            UpdateMessageBody,
            GetMessageMetadata,
            ListTopics,
            ListMessages,
            ResendMessages,
            PublishMessage,
            ReceiveMessages,
            DeleteMessage,
            PurgeTopic,
            PurgeAllTopics,
            GetMetadata,
            AddMetadata,
            AddTopicTag,
            SetTopicTag,
            SetTopicRetention,
            SetTopicMaxMessageLength,
            SetTopicDeleteAfterDelivery,
            StartTopic,
            StopTopic,
            DeleteTopicTag,
            Subscribe,
            Unsubscribe,
            SetSubscriptionStatus,
            SetSubscriptionFilter,
            ListSubscriptions,
            ListEmails,
            GetMetrics
        };
    }

    static Command commandFromString(const std::string &action) {
        if (action == "create-topic") return Command::CreateTopic;
        if (action == "get-topic") return Command::GetTopic;
        if (action == "get-message") return Command::GetMessage;
        if (action == "get-topic-ern") return Command::GetTopicErn;
        if (action == "list-topics") return Command::ListTopics;
        if (action == "purge-topic") return Command::PurgeTopic;
        if (action == "purge-all-topics") return Command::PurgeAllTopics;
        if (action == "publish-message") return Command::PublishMessage;
        if (action == "delete-topic") return Command::DeleteTopic;
        if (action == "list-messages") return Command::ListMessages;
        if (action == "resend-messages") return Command::ResendMessages;
        if (action == "get-message-count") return Command::GetMessageCount;
        if (action == "get-message-attribute") return Command::GetMessageAttribute;
        if (action == "set-message-attribute") return Command::SetMessageAttribute;
        if (action == "update-message-body") return Command::UpdateMessageBody;
        if (action == "get-topic-metadata") return Command::GetMetadata;
        if (action == "add-topic-tag") return Command::AddTopicTag;
        if (action == "set-topic-tag") return Command::SetTopicTag;
        if (action == "set-topic-retention") return Command::SetTopicRetention;
        if (action == "set-topic-max-message-length") return Command::SetTopicMaxMessageLength;
        if (action == "set-topic-delete-after-delivery") return Command::SetTopicDeleteAfterDelivery;
        if (action == "start-topic") return Command::StartTopic;
        if (action == "stop-topic") return Command::StopTopic;
        if (action == "delete-topic-tag") return Command::DeleteTopicTag;
        if (action == "subscribe") return Command::Subscribe;
        if (action == "unsubscribe") return Command::Unsubscribe;
        if (action == "set-subscription-status") return Command::SetSubscriptionStatus;
        if (action == "set-subscription-filter") return Command::SetSubscriptionFilter;
        if (action == "list-subscriptions") return Command::ListSubscriptions;
        if (action == "list-emails") return Command::ListEmails;
        return Command::Unknown;
    }

    static response<string_body> dispatch(const request<string_body> &req) {

        const auto action = std::string(req["x-euclid-action"]);
        if (action.empty()) {
            return EnsServer::ErrorResponse(req, status::bad_request, "Missing x-euclid-action header");
        }
        log_debug << "ENS action=" << action;

        switch (commandFromString(action)) {

            case Command::CreateTopic:
                return handleCreateTopic(req);

            case Command::DeleteTopic:
                return handleDeleteTopic(req);

            case Command::GetTopic:
                return handleGetTopic(req);

            case Command::GetMessage:
                return handleGetMessage(req);

            case Command::GetTopicErn:
                return handleGetTopicErn(req);

            case Command::ListTopics:
                return handleListTopics(req);

            case Command::ListMessages:
                return handleListMessages(req);

            case Command::ResendMessages:
                return handleResendMessages(req);

            case Command::PublishMessage:
                return handlePublishMessage(req);

            case Command::PurgeTopic:
                return handlePurgeTopic(req);

            case Command::PurgeAllTopics:
                return handlePurgeAllTopics(req);

            case Command::GetMetadata:
                return handleGetTopicMetadata(req);

            case Command::GetMessageCount:
                return handleGetMessageCount(req);

            case Command::GetMessageAttribute:
                return handleGetMessageAttribute(req);

            case Command::SetMessageAttribute:
                return handleSetMessageAttribute(req);
            case Command::UpdateMessageBody:
                return handleUpdateMessageBody(req);

            // case Command::GetMessageMetadata:
            //     return handleGetMessageMetadata(req);
            //
            case Command::AddTopicTag:
                return handleAddTopicTag(req);

            case Command::SetTopicTag:
                return handleSetTopicTag(req);

            case Command::SetTopicRetention:
                return handleSetTopicRetention(req);

            case Command::SetTopicMaxMessageLength:
                return handleSetTopicMaxMessageLength(req);

            case Command::SetTopicDeleteAfterDelivery:
                return handleSetTopicDeleteAfterDelivery(req);

            case Command::StartTopic:
                return handleStartTopic(req);

            case Command::StopTopic:
                return handleStopTopic(req);

            case Command::DeleteTopicTag:
                return handleDeleteTopicTag(req);

            case Command::Subscribe:
                return handleSubscribe(req);

            case Command::Unsubscribe:
                return handleUnsubscribe(req);

            case Command::SetSubscriptionStatus:
                return handleSetSubscriptionStatus(req);

            case Command::SetSubscriptionFilter:
                return handleSetSubscriptionFilter(req);

            case Command::ListSubscriptions:
                return handleListSubscriptions(req);

            case Command::ListEmails:
                return handleListEmails(req);

            case Command::GetMetrics:
                return EnsServer::MetricsResponse(req);

            case Command::Unknown:
            default:
                log_warning << "Unknown action: " << action;
                return EnsServer::ErrorResponse(req, status::not_found, "Action not implemented: " + action);
        }
    }

    // ── EnsServer ────────────────────────────────────────────────────────────

    // Resolves the resource names clients send into the full ERNs every handler below expects.
    //
    // A client's configuration names a queue or a topic; an ERN additionally carries the region,
    // account and namespace, which are properties of the caller's session rather than of the
    // request. Resolving here rather than in each client means one implementation instead of one
    // per language, and it bounds what a name can reach: a name always resolves inside the
    // caller's own namespace. A full ERN is passed through untouched, so every client written
    // before this keeps working and cross-namespace work stays possible.
    //
    // Installed once, in the constructor, and applied by Core::HttpActionServer::ParseJsonBody to
    // every body this process parses - so a handler added later gets it without having to know.
    static void installErnResolver() {
        Core::HttpActionServer::SetRequestRewriter([](const auto &req, boost::json::value &body) {
            if (!body.is_object()) return;
            auto &obj = body.as_object();

            // The header, which authenticate() has already checked is one this caller may use -
            // every handler authenticates before it parses. It is optional though (see
            // CheckScope), and an empty account would build an ERN with a hole in it that matches
            // nothing, so a single-account installation's configured id stands in for it.
            auto accountId = std::string(req["x-euclid-account-id"]);
            if (accountId.empty()) {
                // has() first: getArray() throws on a missing key. Only when exactly one account
                // is configured - with several there is no way to tell which was meant, and a
                // guess would resolve the name into somebody else's account.
                if (const auto &cfg = Core::Configuration::instance(); cfg.has("euclid.account-ids")) {
                    if (const auto configured = cfg.getArray<std::string>("euclid.account-ids"); configured.size() == 1) {
                        accountId = configured.front();
                    }
                }
            }
            const auto nameSpace = std::string(req["x-euclid-namespace"]);
            const auto action = std::string(req["x-euclid-action"]);

            auto resolve = [&](const char *field, const char *service, const char *type) {
                const auto it = obj.find(field);
                if (it == obj.end() || !it->value().is_string()) return;
                const auto resolved = Core::resolveErn(service, type, accountId, nameSpace, std::string(it->value().as_string()));
                it->value() = resolved;
            };

            // Unambiguous wherever they appear: a topicErn is always a topic, and the queueErn
            // a subscription names is always an EQS queue.
            resolve("topicErn", "ens", "topic");
            resolve("queueErn", "eqs", "queue");

            // A bare "ern" too, unconditionally. It names a topic in most actions and an object,
            // message or subscription in the rest - but that distinction does not matter here,
            // because a full ERN is always passed through untouched and only a bare value is ever
            // resolved. A bare value in one of those other actions was never valid anyway, so the
            // worst this can do is fail with a different message than it used to.
            //
            // Deliberately not an action list: the wire field a DTO serialises to is not always
            // the name of its C++ member (PublishMessageRequest::topicErn is sent as "ern"), so
            // any list keyed on one would be wrong for the actions where the two disagree - which
            // is exactly how publish-message was missed.
            resolve("ern", "ens", "topic");

            // subscribe names two resources of different kinds: the topic published from, and the
            // EQS queue or ESM bucket delivered into, by the type - unless it is an EMAIL
            // subscription, whose target is an address and would otherwise be turned into the ERN of
            // a queue named after it.
            resolve("sourceErn", "ens", "topic");
            const auto *type = obj.if_contains("type");
            const auto typeName = type != nullptr && type->is_string() ? std::string(type->as_string()) : std::string();
            if (typeName == kBucketSubscriptionType) resolve("targetErn", "esm", "bucket");
            else if (typeName != kEmailSubscriptionType) resolve("targetErn", "eqs", "queue");
        });
    }

    EnsServer::EnsServer(std::string socketPath, const int threads) : HttpActionServer("ENS", std::move(socketPath), threads) {
        installErnResolver();

        // A topic's counters are kept by deltas, so a publish or a purge an instance was holding
        // when it died leaves a count that nothing corrects on its own. This used to be EMO's
        // timer: the correction stopped whenever the monitoring module did, and a topic went on
        // reporting messages it no longer had for as long as that lasted. It belongs to the module
        // whose numbers they are.
        //
        // Claimed rather than simply run: this module has up to four instances, and the recount is
        // about every topic rather than about the instance doing it.
        const auto recountPeriod = std::chrono::seconds(
                Core::Configuration::instance().getOr<long>("euclid.modules.ens.recount-period",
                        // The key this moved from, so an installation that tuned it keeps its setting.
                        Core::Configuration::instance().getOr<long>("euclid.modules.emo.topic-count-period", 3600)));
        _recountTaskId = Core::Scheduler::instance().SchedulePeriodic(
                "topics-recount",
                [recountPeriod] {
                    try {
                        if (!Database::ClaimPeriodicRun("ens-recount-topics", recountPeriod)) return;
                        Database::RepositoryFactory::instance().ensRepository()->recountTopics();
                    } catch (const std::exception &e) {
                        // A recount that throws must not take the scheduler thread with it.
                        log_error << "ENS topic recount failed, error: " << e.what();
                    }
                },
                std::chrono::duration_cast<std::chrono::milliseconds>(recountPeriod));

        // The email outbox, on every instance: each email is claimed before it is sent, so they
        // share the work rather than repeat it. Scheduled even with email off, because the setting
        // is read on every run and switching it on should not need a restart.
        //
        // The scheduler runs every firing on a thread of its own, and a send can take as long as
        // the SMTP timeout allows - so a firing that finds the previous one still at work leaves
        // it to it, rather than a second thread sending alongside.
        _emailTaskId = Core::Scheduler::instance().SchedulePeriodic(
                "emails-send",
                [this] {
                    if (_sendingEmails.exchange(true)) return;
                    try {
                        SendDueEmails(LoadEmailSettings());
                    } catch (const std::exception &e) {
                        log_error << "ENS email send failed, error: " << e.what();
                    }
                    _sendingEmails = false;
                },
                std::chrono::duration_cast<std::chrono::milliseconds>(LoadEmailSettings().pollInterval));

        Database::EventBus::instance().Subscribe("ens", "esm.subscription.publication", handleObjectPublishedNotification);
        Database::EventBus::instance().Start("ens");
    }

    EnsServer::~EnsServer() {
        Core::Scheduler::instance().Cancel(_resetMessagesTaskId);
        Core::Scheduler::instance().Cancel(_recountTaskId);
        Core::Scheduler::instance().Cancel(_emailTaskId);
    }

    response<string_body> EnsServer::DispatchAction(const request<string_body> &req) {
        return dispatch(req);
    }

}// namespace Euclid::ENS