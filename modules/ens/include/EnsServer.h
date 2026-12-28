// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#ifdef _WIN32
#undef SendMessageA
#endif

// C++ includes
#include <atomic>

// Boost includes
#include <boost/json.hpp>
#include <boost/beast/http.hpp>

// Euclid includes
#include <euclid/core/CryptoUtils.h>
#include <euclid/core/DateTimeUtils.h>
#include <euclid/core/ErnUtils.h>
#include <euclid/core/HttpActionServer.h>
#include <euclid/core/LogStream.h>
#include <euclid/core/Scheduler.h>
#include <euclid/core/UuidUtils.h>
#include <euclid/core/monitoring/MonitoringTimer.h>
#include <euclid/database/EventBus.h>
#include <euclid/database/RepositoryFactory.h>
#include <euclid/database/entity/eam/User.h>
#include <euclid/database/entity/ens/Subscription.h>
#include <euclid/database/entity/ens/Topic.h>
#include <euclid/database/entity/eqs/Queue.h>
#include <euclid/dto/BaseDto.h>
#include <euclid/dto/ens/AddTopicTagRequest.h>
#include <euclid/dto/ens/CreateTopicRequest.h>
#include <euclid/dto/ens/CreateTopicResponse.h>
#include <euclid/dto/ens/DeleteTopicRequest.h>
#include <euclid/dto/ens/DeleteTopicTagRequest.h>
#include <euclid/dto/ens/EnsMapper.h>
#include <euclid/dto/ens/SetTopicDeleteAfterDeliveryRequest.h>
#include <euclid/dto/ens/SetTopicMaxMessageLengthRequest.h>
#include <euclid/dto/ens/SetTopicRetentionRequest.h>
#include <euclid/dto/ens/GetMessageAttributeRequest.h>
#include <euclid/dto/ens/GetMessageAttributeResponse.h>
#include <euclid/dto/ens/GetMessageCountRequest.h>
#include <euclid/dto/ens/GetMessageCountResponse.h>
#include <euclid/dto/ens/GetMessageRequest.h>
#include <euclid/dto/ens/GetMessageResponse.h>
#include <euclid/dto/ens/GetTopicRequest.h>
#include <euclid/dto/ens/GetTopicResponse.h>
#include <euclid/dto/ens/GetTopicErnRequest.h>
#include <euclid/dto/ens/GetTopicErnResponse.h>
#include <euclid/dto/ens/GetTopicMetadataRequest.h>
#include <euclid/dto/ens/GetTopicMetadataResponse.h>
#include <euclid/dto/ens/ListMessagesRequest.h>
#include <euclid/dto/ens/ListMessagesResponse.h>
#include <euclid/dto/ens/ListSubscriptionsRequest.h>
#include <euclid/dto/ens/ListSubscriptionsResponse.h>
#include <euclid/dto/ens/ListTopicsRequest.h>
#include <euclid/dto/ens/ListTopicsResponse.h>
#include <euclid/dto/ens/PublishMessageRequest.h>
#include <euclid/dto/ens/PublishMessageResponse.h>
#include <euclid/dto/ens/PurgeAllTopicsRequest.h>
#include <euclid/dto/ens/PurgeTopicRequest.h>
#include <euclid/dto/ens/SetMessageAttributeRequest.h>
#include <euclid/dto/ens/SubscribeRequest.h>
#include <euclid/dto/ens/SubscribeResponse.h>
#include <euclid/dto/ens/SetSubscriptionFilterRequest.h>
#include <euclid/dto/ens/SetSubscriptionStatusRequest.h>
#include <euclid/dto/ens/UnsubscribeRequest.h>
#include <euclid/dto/ens/UpdateMessageBodyRequest.h>

namespace Euclid::ENS {

    using namespace boost::beast::http;

    /**
     * @brief ENS service server listening on a Unix domain socket.
     *
     * Receives HTTP requests forwarded by the gateway and dispatches them
     * to per-action handler methods.
     *
     * @author jensvogt47\@gmail.com
     */
    class EnsServer final : public Core::HttpActionServer {
    public:

        /**
         * @brief Constructs the server.
         *
         * Also starts the background task that periodically resets messages whose visibility
         * timeout has expired back to status "INITIAL" so they become receivable again.
         *
         * @param socketPath Unix domain socket path to listen on.
         * @param threads    Number of io_context worker threads.
         */
        explicit EnsServer(std::string socketPath, int threads = 2);

        /**
         * @brief Cancels the background visibility timeout task.
         */
        ~EnsServer() override;

    protected:

        /**
         * @brief Dispatch the request.
         *
         * @param req HTTP request
         * @return HTTP response
         */
        [[nodiscard]]
        response<string_body> DispatchAction(const request<string_body> &req) override;

    private:

        /**
         * @brief Id of the periodic task that resets expired-visibility messages, used to cancel
         * it on destruction.
         */
        std::string _resetMessagesTaskId;

        /**
         * @brief Id of the periodic task that recounts every topic's counters, used to cancel it
         * on destruction. Only the instance that claims the run does the work - see
         * Database::ClaimPeriodicRun().
         */
        std::string _recountTaskId;

        /**
         * @brief Id of the periodic task that sends the email outbox - see SendDueEmails().
         */
        std::string _emailTaskId;

        /**
         * @brief Set while a run of that task is sending, so that the next firing does not start
         * a second one alongside it.
         */
        std::atomic<bool> _sendingEmails{false};
    };

}// namespace Euclid::EQS