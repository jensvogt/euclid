// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include <euclid/cli/ens/EnsCli.h>

// C++ includes
#include <algorithm>
#include <cctype>
#include <limits>
#include <map>

namespace Euclid::CLI {

    namespace po = boost::program_options;

    namespace {

        // Seconds, or a number with a unit: 90m, 36h, 14d. Nothing cleverer - a period is one
        // number and one unit, and anybody who wants a fortnight can write 14d rather than count
        // it out in seconds. Plus the one value that is not a length at all, -1.
        bool parseRetentionPeriod(const std::string &text, long &seconds) {

            if (text.empty()) return false;

            // "forever", spelled the way the API takes it. Accepted only on its own: "-1d" is not a
            // duration and not forever either, and reading it as one would be a guess.
            if (text == "-1" || text == "forever" || text == "never") {
                seconds = -1;
                return true;
            }

            long multiplier = 1;
            std::string digits = text;
            switch (const char last = text.back()) {
                case 's':
                case 'm':
                case 'h':
                case 'd':
                    multiplier = last == 's' ? 1 : last == 'm' ? 60 : last == 'h' ? 3600 : 86400;
                    digits = text.substr(0, text.size() - 1);
                    break;
                default:
                    break;
            }
            if (digits.empty() || digits.find_first_not_of("0123456789") != std::string::npos) return false;

            try {
                seconds = std::stol(digits) * multiplier;
            } catch (const std::exception &) {
                return false;
            }
            return seconds >= 0;
        }

        // Bytes, or a number with a unit: 512k, 2M, 1G. Binary multiples, because the limit this
        // parses sits beside a default of 1024*1024 - an operator who writes 1M means that number,
        // not 1000000. Zero and negatives are refused here rather than sent: a topic that accepts
        // nothing is a mistake, and saying so costs no round trip.
        bool parseByteSize(const std::string &text, long &bytes) {

            if (text.empty()) return false;

            long multiplier = 1;
            std::string digits = text;
            switch (const char last = text.back()) {
                case 'b':
                case 'B':
                case 'k':
                case 'K':
                case 'm':
                case 'M':
                case 'g':
                case 'G':
                    multiplier = last == 'b' || last == 'B'
                                     ? 1
                                     : last == 'k' || last == 'K'
                                     ? 1024
                                     : last == 'm' || last == 'M'
                                     ? 1024 * 1024
                                     : 1024 * 1024 * 1024;
                    digits = text.substr(0, text.size() - 1);
                    break;
                default:
                    break;
            }
            if (digits.empty() || digits.find_first_not_of("0123456789") != std::string::npos) return false;

            try {
                const long value = std::stol(digits);
                // Checked before multiplying rather than after: "99999999999G" overflows silently
                // and would arrive at the server as whatever the wrap happened to produce.
                if (value > std::numeric_limits<long>::max() / multiplier) return false;
                bytes = value * multiplier;
            } catch (const std::exception &) {
                return false;
            }
            return bytes > 0;
        }

    }// namespace

    namespace {

        /**
         * @brief Resolves a value that may be given literally or as "file://path", in which case it is read from the referenced file instead.
         */
        std::string ResolveFileOrLiteral(const std::string &value) {
            constexpr std::string_view prefix = "file://";
            if (!value.starts_with(prefix)) {
                return value;
            }
            const std::string path = value.substr(prefix.size());
            const std::ifstream in(path);
            if (!in.is_open()) {
                throw std::runtime_error("could not open file '" + path + "'");
            }
            std::ostringstream buffer;
            buffer << in.rdbuf();
            return buffer.str();
        }

        /**
         * @brief A subscription filter, given as JSON or "file://path": attribute name to regular expression.
         */
        std::map<std::string, std::string> ParseFilter(const std::string &value) {
            const auto json = Core::ParseJsonString(ResolveFileOrLiteral(value));
            if (!json.is_object()) throw std::runtime_error("--filter must be a JSON object of attribute name to regular expression");
            std::map<std::string, std::string> filter;
            for (const auto &entry: json.as_object()) {
                if (!entry.value().is_string()) {
                    throw std::runtime_error("the filter pattern for attribute '" + std::string(entry.key()) + "' must be a string");
                }
                filter.emplace(entry.key(), entry.value().as_string());
            }
            return filter;
        }

    }// namespace

    EnsCli::EnsCli(std::string endpoint, Credentials::Entry authentication, const bool pretty, std::string caCertPath) : _endpoint(std::move(endpoint)), _authentication(std::move(authentication)), _pretty(pretty), _caCertPath(std::move(caCertPath)) {}

    /**
     * @brief Every action this module takes, with the one-line summary each is listed by.
     *
     * @par
     * A table rather than an initializer inside the help branch, because two things read
     * it now: "help", and tab completion. An action listed in one and not the other is an
     * action somebody cannot find.
     */
    const std::vector<std::pair<std::string, std::string> > &EnsCli::Actions() {
        static const std::vector<std::pair<std::string, std::string> > kActions = {
                {"add-topic-tag", "Adds a tag to a topic"},
                {"create-topic", "Create a new topic"},
                {"delete-topic", "Delete an existing topic"},
                {"delete-topic-tag", "Deletes a tag from a topic"},
                {"exists-topic", "Whether a topic exists; exit 0 yes, 1 no, 2 could not tell"},
                {"get-message", "Show one message, by its id"},
                {"get-message-attribute", "Returns a message attribute"},
                {"get-message-count", "Returns the number of messages in a topic"},
                {"get-topic", "Show one topic's definition and counters"},
                {"get-topic-count", "Count topics, optionally by name prefix or regex"},
                {"get-topic-ern", "Returns the ERN for a topic"},
                {"get-topic-metadata", "Returns the metadata of a topics"},
                {"list-emails", "Lists the emails a topic's EMAIL subscriptions have not sent yet, or could not"},
                {"list-messages", "List available messages"},
                {"list-subscriptions", "Lists the subscriptions of a topic"},
                {"list-topics", "List all available topics"},
                {"publish-message", "Publish a message to a topic"},
                {"purge-all-topic", "Purge all topics by deleting all messages"},
                {"purge-topic", "Purge a topic by deleting all messages"},
                {"resend-messages", "Hands what a topic still holds to its subscribers again"},
                {"set-message-attribute", "Sets the value of a message attribute"},
                {"set-topic-max-message-length", "Sets the largest message a topic accepts"},
                {"set-topic-retention", "Sets how long a topic keeps the messages published to it"},
                {"set-subscription-filter", "Delivers only messages with matching attributes to a subscription"},
                {"set-subscription-status", "Switches a subscription's delivery on or off without deleting it"},
                {"set-topic-delete-after-delivery", "Sets whether a topic deletes a message once every subscriber has it"},
                {"set-topic-tag", "Sets the value of an existing topic tag"},
                {"start-topic", "Starts delivering to a topic's subscribers, handing over what it held"},
                {"stop-topic", "Stops delivering to a topic's subscribers; publishes are still stored"},
                {"subscribe", "Subscribes an EQS queue, an ESM bucket or an email address to a topic"},
                {"unsubscribe", "Deletes a subscription"},
                {"update-message-body", "Replaces the body of a message already published to a topic"},
        };
        return kActions;
    }

