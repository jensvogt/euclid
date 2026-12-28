// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

// C++ includes
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

// Boost includes
#include <boost/json.hpp>
#include <boost/program_options.hpp>

// Euclid includes
#include <euclid/cli/BaseCli.h>
#include <euclid/cli/credentials/Credentials.h>
#include <euclid/cli/ExistsCheck.h>
#include <euclid/cli/help/CliHelp.h>
#include <euclid/cli/help/CliHelp.h>
#include <euclid/cli/http/HttpClient.h>
#include <euclid/core/JsonUtils.h>
#include <euclid/dto/com/Variant.h>
#include <euclid/dto/ens/GetMessageRequest.h>
#include <euclid/dto/ens/GetTopicRequest.h>
#include <euclid/dto/ens/AddTopicTagRequest.h>
#include <euclid/dto/ens/CreateTopicRequest.h>
#include <euclid/dto/ens/CreateTopicResponse.h>
#include <euclid/dto/ens/DeleteTopicRequest.h>
#include <euclid/dto/ens/DeleteTopicTagRequest.h>
#include <euclid/dto/ens/GetMessageAttributeRequest.h>
#include <euclid/dto/ens/GetMessageCountRequest.h>
#include <euclid/dto/ens/GetTopicErnRequest.h>
#include <euclid/dto/ens/GetTopicMetadataRequest.h>
#include <euclid/dto/ens/ListMessagesRequest.h>
#include <euclid/dto/ens/ListTopicsRequest.h>
#include <euclid/dto/ens/PublishMessageRequest.h>
#include <euclid/dto/ens/SetTopicDeleteAfterDeliveryRequest.h>
#include <euclid/dto/ens/SetTopicMaxMessageLengthRequest.h>
#include <euclid/dto/ens/SetTopicRetentionRequest.h>
#include <euclid/dto/ens/PurgeAllTopicsRequest.h>
#include <euclid/dto/ens/PurgeTopicRequest.h>
#include <euclid/dto/ens/SetMessageAttributeRequest.h>
#include <euclid/dto/ens/SetTopicTagRequest.h>
#include <euclid/dto/ens/ListSubscriptionsRequest.h>
#include <euclid/dto/ens/SubscribeRequest.h>
#include <euclid/dto/ens/SetSubscriptionFilterRequest.h>
#include <euclid/dto/ens/SetSubscriptionStatusRequest.h>
#include <euclid/dto/ens/UnsubscribeRequest.h>
#include <euclid/dto/ens/UpdateMessageBodyRequest.h>

namespace Euclid::CLI {

    /**
     * @brief Processes commands for the "ENS" module (e.g. "ens list-topics<p>").
     *
     * @author jensvogt47\@gmail.com
     */
    class EnsCli final : BaseCli {

    public:

        /**
         * @brief Constructs the handler.
         *
         * @param endpoint  Euclid server endpoint
         * @param authentication authentication including the bearer token used to authenticate requests, e.g. for register/list-users;
         * empty if the caller isn't logged in yet
         * @param pretty pretty print output;
         * @param caCertPath if non-empty, path to a PEM CA certificate trusted in addition to the
         * system trust store, e.g. for self-signed development certificates
         */
        explicit EnsCli(std::string endpoint, Credentials::Entry authentication = {}, bool pretty = true, std::string caCertPath = {});

        /**
         * @brief Every action this module takes, with the one-line summary each is listed by.
         *
         * @return the actions, in the order "help" lists them
         */
        static const std::vector<std::pair<std::string, std::string> > &Actions();

        /**
         * @brief Dispatches to the handler for the given action. Returns the process exit code.
         *
         * @param action action string
         * @param args list of action arguments
         */
        [[nodiscard]]
        int process(const std::string &action, const std::vector<std::string> &args) const;

        /**
         * @brief Whether a topic exists, answered as an exit code a shell can branch on.
         *
         * @par
         * Written for `if euclid-cli ens exists-topic -t name; then`. 0 when it is there, 1 when it
         * is not, 2 when the question could not be answered - see Exists for why the third code
         * matters more than it looks. "true" or "false" goes to stdout and nothing else does.
         *
         * @param args command line arguments
         * @return 0 if the topic exists, 1 if it does not, 2 if the question could not be answered
         */
        [[nodiscard]]
        int existsTopic(const std::vector<std::string> &args) const;

    private:

