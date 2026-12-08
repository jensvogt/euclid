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
#include <euclid/cli/http/HttpClient.h>
#include <euclid/core/JsonUtils.h>
#include <euclid/dto/eqs/GetMessageRequest.h>
#include <euclid/dto/eqs/GetQueueRequest.h>
#include <euclid/dto/eqs/AddQueueTagRequest.h>
#include <euclid/dto/eqs/CreateQueueRequest.h>
#include <euclid/dto/eqs/CreateQueueResponse.h>
#include <euclid/dto/eqs/DeleteMessageRequest.h>
#include <euclid/dto/eqs/DeleteQueueRequest.h>
#include <euclid/dto/eqs/DeleteQueueTagRequest.h>
#include <euclid/dto/eqs/GetMessageAttributeRequest.h>
#include <euclid/dto/eqs/GetMessageCountRequest.h>
#include <euclid/dto/eqs/GetMessageMetadataRequest.h>
#include <euclid/dto/eqs/GetQueueMetadataRequest.h>
#include <euclid/dto/eqs/ListMessagesRequest.h>
#include <euclid/dto/eqs/ListMessagesResponse.h>
#include <euclid/dto/eqs/ListQueueRequest.h>
#include <euclid/dto/eqs/ListQueueResponse.h>
#include <euclid/dto/eqs/PurgeAllQueuesRequest.h>
#include <euclid/dto/eqs/PurgeQueueRequest.h>
#include <euclid/dto/eqs/ReceiveMessagesRequest.h>
#include <euclid/dto/eqs/SendMessageRequest.h>
#include <euclid/dto/eqs/SetMessageAttributeRequest.h>
#include <euclid/dto/eqs/SetMessageVisibilityRequest.h>
#include <euclid/dto/eqs/SetQueueVisibilityRequest.h>
#include <euclid/dto/eqs/SetQueueTagRequest.h>
#include <euclid/dto/eqs/UpdateMessageBodyRequest.h>

namespace Euclid::CLI {

    /**
     * @brief Processes commands for the "access" module (e.g. "access login --user <u> --password <p>").
     *
     * @author jensvogt47\@gmail.com
     */
    class EqsCli final : BaseCli {

    public:

        /**
         * @brief Constructs the handler.
         *
         * @param endpoint  Euclid server endpoint
         * @param authentication authentication including the bearer token used to authenticate requests, e.g. for register/list-users;
         * @param pretty pretty print output;
         * empty if the caller isn't logged in yet
         * @param caCertPath if non-empty, path to a PEM CA certificate trusted in addition to the
         * system trust store, e.g. for self-signed development certificates
         */
        explicit EqsCli(std::string endpoint, Credentials::Entry authentication = {}, bool pretty = true, std::string caCertPath = {});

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

    private:

        /**
         * @brief Create a new queue
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int createQueue(const std::vector<std::string> &args) const;

        /**
         * @brief Show one queue's definition and counters.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int getQueue(const std::vector<std::string> &args) const;
        /**
         * @brief Show one message, by its id.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int getMessage(const std::vector<std::string> &args) const;
        /**
         * @brief Return the queue ERN
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int getQueueErn(const std::vector<std::string> &args) const;

        /**
         * @brief Whether a queue exists, answered as an exit code a shell can branch on.
         *
         * @par
         * Written for `if euclid-cli eqs exists-queue -q orders; then`. A shell reads success as
         * true, so the answer is the exit status: 0 when the queue is there, 1 when it is not.
         * "true" or "false" also goes to stdout for `$(...)`, and nothing else does - no JSON, no
         * metadata, nothing to cut out of the way with sed.
         *
         * @par Why not just use get-queue-ern
         * Because it exits 1 for "no such queue" and 1 for "your session expired", and a script
         * cannot tell those apart. `if` would read an expired token, a stopped gateway or a
         * refused permission as "the queue is not there" and go on to create it, or skip a step
         * that mattered. So not-found is 1 and could-not-tell is 2, and a script that only
         * branches on `if` still gets the safe outcome: 2 is not success either, so the true
         * branch is never taken on an answer nobody actually got.
         *
         * @param args command line arguments
         * @return 0 if the queue exists, 1 if it does not, 2 if the question could not be answered
         */
        [[nodiscard]]
        int existsQueue(const std::vector<std::string> &args) const;

        /**
         * @brief List all available queues.
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int listQueues(const std::vector<std::string> &args) const;

        /**
         * @brief Counts queues, optionally only those whose name has a prefix or matches a regex.
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int getQueueCount(const std::vector<std::string> &args) const;

        /**
         * @brief Lists a queue's messages without receiving them, paginated.
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int listMessages(const std::vector<std::string> &args) const;

        /**
         * @brief Purge a queue by deleting all messages.
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int purgeQueue(const std::vector<std::string> &args) const;

        /**
         * @brief Moves messages out of a dead letter queue and back into the queue they failed in.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int redriveDlq(const std::vector<std::string> &args) const;

        /**
         * @brief Purge all available queues.
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int purgeAllQueues(const std::vector<std::string> &args) const;

        /**
         * @brief Returns the metadata of a queue
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int getQueueMetadata(const std::vector<std::string> &args) const;

        /**
         * @brief Delete a queue
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int deleteQueue(const std::vector<std::string> &args) const;

        /**
         * @brief Send a message to the queue
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int sendMessage(const std::vector<std::string> &args) const;

        /**
         * @brief Sends several messages to one queue in a single call.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int sendMessageBatch(const std::vector<std::string> &args) const;

        /**
         * @brief Receives message.
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int receiveMessages(const std::vector<std::string> &args) const;

        /**
         * @brief Sets the visibility timeout for an individual message.
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int setVisibility(const std::vector<std::string> &args) const;

        /**
         * @brief Sets a queue's default visibility timeout: the figure every message received
         * from it starts with, as opposed to setVisibility(), which changes it for one message
         * that has already been received. Messages already in flight keep the window they were
         * given; the new value applies from the next receive onwards.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int setQueueVisibility(const std::vector<std::string> &args) const;

        /**
         * @brief Stops receiving from a queue, or lets it be received from again.
         *
         * Sending is unaffected either way: only receive-messages is refused, so producers keep
         * writing and messages accumulate while consumption is held.
         *
         * @param args command line arguments
         * @param stopped true for "stop-queue", false for "start-queue"
         * @return ok
         */
        [[nodiscard]]
        int setQueueStopped(const std::vector<std::string> &args, bool stopped) const;

        /**
         * @brief Deletes a single message, either by receipt handle or, for a message that has
         * not been received yet, by message ID.
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int deleteMessage(const std::vector<std::string> &args) const;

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
         * @brief Sets the value of an existing message attribute
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int setMessageAttribute(const std::vector<std::string> &args) const;

        /**
         * @brief Replaces the body of a message already on a queue
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int updateMessageBody(const std::vector<std::string> &args) const;

        /**
         * @brief Returns a message's metadata, i.e. queueErn, size, status, etc.
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int getMessageMetadata(const std::vector<std::string> &args) const;

        /**
         * @brief Adds a tag to the queue
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int addQueueTag(const std::vector<std::string> &args) const;

        /**
         * @brief Set the value of a topic tag
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int setQueueTag(const std::vector<std::string> &args) const;

        /**
         * @brief Deletes a topic tag
         *
         * @param args action arguments
         * @return ok
         */
        [[nodiscard]]
        int deleteQueueTag(const std::vector<std::string> &args) const;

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