    int EnsCli::getMessage(const std::vector<std::string> &args) const {
        po::options_description desc("get message options", kHelpLineLength);
        desc.add_options()
                ("message-id,m", po::value<std::string>()->required(), "id of the message");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("ens", "get-message", "--message-id <id>",
                                   "Shows one message as JSON: its body, its attributes, which topic it belongs to, its "
                                   "status and the timestamps that go with it.\n\n"
                                   "The same description \"list-messages\" gives of each of its own, for one message.\n\n"
                                   "By message id, not by receipt handle: a receipt handle belongs to one delivery and is void "
                                   "once that delivery's claim has expired, while the id names the message for as long as it "
                                   "exists - and asking about a message is something one does after the fact.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << std::endl << std::endl << desc << std::endl;
            return 1;
        }

        Dto::ENS::GetMessageRequest request;
        request.messageId = vm["message-id"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("ens", "get-message", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: get-message failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EnsCli::getTopic(const std::vector<std::string> &args) const {
        po::options_description desc("get topic options", kHelpLineLength);
        desc.add_options()
                ("topic,t", po::value<std::string>()->required(), "topic name; a full ERN also works and is what reaches another namespace");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("ens", "get-topic", "--topic <name|ern>",
                                   "Shows one topic as JSON: its ERN, owner, retention, its tags, how many messages it holds and how many have been published through it.\n\n"
                                   "The same description \"list-topics\" gives of each of its own, for one topic asked for by "
                                   "name - so what a listing shows and what this shows cannot drift apart.\n\n"
                                   "A name is resolved in the session's own account and namespace; an ERN names one topic in "
                                   "the installation and is what reaches another namespace's.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << std::endl << std::endl << desc << std::endl;
            return 1;
        }

        // Sent as whichever of the two it is: the server resolves a name against the caller's own
        // account and namespace, and a name put in the ERN field would simply not be found.
        const auto topic = vm["topic"].as<std::string>();
        Dto::ENS::GetTopicRequest request;
        if (topic.starts_with("ern:")) {
            request.ern = topic;
        } else {
            request.name = topic;
        }

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("ens", "get-topic", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: get-topic failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EnsCli::process(const std::string &action, const std::vector<std::string> &args) const {
        if (action == "help" || action == "--help" || action == "-h") {
            return PrintModuleHelp("ens", Actions());
        }
        if (action == "create-topic") {
            return createTopic(args);
        }
        if (action == "list-topics") {
            return listTopics(args);
        }
        if (action == "get-topic-count") {
            return getTopicCount(args);
        }
        if (action == "get-topic") return getTopic(args);
        if (action == "get-message") return getMessage(args);
        if (action == "exists-topic") return existsTopic(args);
        if (action == "get-topic-ern") {
            return getTopicErn(args);
        }
        if (action == "get-topic-metadata") {
            return getTopicMetadata(args);
        }
        if (action == "publish-message") {
            return publishMessage(args);
        }
        if (action == "purge-topic") {
            return purgeTopic(args);
        }
        if (action == "purge-all-topic") {
            return purgeAllTopic(args);
        }
        if (action == "add-topic-tag") {
            return addTopicTag(args);
        }
        if (action == "set-topic-tag") {
            return setTopicTag(args);
        }
        if (action == "delete-topic-tag") {
            return deleteTopicTag(args);
        }
        if (action == "set-topic-retention") {
            return setTopicRetention(args);
        }
        if (action == "set-topic-max-message-length") {
            return setTopicMaxMessageLength(args);
        }
        if (action == "set-topic-delete-after-delivery") {
            return setTopicDeleteAfterDelivery(args);
        }
        if (action == "resend-messages") {
            return resendMessages(args);
        }
        if (action == "start-topic") {
            return setTopicDelivering(args, true);
        }
        if (action == "stop-topic") {
            return setTopicDelivering(args, false);
        }
        if (action == "delete-topic") {
            return deleteTopic(args);
        }
        if (action == "list-messages") {
            return listMessages(args);
        }
        if (action == "get-message-count") {
            return getMessageCount(args);
        }
        if (action == "get-message-attribute") {
            return getMessageAttribute(args);
        }
        if (action == "update-message-body") {
            return updateMessageBody(args);
        }
        if (action == "set-message-attribute") {
            return setMessageAttribute(args);
        }
        if (action == "add-topic-tag") {
            return addTopicTag(args);
        }
        if (action == "set-topic-tag") {
            return setTopicTag(args);
        }
        if (action == "delete-topic-tag") {
            return deleteTopicTag(args);
        }
        if (action == "subscribe") {
            return subscribe(args);
        }
        if (action == "unsubscribe") {
            return unsubscribe(args);
        }
        if (action == "set-subscription-filter") {
            return setSubscriptionFilter(args);
        }
        if (action == "set-subscription-status") {
            return setSubscriptionStatus(args);
        }
        if (action == "list-emails") {
            return listEmails(args);
        }
        if (action == "list-subscriptions") {
            return listSubscriptions(args);
        }
        std::cerr << "error: unknown ENS action '" << action << "'\n";
        return 1;
    }

    int EnsCli::createTopic(const std::vector<std::string> &args) const {
        po::options_description desc("create topic options", kHelpLineLength);
        desc.add_options()
                ("name,n", po::value<std::string>()->required(), "name")
                ("max-length,l", po::value<long>()->default_value(1024 * 1024), "maximal message length");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("ens", "create-topic", "--name <name> [--max-length <value>]",
                                   "Creates a new ENS topic with the given name, max message length. Max message length defaults to 1MB.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << std::endl << std::endl << desc << std::endl;
            return 1;
        }

        Dto::ENS::CreateTopicRequest request;
        request.name = vm["name"].as<std::string>();
        request.maxMessageLength = vm["max-length"].as<long>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("ens", "create-topic", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: create-topic failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EnsCli::listMessages(const std::vector<std::string> &args) const {
        po::options_description desc("lists a topic's messages without receiving them", kHelpLineLength);
        desc.add_options()
                ("topic,t", po::value<std::string>()->required(), "topic name; a full ERN also works and is what reaches another namespace")
                ("page-size,s", po::value<long>()->default_value(10), "page size")
                ("page-index,i", po::value<long>()->default_value(0), "page index")
                ("sort-column,c", po::value<std::string>()->default_value("created"), "sort column")
                ("sort-direction,d", po::value<std::string>()->default_value("asc"), "sort direction");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("ens", "list-messages", "--topic <name|ern> [--page-size <n>] [--page-index <n>] [--sort-column <column>] [--sort-direction <direction>]",
                                   "Lists a topic's messages without receiving them, i.e. without changing their status. Paginated: page-size defaults to 10, page-index to 0, sort-column to \"created\""
                                   "and sort-direction to \"asc\".",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << std::endl << std::endl << desc << std::endl;
            return 1;
        }

        Dto::ENS::ListMessagesRequest request;
        request.topicErn = vm["topic"].as<std::string>();
        request.pageSize = vm["page-size"].as<long>();
        request.pageIndex = vm["page-index"].as<long>();
        request.sortColumn = vm["sort-column"].as<std::string>();
        request.sortDirection = vm["sort-direction"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("ens", "list-messages", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: list-messages failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EnsCli::existsTopic(const std::vector<std::string> &args) const {

        po::options_description desc("exists topic options", kHelpLineLength);
        desc.add_options()("topic,t", po::value<std::string>()->required(), "topic name or ERN");

        if (IsHelpRequest(args)) {
            PrintActionHelp("ens", "exists-topic", "--topic <name>",
                            "Answers whether a topic exists as an exit code, for use in a script: 0 if it "
                            "exists, 1 if it does not, 2 if the question could not be answered at all - an "
                            "expired session, an unreachable gateway, a refused permission. Writes \"true\" "
                            "or \"false\" to stdout and nothing else. Use as: "
                            "if euclid-cli ens exists-topic -t mine; then ...",
                            desc);
            return Exists::kYes;
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            // A missing --topic is not "the topic is absent", it is a broken command line.
            return Exists::Unknown("exists-topic", ex.what());
        }

        Dto::ENS::GetTopicErnRequest request;
        request.name = vm["topic"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("ens", "get-topic-ern", boost::json::value_from(request));
            return Exists::FromLookup("exists-topic", response.statusCode, response.IsSuccess(), response.body);
        } catch (const std::exception &ex) {
            return Exists::Unknown("exists-topic", ex.what());
        }
    }

    int EnsCli::getTopicErn(const std::vector<std::string> &args) const {
        po::options_description desc("get topic ern options", kHelpLineLength);
        desc.add_options()("name,n", po::value<std::string>()->required(), "name");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("ens", "get-topic-ern", "--name <name>",
                                   "Resolves the Euclid resource name (ERN) of a topic by its name.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << std::endl << std::endl << desc << std::endl;
            return 1;
        }

        Dto::ENS::GetTopicErnRequest request;
        request.name = vm["name"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("ens", "get-topic-ern", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: get-topic-ern failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EnsCli::listTopics(const std::vector<std::string> &args) const {
        po::options_description desc("list topics options", kHelpLineLength);
        desc.add_options()
                ("prefix,p", po::value<std::string>(), "queue name prefix")
                ("page-size,s", po::value<long>()->default_value(-1), "page size")
                ("page-index,i", po::value<long>()->default_value(-1), "page index")
                ("sort-column,c", po::value<std::string>()->default_value("name"), "sort column")
                ("sort-direction,d", po::value<std::string>()->default_value("asc"), "sort direction");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("ens", "list-topics", "[--prefix <prefix>] [--page-size <n>] [--page-index <n>] [--sort-column <column>] [--sort-direction <direction>]",
                                   "Lists ENS queues, optionally filtered by name prefix and paginated.. Paginated: pageSize defaults to 10, pageIndex to 0,"
                                   " sortColumn to \"name\" and sortDirection to \"asc\".",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << std::endl << std::endl << desc << std::endl;
            return 1;
        }

        Dto::ENS::ListTopicsRequest request;
        request.pageSize = vm["page-size"].as<long>();
        request.pageIndex = vm["page-index"].as<long>();
        request.sortColumn = vm["sort-column"].as<std::string>();
        request.sortDirection = vm["sort-direction"].as<std::string>();
        if (vm.contains("prefix")) {
            request.prefix = vm["prefix"].as<std::string>();
        }

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("ens", "list-topics", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: list-topics failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EnsCli::getTopicCount(const std::vector<std::string> &args) const {
        po::options_description desc("get topic count options", kHelpLineLength);
        desc.add_options()
                ("prefix,p", po::value<std::string>(), "only count topics whose name starts with this")
                ("regex,r", po::value<std::string>(), "only count topics whose name matches this regular expression (MongoDB/PCRE syntax), "
                 "anywhere in the name unless anchored with ^ or $; not together with --prefix");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("ens", "get-topic-count", "[--prefix <prefix> | --regex <pattern>]",
                                   "Counts the topics of the session's account and namespace, optionally only those whose name starts "
                                   "with a prefix or matches a regular expression. Prints {count}, with the filter echoed back as prefix "
                                   "and matchType, because a bare number does not say what it counted.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << std::endl << std::endl << desc << std::endl;
            return 1;
        }

        if (vm.contains("prefix") && vm.contains("regex")) {
            // One search text per request: the server reads the pattern from the same field.
            std::cerr << "error: --prefix and --regex cannot be combined; anchor the expression instead: --regex '^prefix...'" << std::endl;
            return 1;
        }

        // The count list-topics already answers with: its total is the server counting the topics
        // the filter matches, independent of the page. One topic per page rather than none, since
        // a page size of zero means "no paging" and would send every topic back.
        Dto::ENS::ListTopicsRequest request;
        request.pageSize = 1;
        request.pageIndex = 0;
        if (vm.contains("prefix")) {
            request.prefix = vm["prefix"].as<std::string>();
        }
        if (vm.contains("regex")) {
            request.prefix = vm["regex"].as<std::string>();
            request.matchType = "regex";
        }

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("ens", "list-topics", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: get-topic-count failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }

            const auto *answer = response.body.if_object();
            const auto *total = answer ? answer->if_contains("total") : nullptr;
            if (total == nullptr || !total->is_number()) {
                std::cerr << "error: get-topic-count: the server's answer carries no total: " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }

            boost::json::object result;
            if (const auto *metadata = answer->if_contains("metadata")) result["metadata"] = *metadata;
            if (!request.prefix.empty()) {
                result["prefix"] = request.prefix;
                result["matchType"] = request.matchType.empty() ? "prefix" : request.matchType;
            }
            result["count"] = total->to_number<std::int64_t>();
            Core::WriteJson(std::cout, result, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EnsCli::purgeTopic(const std::vector<std::string> &args) const {
        po::options_description desc("purge topic options", kHelpLineLength);
        desc.add_options()
                ("topic,t", po::value<std::string>()->required(), "topic name; a full ERN also works and is what reaches another namespace");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("ens", "purge-topic", "--topic <name|ern>",
                                   "Deletes all messages from a ENS topic identified by its Euclid resource name (ERN).",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << std::endl << std::endl << desc << std::endl;
            return 1;
        }

        Dto::ENS::PurgeTopicRequest request;
        request.ern = vm["topic"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            if (const HttpResponse response = client.Post("ens", "purge-topic", boost::json::value_from(request)); !response.IsSuccess()) {
                std::cerr << "error: purge-topic failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EnsCli::purgeAllTopic(const std::vector<std::string> &args) const {
        po::options_description desc("purge all topics options", kHelpLineLength);
        desc.add_options()
                ("region,r", po::value<std::string>()->required(), "region")
                ("accountId,a", po::value<std::string>()->required(), "account ID")
                ("namespace,n", po::value<std::string>(), "name space");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("ens", "purge-all-topics", "--region <region> --accountId <accountId> --namespace <namespace>",
                                   "Deletes all messages from every ENS topic in the given region, account and namespace. If no namespace is specified "
                                   "purges all topics of the region/accountId.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << std::endl << std::endl << desc << std::endl;
            return 1;
        }

        Dto::ENS::PurgeAllTopicsRequest request;
        request.region = vm["region"].as<std::string>();
        request.accountId = vm["accountId"].as<std::string>();
        if (vm.contains("namespace")) {
            request.nameSpace = vm["namespace"].as<std::string>();
        }

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            if (const HttpResponse response = client.Post("ens", "purge-all-topics", boost::json::value_from(request)); !response.IsSuccess()) {
                std::cerr << "error: purge-all-topics failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EnsCli::getTopicMetadata(const std::vector<std::string> &args) const {
        po::options_description desc("returns the metadata of a topic", kHelpLineLength);
        desc.add_options()("topic,t", po::value<std::string>()->required(), "topic name; a full ERN also works and is what reaches another namespace");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("ens", "get-topic-metadata", "--topic <name|ern>",
                                   "Shows the metadata of a topic, i.e. region, accountId, namespace, size, number of messages.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << std::endl << std::endl << desc << std::endl;
            return 1;
        }

        Dto::ENS::GetTopicMetadataRequest request;
        request.ern = vm["topic"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("ens", "get-topic-metadata", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: get-topic-metadata failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EnsCli::deleteTopic(const std::vector<std::string> &args) const {
        po::options_description desc("delete topic options", kHelpLineLength);
        desc.add_options()("topic,t", po::value<std::string>()->required(), "topic name; a full ERN also works and is what reaches another namespace");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("ens", "delete-topic", "--topic <name|ern>",
                                   "Deletes an ENS topic identified by its ERN.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << std::endl << std::endl << desc << std::endl;
            return 1;
        }

        Dto::ENS::DeleteTopicRequest request;
        request.ern = vm["topic"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            if (const HttpResponse response = client.Post("ens", "delete-topic", boost::json::value_from(request)); !response.IsSuccess()) {
                std::cerr << "error: delete-topic failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EnsCli::publishMessage(const std::vector<std::string> &args) const {
        po::options_description desc("publish message options", kHelpLineLength);
        desc.add_options()
                ("topic,t", po::value<std::string>()->required(), "topic name; a full ERN also works and is what reaches another namespace")
                ("body,b", po::value<std::string>()->required(), "message body")
                ("attributes,a", po::value<std::string>(), "message attributes");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("ens", "publish-message", "--topic <name|ern> --body <body|file://path> [--attributes <json|file://path>]",
                                   "Sends a message to an ENS topic. If --body starts with 'file://', the message "
                                   "body is read from the referenced file instead of being taken literally. The optional --attributes value sets the message "
                                   "attributes as a JSON object mapping attribute name to {\"type\": <int|long|double|float|bool|string|binary>, \"value\": <value>}, "
                                   "given either literally or via 'file://path' to a file containing the JSON.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << std::endl << std::endl << desc << std::endl;
            return 1;
        }

        Dto::ENS::PublishMessageRequest request;
        request.ern = vm["topic"].as<std::string>();

        try {
            request.body = ResolveFileOrLiteral(vm["body"].as<std::string>());
            if (vm.contains("attributes")) {
                const std::string attributesJson = ResolveFileOrLiteral(vm["attributes"].as<std::string>());
                for (const boost::json::value attributesValue = Core::ParseJsonString(attributesJson); const auto &attribute: attributesValue.as_object()) {
                    request.attributes.emplace(attribute.key(), boost::json::value_to<Dto::COM::Variant>(attribute.value()));
                }
            }
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("ens", "publish-message", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: publish-message failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EnsCli::getMessageCount(const std::vector<std::string> &args) const {
        po::options_description desc("returns the message count", kHelpLineLength);
        desc.add_options()
                ("topic,t", po::value<std::string>()->required(), "topic name; a full ERN also works and is what reaches another namespace");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("ens", "get-message-count", "--topic <name|ern>",
                                   "Returns the message counter, like available, send, resend.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << std::endl << std::endl << desc << std::endl;
            return 1;
        }

        Dto::ENS::GetMessageCountRequest request;
        request.ern = vm["topic"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("ens", "get-message-count", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: get-message-count failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EnsCli::getMessageAttribute(const std::vector<std::string> &args) const {
        po::options_description desc("returns a message attribute by name", kHelpLineLength);
        desc.add_options()
                ("message-id,m", po::value<std::string>()->required(), "message ID")
                ("key,k", po::value<std::string>()->required(), "attribute key");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("ens", "get-message-attribute", "--message-id <messageId> --key <key>",
                                   "Returns a single message attribute by key.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << std::endl << std::endl << desc << std::endl;
            return 1;
        }

        Dto::ENS::GetMessageAttributeRequest request;
        request.messageId = vm["message-id"].as<std::string>();
        request.key = vm["key"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("ens", "get-message-attribute", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: get-message-attribute failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EnsCli::updateMessageBody(const std::vector<std::string> &args) const {
        po::options_description desc("update message body options", kHelpLineLength);
        desc.add_options()
                ("message-id,m", po::value<std::string>()->required(), "message ID")
                ("body,b", po::value<std::string>()->required(), "new message body");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("ens", "update-message-body", "--message-id <messageId> --body <body|file://path>",
                                   "Replaces the body of a message already published to a topic. The whole body is replaced, not part of it. "
                                   "If --body starts with 'file://', the new body is read from the referenced file instead of being "
                                   "taken literally. This changes the copy ENS holds - what list-messages and get-message answer with, and "
                                   "what resend-messages would send. The copies subscribers already received left when the message was "
                                   "published and are not changed by this. The topic's maximum message length applies as it does to "
                                   "publish-message. Answers with the message ID, the topic, the new size, the size it replaced and the new "
                                   "content type.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << std::endl << std::endl << desc << std::endl;
            return 1;
        }

        Dto::ENS::UpdateMessageBodyRequest request;
        request.messageId = vm["message-id"].as<std::string>();

        try {
            request.body = ResolveFileOrLiteral(vm["body"].as<std::string>());

            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("ens", "update-message-body", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: update-message-body failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EnsCli::setMessageAttribute(const std::vector<std::string> &args) const {
        po::options_description desc("sets the value of a message attribute", kHelpLineLength);
        desc.add_options()
                ("message-id,m", po::value<std::string>()->required(), "message ID")
                ("key,k", po::value<std::string>()->required(), "attribute key")
                ("value,v", po::value<std::string>()->required(), "attribute value")
                ("type,t", po::value<std::string>(), "attribute type");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("ens", "set-message-attribute", "--message-id <messageId> --key <key> --value <value>",
                                   "Sets the value of a single message attribute. If the attributes does not exist yet, it will be created; "
                                   "if it exists already the value will be set. The type can be one of int, long, double, float, bool, string, binary. "
                                   "The type defaults to string.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << std::endl << std::endl << desc << std::endl;
            return 1;
        }

        Dto::ENS::SetMessageAttributeRequest request;
        request.messageId = vm["message-id"].as<std::string>();
        request.key = vm["key"].as<std::string>();
        request.value = optionToVariant(vm["value"].as<std::string>(), vm["type"].empty() ? "string" : vm["type"].as<std::string>());

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("ens", "set-message-attribute", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: set-message-attribute failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EnsCli::addTopicTag(const std::vector<std::string> &args) const {
        po::options_description desc("add topic tag options", kHelpLineLength);
        desc.add_options()
                ("topic,t", po::value<std::string>()->required(), "topic name; a full ERN also works and is what reaches another namespace")
                ("key,k", po::value<std::string>()->required(), "tag key")
                ("value,v", po::value<std::string>()->required(), "tag value");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("ens", "add-topic-tag", "--topic <name|ern> --key <value> --value <value>",
                                   "Adds a tag to a topic.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << std::endl << std::endl << desc << std::endl;
            return 1;
        }

        Dto::ENS::AddTopicTagRequest request;
        request.ern = vm["topic"].as<std::string>();
        request.key = vm["key"].as<std::string>();
        request.value = vm["value"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            if (const HttpResponse response = client.Post("ens", "add-topic-tag", boost::json::value_from(request)); !response.IsSuccess()) {
                std::cerr << "error: add-topic-tag failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EnsCli::setTopicTag(const std::vector<std::string> &args) const {
        po::options_description desc("set topic tag options", kHelpLineLength);
        desc.add_options()
                ("topic,t", po::value<std::string>()->required(), "topic name; a full ERN also works and is what reaches another namespace")
                ("key,k", po::value<std::string>()->required(), "tag key")
                ("value,v", po::value<std::string>()->required(), "tag value");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("ens", "set-topic-tag", "--topic <name|ern> --key <value> --value <value>",
                                   "Sets the value of a topic tag. The topic tag must exist already, otherwise an error is returned.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << std::endl << std::endl << desc << std::endl;
            return 1;
        }

        Dto::ENS::SetTopicTagRequest request;
        request.ern = vm["topic"].as<std::string>();
        request.key = vm["key"].as<std::string>();
        request.value = vm["value"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            if (const HttpResponse response = client.Post("ens", "set-topic-tag", boost::json::value_from(request)); !response.IsSuccess()) {
                std::cerr << "error: set-topic-tag failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EnsCli::setTopicRetention(const std::vector<std::string> &args) const {
        po::options_description desc("set topic retention options", kHelpLineLength);
        desc.add_options()
                ("topic,t", po::value<std::string>()->required(), "topic name; a full ERN also works and is what reaches another namespace")
                ("retention-period,r", po::value<std::string>()->required(),
                 "how long to keep a published message: seconds, or a duration such as 14d, 36h or 90m; "
                 "0 follows the installation default; -1 (or 'forever') never removes it");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("ens", "set-topic-retention", "--topic <name|ern> --retention-period <duration>",
                                   "Sets how long messages published to a topic are kept. Published messages are not "
                                   "consumed the way queue messages are - a topic fans them out and keeps what was "
                                   "published - so without a retention period they would stay forever, and every "
                                   "topic shares one collection. "
                                   "The period applies to messages published afterwards: the ones already stored keep "
                                   "the expiry they were given when they were published. A period of 0 means the topic "
                                   "has none of its own and follows euclid.modules.ens.retention-period, which is where "
                                   "every topic starts out and which defaults to 14 days. "
                                   "A period of -1, also spelled 'forever', stores each message with no expiry at all, "
                                   "so nothing ever removes it; that topic then grows without limit, and only "
                                   "purge-topic empties it.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << std::endl << std::endl << desc << std::endl;
            return 1;
        }

        long seconds = 0;
        if (const auto given = vm["retention-period"].as<std::string>(); !parseRetentionPeriod(given, seconds)) {
            std::cerr << "error: --retention-period has to be a number of seconds, a duration like 14d, 36h or 90m, "
                    "or -1 ('forever') to keep messages indefinitely, and was '"
                    << given << "'\n";
            return 1;
        }

        Dto::ENS::SetTopicRetentionRequest request;
        request.ern = vm["topic"].as<std::string>();
        request.retentionPeriod = seconds;

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("ens", "set-topic-retention", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: set-topic-retention failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EnsCli::setTopicMaxMessageLength(const std::vector<std::string> &args) const {
        po::options_description desc("set topic max message length options", kHelpLineLength);
        desc.add_options()
                ("topic,t", po::value<std::string>()->required(), "topic name; a full ERN also works and is what reaches another namespace")
                ("max-length,m", po::value<std::string>()->required(),
                 "the largest message the topic accepts: bytes, or a size such as 512k, 2M or 1G");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("ens", "set-topic-max-message-length", "--topic <name|ern> --max-length <size>",
                                   "Sets the largest message a topic accepts, which create-topic set to 1M and which "
                                   "this is the only way to change afterwards. A publish-message whose body is larger "
                                   "is refused with HTTP 400, naming both the size sent and the limit; the body alone "
                                   "is measured, which is the same number get-topic-metadata reports as 'size'. "
                                   "It applies to what is published from here on: a message already in the topic was "
                                   "accepted under the rule in force when it arrived, and lowering the limit neither "
                                   "re-checks nor removes it. "
                                   "The size has to be positive - a topic that accepts nothing is a mistake rather than "
                                   "a configuration, and stop-topic is what says 'take nothing for now', reversibly.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << std::endl << std::endl << desc << std::endl;
            return 1;
        }

        long bytes = 0;
        if (const auto given = vm["max-length"].as<std::string>(); !parseByteSize(given, bytes)) {
            std::cerr << "error: --max-length has to be a positive number of bytes or a size like 512k, 2M or 1G, and was '"
                    << given << "'\n";
            return 1;
        }

        Dto::ENS::SetTopicMaxMessageLengthRequest request;
        request.ern = vm["topic"].as<std::string>();
        request.maxMessageLength = bytes;

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("ens", "set-topic-max-message-length", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: set-topic-max-message-length failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EnsCli::setTopicDeleteAfterDelivery(const std::vector<std::string> &args) const {

        po::options_description desc("set topic delete after delivery options", kHelpLineLength);
        desc.add_options()
                ("topic,t", po::value<std::string>()->required(), "topic name; a full ERN also works and is what reaches another namespace")
                ("enabled,e", po::value<bool>()->required(),
                 "true to delete each message once every subscription has it, false to keep it for the retention period");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("ens", "set-topic-delete-after-delivery", "--topic <name|ern> --enabled <true|false>",
                                   "Sets whether a topic deletes each message as soon as it has been handed to every "
                                   "subscription, instead of keeping it for its retention period. Off for every topic "
                                   "until it is turned on here, which is how topics have always behaved. "
                                   "Handed to means the fan-out: one event per subscription, written to the event bus, "
                                   "which keeps it until EQS has made it a queue message. A message held while the topic "
                                   "is stopped is deleted when start-topic delivers it. A message on a topic with no "
                                   "subscription is kept either way - it has been handed to nobody. "
                                   "What a topic deletes is gone for resend-messages too, which is the price of the space "
                                   "it saves. It applies to what is published from here on; messages the topic already "
                                   "holds stay until their retention runs out.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << std::endl << std::endl << desc << std::endl;
            return 1;
        }

        Dto::ENS::SetTopicDeleteAfterDeliveryRequest request;
        request.ern = vm["topic"].as<std::string>();
        request.deleteAfterDelivery = vm["enabled"].as<bool>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("ens", "set-topic-delete-after-delivery", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: set-topic-delete-after-delivery failed (HTTP " << response.statusCode << "): "
                        << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EnsCli::resendMessages(const std::vector<std::string> &args) const {

        po::options_description desc("resend messages options", kHelpLineLength);
        desc.add_options()
                ("topic,t", po::value<std::string>()->required(), "topic name; a full ERN also works and is what reaches another namespace")
                ("message-id,m", po::value<std::string>()->default_value(""), "resend only this message, as list-messages reports its id")
                ("async", po::bool_switch()->default_value(false), "return at once and resend in the background; for topics holding more messages than one request can hand over");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("ens", "resend-messages", "--topic <name|ern> [--message-id <id>] [--async]",
                                   "Hands what the topic still holds to its subscribers again - oldest first, each with the "
                                   "payload, attributes and priority it was published with. A topic keeps what was published "
                                   "to it for its retention period, and once a subscriber has consumed the queue message that "
                                   "record is the only copy left; this is the way back to it for a subscriber that was down, "
                                   "that subscribed after the fact, or that acknowledged something it then failed to process. "
                                   "Every subscriber receives them again, not just the one that missed them, so a resend on a "
                                   "busy topic is worth narrowing with --message-id. Messages held because the topic was "
                                   "stopped are not resent - they have never been delivered at all, and 'ens start-topic' is "
                                   "what releases them - but they are counted, so a non-zero 'held' in the answer says to run "
                                   "it. Give --async for a topic holding more messages than one request can hand over: the "
                                   "request is answered at once with how many were found, and the resending carries on in the "
                                   "background. The answer then says what was started rather than what was done, so 'resent' "
                                   "and 'held' are not in it - watch the module log for the finished line. --async cannot be "
                                   "combined with --message-id, which is one delivery and is always done inline.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << std::endl << std::endl << desc << std::endl;
            return 1;
        }

        const auto messageId = vm["message-id"].as<std::string>();
        const auto async = vm["async"].as<bool>();

        // Refused here as well as by the server, so the caller is told before a round trip rather
        // than after one.
        if (async && !messageId.empty()) {
            std::cerr << "error: --async resends a whole topic; --message-id is one delivery and is always done inline" << std::endl;
            return 1;
        }

        boost::json::object request{{"ern", vm["topic"].as<std::string>()}};
        if (!messageId.empty()) {
            request["messageId"] = messageId;
        }
        if (async) request["async"] = true;

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("ens", "resend-messages", request);
            if (!response.IsSuccess()) {
                std::cerr << "error: resend-messages failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EnsCli::setTopicDelivering(const std::vector<std::string> &args, const bool delivering) const {

        const std::string action = delivering ? "start-topic" : "stop-topic";

        po::options_description desc(action + " options", kHelpLineLength);
        desc.add_options()("topic,t", po::value<std::string>()->required(),
                           "topic name; a full ERN also works and is what reaches another namespace");

        if (IsHelpRequest(args)) {
            return delivering
                       ? PrintActionHelp("ens", action, "--topic <name|ern>",
                                         "Starts delivering to a topic's subscribers again, and hands over what the topic "
                                         "held while it was stopped - oldest first, with the payload, attributes and "
                                         "priority each message was published with. Says how many that was. "
                                         "A topic that was already delivering is left as it is and releases nothing.",
                                         desc)
                       : PrintActionHelp("ens", action, "--topic <name|ern>",
                                         "Stops delivering to a topic's subscribers. Publishing carries on and the "
                                         "messages are stored as usual - they are simply held rather than handed on, and "
                                         "'ens start-topic' delivers them when the subscriber is ready for them. "
                                         "A held message expires like any other, so a topic left stopped for longer than "
                                         "its retention period loses what it was holding.",
                                         desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << std::endl << std::endl << desc << std::endl;
            return 1;
        }

        const boost::json::object request{{"ern", vm["topic"].as<std::string>()}};

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("ens", action, request);
            if (!response.IsSuccess()) {
                std::cerr << "error: " << action << " failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EnsCli::deleteTopicTag(const std::vector<std::string> &args) const {
        po::options_description desc("delete topic tag options", kHelpLineLength);
        desc.add_options()
                ("topic,t", po::value<std::string>()->required(), "topic name; a full ERN also works and is what reaches another namespace")
                ("key,k", po::value<std::string>()->required(), "tag key");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("ens", "delete-topic-tag", "--topic <name|ern> --key <value>",
                                   "Deletes a tag from a topic.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << std::endl << std::endl << desc << std::endl;
            return 1;
        }

        Dto::ENS::DeleteTopicTagRequest request;
        request.ern = vm["topic"].as<std::string>();
        request.key = vm["key"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            if (const HttpResponse response = client.Post("ens", "delete-topic-tag", boost::json::value_from(request)); !response.IsSuccess()) {
                std::cerr << "error: delete-topic-tag failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EnsCli::subscribe(const std::vector<std::string> &args) const {
        po::options_description desc("subscribe options", kHelpLineLength);
        desc.add_options()
                ("source-ern,s", po::value<std::string>()->required(), "source topic ERN")
                ("type,t", po::value<std::string>()->default_value("SQS"), "subscription type: SQS (an EQS queue), ESM (an ESM bucket) or EMAIL (an email address)")
                ("target-ern,q", po::value<std::string>()->required(), "target: an EQS queue name or ERN for SQS, an ESM bucket name or ERN for ESM, an email address for EMAIL")
                ("filter,f", po::value<std::string>(), "deliver only messages whose attributes match: a JSON object of attribute name to regular expression, or file://path");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("ens", "subscribe", "--source-ern <topicErn> --target-ern <queueErn|bucketErn|address> [--type SQS|ESM|EMAIL] [--filter <json|file://path>]",
                                   "Subscribes a target to a topic, so messages published to the topic are also delivered "
                                   "to the target. With --type SQS, the default, --target-ern is an EQS queue. With --type "
                                   "ESM it is an ESM bucket: every message is stored in it as an object named "
                                   "<topic>/<yyyy>/<mm>/<dd>/<messageId>.json, .xml or .txt, with the message's "
                                   "attributes; this needs esm:put-object on the bucket. With --type "
                                   "EMAIL it is an email address, and every message is sent to it as a plain-text email "
                                   "through the mail server configured under euclid.modules.ens.smtp - its subject is the "
                                   "message's 'subject' attribute, or the topic's name. EMAIL is refused unless the "
                                   "installation has email enabled, and for domains it does not allow. See list-emails "
                                   "for emails that are waiting or could not be sent. With --filter, only messages whose "
                                   "attributes match are delivered; see set-subscription-filter. Subscribing again without "
                                   "--filter keeps the filter there is.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << std::endl << std::endl << desc << std::endl;
            return 1;
        }

        Dto::ENS::SubscribeRequest request;
        request.sourceErn = vm["source-ern"].as<std::string>();
        request.type = vm["type"].as<std::string>();
        std::ranges::transform(request.type, request.type.begin(), [](const unsigned char c) { return static_cast<char>(std::toupper(c)); });
        request.targetErn = vm["target-ern"].as<std::string>();
        if (vm.contains("filter")) {
            try {
                request.filter = ParseFilter(vm["filter"].as<std::string>());
            } catch (const std::exception &ex) {
                std::cerr << "error: " << ex.what() << std::endl;
                return 1;
            }
        }

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("ens", "subscribe", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: subscribe failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EnsCli::unsubscribe(const std::vector<std::string> &args) const {
        po::options_description desc("unsubscribe options", kHelpLineLength);
        desc.add_options()
                ("subscription,s", po::value<std::string>()->required(), "subscription ERN");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("ens", "unsubscribe", "--subscription <ern>",
                                   "Deletes a subscription, identified by the ERN returned by euclid-cli-ens-subscribe(1). "
                                   "Deleting an ERN with no matching subscription is not an error.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << std::endl << std::endl << desc << std::endl;
            return 1;
        }

        Dto::ENS::UnsubscribeRequest request;
        request.ern = vm["subscription"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            if (const HttpResponse response = client.Post("ens", "unsubscribe", boost::json::value_from(request)); !response.IsSuccess()) {
                std::cerr << "error: unsubscribe failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EnsCli::setSubscriptionStatus(const std::vector<std::string> &args) const {
        po::options_description desc("set subscription status options", kHelpLineLength);
        desc.add_options()
                ("subscription,s", po::value<std::string>()->required(), "subscription ERN, as list-subscriptions shows it")
                ("status", po::value<std::string>()->required(), "ACTIVE to deliver, INACTIVE to stop delivering");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("ens", "set-subscription-status", "--subscription <ern> --status ACTIVE|INACTIVE",
                                   "Switches one subscription's delivery off, and on again, without deleting it. The topic and "
                                   "its other subscriptions carry on as before. Messages published while a subscription "
                                   "is INACTIVE are not held for it and are not delivered when it becomes ACTIVE again; "
                                   "resend-messages replays them, to every active subscription of the topic. To hold "
                                   "messages instead, for all subscribers, use stop-topic. Subscribing again does not "
                                   "change the status.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << std::endl << std::endl << desc << std::endl;
            return 1;
        }

        Dto::ENS::SetSubscriptionStatusRequest request;
        request.ern = vm["subscription"].as<std::string>();
        request.status = vm["status"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("ens", "set-subscription-status", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: set-subscription-status failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EnsCli::setSubscriptionFilter(const std::vector<std::string> &args) const {
        po::options_description desc("set subscription filter options", kHelpLineLength);
        desc.add_options()
                ("subscription,s", po::value<std::string>()->required(), "subscription ERN, as list-subscriptions shows it")
                ("filter,f", po::value<std::string>()->required(), "JSON object of attribute name to regular expression, or file://path; {} removes the filter");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("ens", "set-subscription-filter", "--subscription <ern> --filter <json|file://path>",
                                   "Delivers only the messages whose attributes match to one subscription. The filter is a JSON "
                                   "object mapping attribute names to regular expressions, for example "
                                   "{\"source\": \"shop|web\", \"region\": \"eu-.*\"}. Every attribute named has to be on the "
                                   "message, and its whole value has to match: \"shop\" does not match \"workshop\", "
                                   "\".*shop\" does. Matching is case-sensitive unless the pattern starts with (?i). It "
                                   "replaces the filter there was; {} removes it. A message that does not match is not held "
                                   "for the subscription. Bucket notifications carry no attributes, so they never match.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << std::endl << std::endl << desc << std::endl;
            return 1;
        }

        Dto::ENS::SetSubscriptionFilterRequest request;
        request.ern = vm["subscription"].as<std::string>();
        try {
            request.filter = ParseFilter(vm["filter"].as<std::string>());
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("ens", "set-subscription-filter", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: set-subscription-filter failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EnsCli::listSubscriptions(const std::vector<std::string> &args) const {
        po::options_description desc("list subscriptions options", kHelpLineLength);
        desc.add_options()
                ("topic,t", po::value<std::string>()->required(), "topic name; a full ERN also works and is what reaches another namespace");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("ens", "list-subscriptions", "--topic <name|ern>",
                                   "Lists the subscriptions of a topic, identified by its Euclid resource name (ERN).",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << std::endl << std::endl << desc << std::endl;
            return 1;
        }

        Dto::ENS::ListSubscriptionsRequest request;
        request.topicErn = vm["topic"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("ens", "list-subscriptions", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: list-subscriptions failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EnsCli::listEmails(const std::vector<std::string> &args) const {
        po::options_description desc("list emails options", kHelpLineLength);
        desc.add_options()
                ("topic,t", po::value<std::string>()->required(), "topic name; a full ERN also works and is what reaches another namespace")
                ("status,s", po::value<std::string>()->default_value(""), "only PENDING, SENDING or FAILED emails; all of them by default")
                ("limit,l", po::value<long>()->default_value(100), "most emails to list, newest first, up to 1000");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("ens", "list-emails", "--topic <name|ern> [--status PENDING|SENDING|FAILED] [--limit <n>]",
                                   "Lists the emails a topic's EMAIL subscriptions still have to send, or gave up on. A sent "
                                   "email is deleted, so an empty list means everything went out. PENDING emails wait for "
                                   "their next attempt (nextAttemptAt), after the mail server refused them for now or could "
                                   "not be reached; SENDING ones are being sent; FAILED ones were refused for good or ran out "
                                   "of attempts, and are kept until expireAt with the reason in lastError.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << std::endl << std::endl << desc << std::endl;
            return 1;
        }

        boost::json::object request{{"topicErn", vm["topic"].as<std::string>()}, {"limit", vm["limit"].as<long>()}};
        if (const auto &status = vm["status"].as<std::string>(); !status.empty()) request["status"] = status;

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("ens", "list-emails", request);
            if (!response.IsSuccess()) {
                std::cerr << "error: list-emails failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

}// namespace Euclid::CLI