        /**
         * @brief Create a new topic
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int createTopic(const std::vector<std::string> &args) const;

        /**
         * @brief List all available topics.
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int listTopics(const std::vector<std::string> &args) const;

        /**
         * @brief Counts topics, optionally only those whose name has a prefix or matches a regex.
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int getTopicCount(const std::vector<std::string> &args) const;

        /**
         * @brief Show one topic's definition and counters.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int getTopic(const std::vector<std::string> &args) const;
        /**
         * @brief Show one message, by its id.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int getMessage(const std::vector<std::string> &args) const;
        /**
         * @brief Return the topic ERN
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int getTopicErn(const std::vector<std::string> &args) const;

        /**
         * @brief Delete a topic
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int deleteTopic(const std::vector<std::string> &args) const;

        /**
         * @brief Lists a topic's messages without receiving them, paginated.
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int listMessages(const std::vector<std::string> &args) const;

        /**
         * @brief Purge a topic by deleting all messages.
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int purgeTopic(const std::vector<std::string> &args) const;

        /**
         * @brief Purge all available topics.
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int purgeAllTopic(const std::vector<std::string> &args) const;

        /**
         * @brief Returns the metadata of a topic
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int getTopicMetadata(const std::vector<std::string> &args) const;

        /**
         * @brief Send a message to the topic
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int publishMessage(const std::vector<std::string> &args) const;

        /**
         * @brief Returns the message count.
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int getMessageCount(const std::vector<std::string> &args) const;

        /**
         * @brief Returns a single message attribute by name.
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int getMessageAttribute(const std::vector<std::string> &args) const;

        /**
         * @brief Sets a ENS message attribute
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int setMessageAttribute(const std::vector<std::string> &args) const;

        /**
         * @brief Replaces the body of a message already published to a topic
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int updateMessageBody(const std::vector<std::string> &args) const;

        /**
         * @brief Returns a message's metadata, i.e. topicErn, size, status, etc.
         *
         * @param args action arguments
         * @return ok
         */
        // [[nodiscard]]
        // int getMessageMetadata(const std::vector<std::string> &args) const;

        /**
         * @brief Adds a tag to the topic
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int addTopicTag(const std::vector<std::string> &args) const;

        /**
         * @brief Sets the value f existing topic tag
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int setTopicTag(const std::vector<std::string> &args) const;

        /**
         * @brief Deketes a topic tag
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int deleteTopicTag(const std::vector<std::string> &args) const;

        /**
         * @brief Sets how long a topic keeps the messages published to it
         *
         * @param args action arguments
         * @return process exit code
         */
        [[nodiscard]]
        int setTopicRetention(const std::vector<std::string> &args) const;

        /**
         * @brief Sets the largest message a topic accepts
         *
         * @param args action arguments
         * @return process exit code
         */
        [[nodiscard]]
        int setTopicMaxMessageLength(const std::vector<std::string> &args) const;

        /**
         * @brief Sets whether a topic deletes each message once it has been handed to every
         * subscription, rather than keeping it for the retention period.
         *
         * @param args the action's arguments - see euclid-cli-ens-set-topic-delete-after-delivery(1).
         * @return the process exit code.
         */
        [[nodiscard]]
        int setTopicDeleteAfterDelivery(const std::vector<std::string> &args) const;

        /**
         * @brief Starts or stops a topic delivering to its subscribers
         *
         * @param args action arguments
         * @param delivering true to start, false to stop
         * @return process exit code
         */
        [[nodiscard]]
        int setTopicDelivering(const std::vector<std::string> &args, bool delivering) const;

        /**
         * @brief Hands a topic's stored messages to its subscribers again
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int resendMessages(const std::vector<std::string> &args) const;

        /**
         * @brief Subscribes a target resource (e.g. an EQS queue) to a topic.
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int subscribe(const std::vector<std::string> &args) const;

        /**
         * @brief Deletes a subscription.
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int unsubscribe(const std::vector<std::string> &args) const;

        /**
         * @brief Switches a subscription's delivery on or off without deleting it.
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int setSubscriptionStatus(const std::vector<std::string> &args) const;

        /**
         * @brief Replaces or removes a subscription's filter.
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int setSubscriptionFilter(const std::vector<std::string> &args) const;

        /**
         * @brief Lists the subscriptions of a topic.
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int listSubscriptions(const std::vector<std::string> &args) const;

        /**
         * @brief Lists the emails a topic's EMAIL subscriptions have not sent.
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int listEmails(const std::vector<std::string> &args) const;

        /**
         * @brief Euclid endpoint
         */
        std::string _endpoint;

        /**
         * @brief Bearer token used to authenticate requests, or empty if not logged in.
         */
        Credentials::Entry _authentication;

        /**
         * @brief Pretty print flag
         */
        bool _pretty;

        /**
         * @brief Path to an additional PEM CA certificate to trust, or empty to use only the
         * system trust store.
         */
        std::string _caCertPath;
    };

}