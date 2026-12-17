// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include <euclid/cli/eqs/EqsCli.h>

namespace Euclid::CLI {

    namespace po = boost::program_options;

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

    }// namespace

    EqsCli::EqsCli(std::string endpoint, Credentials::Entry authentication, const bool pretty, std::string caCertPath) : _endpoint(std::move(endpoint)), _authentication(std::move(authentication)), _pretty(pretty), _caCertPath(std::move(caCertPath)) {}

    /**
     * @brief Every action this module takes, with the one-line summary each is listed by.
     *
     * @par
     * A table rather than an initialiser inside the help branch, because two things read
     * it now: "help", and tab completion. An action listed in one and not the other is an
     * action somebody cannot find.
     */
    const std::vector<std::pair<std::string, std::string> > &EqsCli::Actions() {
        static const std::vector<std::pair<std::string, std::string> > kActions = {
                {"add-queue-tag", "Adds a tag to queue"},
                {"create-queue", "Create a new queue"},
                {"delete-message", "Deletes a single message, by receipt handle or message ID"},
                {"delete-queue", "Delete a queue"},
                {"delete-queue-tag", "Deletes a tag from the queue"},
                {"exists-queue", "Whether a queue exists; exit 0 yes, 1 no, 2 could not tell"},
                {"get-message-attribute", "Return a message attribute by name"},
                {"get-message-count", "Returns the message counters"},
                {"get-message-metadata", "Return the metadata for a message"},
                {"get-queue", "Show one queue's definition and counters"},
                {"get-queue-count", "Count queues, optionally by name prefix or regex"},
                {"get-message", "Show one message, by its id"},
                {"get-queue-ern", "Resolve a queue's ERN by name"},
                {"get-queue-metadata", "Return the metadata for a queue"},
                {"list-messages", "List a queue's messages without receiving them"},
                {"list-queues", "List queues"},
                {"purge-all-queues", "Delete all messages from every queue in a region/account"},
                {"purge-queue", "Delete all messages from a queue"},
                {"receive-messages", "Receive messages from a queue"},
                {"redrive-dlq", "Move messages from a dead letter queue back into the queue they failed in"},
                {"send-message", "Send a message to a queue"},
                {"send-message-batch", "Send several messages to a queue in one call"},
                {"set-message-attribute", "Sets the value of a message attribute"},
                {"set-message-visibility", "Sets the visibility timeout of a single message"},
                {"set-queue-tag", "Sets the value of an existing queue tag"},
                {"set-queue-visibility", "Sets a queue's default visibility timeout"},
                {"start-queue", "Lets a stopped queue be received from again"},
                {"stop-queue", "Stops receiving from a queue; sending is unaffected"},
                {"update-message-body", "Replaces the body of a message already on a queue"},
        };
        return kActions;
    }

    int EqsCli::getMessage(const std::vector<std::string> &args) const {
        po::options_description desc("get message options", kHelpLineLength);
        desc.add_options()
                ("message-id,m", po::value<std::string>()->required(), "id of the message");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eqs", "get-message", "--message-id <id>",
                                   "Shows one message as JSON: its body, its attributes, which queue it belongs to, its "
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

        Dto::EQS::GetMessageRequest request;
        request.messageId = vm["message-id"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eqs", "get-message", boost::json::value_from(request));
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

    int EqsCli::getQueue(const std::vector<std::string> &args) const {
        po::options_description desc("get queue options", kHelpLineLength);
        desc.add_options()
                ("queue,q", po::value<std::string>()->required(), "queue name; a full ERN also works and is what reaches another namespace");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eqs", "get-queue", "--queue <name|ern>",
                                   "Shows one queue as JSON: its ERN, owner, visibility, delay and retention, its dead letter queue, its tags, and how many messages are available, delayed and in flight.\n\n"
                                   "The same description \"list-queues\" gives of each of its own, for one queue asked for by "
                                   "name - so what a listing shows and what this shows cannot drift apart.\n\n"
                                   "A name is resolved in the session's own account and namespace; an ERN names one queue in "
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
        const auto queue = vm["queue"].as<std::string>();
        Dto::EQS::GetQueueRequest request;
        if (queue.starts_with("ern:")) {
            request.ern = queue;
        } else {
            request.name = queue;
        }

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eqs", "get-queue", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: get-queue failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EqsCli::process(const std::string &action, const std::vector<std::string> &args) const {
        if (action == "help" || action == "--help" || action == "-h") {
            return PrintModuleHelp("eqs", Actions());
        }
        if (action == "create-queue") {
            return createQueue(args);
        }
        if (action == "list-queues") {
            return listQueues(args);
        }
        if (action == "get-queue-count") {
            return getQueueCount(args);
        }
        if (action == "list-messages") {
            return listMessages(args);
        }
        if (action == "get-queue") return getQueue(args);
        if (action == "get-message") return getMessage(args);
        if (action == "get-queue-ern") {
            return getQueueErn(args);
        }
        if (action == "exists-queue") {
            return existsQueue(args);
        }
        if (action == "redrive-dlq") {
            return redriveDlq(args);
        }
        if (action == "purge-queue") {
            return purgeQueue(args);
        }
        if (action == "purge-all-queues") {
            return purgeAllQueues(args);
        }
        if (action == "delete-queue") {
            return deleteQueue(args);
        }
        if (action == "send-message") {
            return sendMessage(args);
        }
        if (action == "send-message-batch") {
            return sendMessageBatch(args);
        }
        if (action == "receive-messages") {
            return receiveMessages(args);
        }
        // "set-visibility" is the name this had before "set-queue-visibility" existed to be
        // confused with. Still accepted, undocumented, so nobody's scripts break.
        if (action == "set-message-visibility" || action == "set-visibility") {
            return setVisibility(args);
        }
        if (action == "set-queue-visibility") {
            return setQueueVisibility(args);
        }
        if (action == "stop-queue") {
            return setQueueStopped(args, true);
        }
        if (action == "start-queue") {
            return setQueueStopped(args, false);
        }
        if (action == "delete-message") {
            return deleteMessage(args);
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
        if (action == "get-queue-metadata") {
            return getQueueMetadata(args);
        }
        if (action == "get-message-metadata") {
            return getMessageMetadata(args);
        }
        if (action == "add-queue-tag") {
            return addQueueTag(args);
        }
        if (action == "set-queue-tag") {
            return setQueueTag(args);
        }
        if (action == "delete-queue-tag") {
            return deleteQueueTag(args);
        }
        std::cerr << "error: unknown EQS action '" << action << "'\n";
        return 1;
    }

    int EqsCli::createQueue(const std::vector<std::string> &args) const {
        po::options_description desc("create queue options", kHelpLineLength);
        desc.add_options()
                ("name,n", po::value<std::string>()->required(), "name")
                ("visibility,v", po::value<long>()->default_value(30), "visibility in seconds")
                ("max-retries,m", po::value<long>()->default_value(3), "maximal number of retries")
                ("max-length,l", po::value<long>()->default_value(1024 * 1024), "maximal message length")
                ("dlq-name,d", po::value<std::string>(), "name of the dead letter queue")
                ("priority,p", po::value<std::string>()->default_value("MEDIUM"), "default priority for messages")
                ("delay,e", po::value<long>()->default_value(0), "message delay");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eqs", "create-queue", "--name <name> [--visibility <seconds>] [--max-retries <value>] [--max-length <value>] [dlq-name <name>] [--delay <seconds>] "
                                   "[--priority <priority>]",
                                   "Creates a new EQS queue with the given name, max retries, max message length, dead letter queue ARN, and visibility timeout. The dead letter queue name is optional; "
                                   "visibility defaults to 30 seconds, max retries defaults to 3, delay to 0, and max message length defaults to 1MB. If the default priority is given all messages are getting this"
                                   "as default priority. The default priority can by overwritten by the individual send-message command.",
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

        Dto::EQS::CreateQueueRequest request;
        request.name = vm["name"].as<std::string>();
        request.visibility = vm["visibility"].as<long>();
        request.maxRetries = vm["max-retries"].as<long>();
        request.maxMessageLength = vm["max-length"].as<long>();
        request.priority = vm["priority"].as<std::string>();
        if (vm.contains("dlq-name")) {
            request.dlqName = vm["dlq-name"].as<std::string>();
        }
        if (vm.contains("delay")) {
            request.delay = vm["delay"].as<long>();
        }

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eqs", "create-queue", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: create-queue failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EqsCli::listMessages(const std::vector<std::string> &args) const {
        po::options_description desc("lists a queue's messages without receiving them", kHelpLineLength);
        desc.add_options()
                ("queue,q", po::value<std::string>()->required(), "queue name; a full ERN also works and is what reaches another namespace")
                ("regex,r", po::value<std::string>(), "only messages whose body matches this regular expression (MongoDB/PCRE syntax), anywhere "
                 "in the body unless anchored with ^ or $")
                ("page-size,s", po::value<long>()->default_value(10), "page size")
                ("page-index,i", po::value<long>()->default_value(0), "page index")
                ("sort-column,c", po::value<std::string>()->default_value("created"), "sort column")
                ("sort-direction,d", po::value<std::string>()->default_value("asc"), "sort direction");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eqs", "list-messages", "--queue <name|ern> [--regex <pattern>] [--page-size <n>] [--page-index <n>] [--sort-column <column>] [--sort-direction <direction>]",
                                   "Lists a queue's messages without receiving them, i.e. without changing their status or visibility, optionally only "
                                   "those whose body matches a regular expression. Paginated: page-size defaults to 10, page-index to 0,"
                                   " sort-column to \"created\" and sort-direction to \"asc\". The expression is matched by MongoDB (PCRE) and finds "
                                   "bodies that contain a match anywhere - \"USER123\" for messages mentioning USER123, \"FAILED|ERROR\" for either word. "
                                   "Every message of the queue is looked at, so it is slow on a large one. total in the answer counts the "
                                   "matching messages.",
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

        Dto::EQS::ListMessagesRequest request;
        request.queueErn = vm["queue"].as<std::string>();
        request.pageSize = vm["page-size"].as<long>();
        request.pageIndex = vm["page-index"].as<long>();
        request.sortColumn = vm["sort-column"].as<std::string>();
        request.sortDirection = vm["sort-direction"].as<std::string>();
        if (vm.contains("regex")) {
            request.prefix = vm["regex"].as<std::string>();
            request.matchType = "regex";
        }

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eqs", "list-messages", boost::json::value_from(request));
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

    int EqsCli::getQueueErn(const std::vector<std::string> &args) const {
        po::options_description desc("get queue ern options", kHelpLineLength);
        desc.add_options()("name,n", po::value<std::string>()->required(), "name");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eqs", "get-queue-ern", "--name <name>",
                                   "Resolves the Euclid resource name (ERN) of a queue by its name.",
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

        Dto::EQS::CreateQueueRequest request;
        request.name = vm["name"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eqs", "get-queue-ern", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: get-queue-ern failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EqsCli::existsQueue(const std::vector<std::string> &args) const {

        po::options_description desc("exists queue options", kHelpLineLength);
        desc.add_options()("queue,q", po::value<std::string>()->required(), "queue name or ERN");

        if (IsHelpRequest(args)) {
            PrintActionHelp("eqs", "exists-queue", "--queue <name>",
                            "Answers whether a queue exists as an exit code, for use in a script: 0 if it "
                            "exists, 1 if it does not, 2 if the question could not be answered at all - an "
                            "expired session, an unreachable gateway, a refused permission. Writes \"true\" "
                            "or \"false\" to stdout and nothing else. Use as: "
                            "if euclid-cli eqs exists-queue -q orders; then ...",
                            desc);
            return Exists::kYes;
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            // A missing --queue is not "the queue is absent", it is a broken command line.
            return Exists::Unknown("exists-queue", ex.what());
        }

        Dto::EQS::CreateQueueRequest request;
        request.name = vm["queue"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eqs", "get-queue-ern", boost::json::value_from(request));
            return Exists::FromLookup("exists-queue", response.statusCode, response.IsSuccess(), response.body);
        } catch (const std::exception &ex) {
            // Never reached the gateway at all, which is the case a script most needs not to read
            // as "false" - see Exists.
            return Exists::Unknown("exists-queue", ex.what());
        }
    }

    int EqsCli::listQueues(const std::vector<std::string> &args) const {
        po::options_description desc("list queues options", kHelpLineLength);
        desc.add_options()
                ("prefix,p", po::value<std::string>(), "queue name prefix")
                ("regex,r", po::value<std::string>(), "only queues whose name matches this regular expression (MongoDB/PCRE syntax), anywhere in "
                 "the name unless anchored with ^ or $; not together with --prefix")
                ("page-size,s", po::value<long>()->default_value(-1), "page size")
                ("page-index,i", po::value<long>()->default_value(-1), "page index")
                ("sort-column,c", po::value<std::string>()->default_value("name"), "sort column")
                ("sort-direction,d", po::value<std::string>()->default_value("asc"), "sort direction");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eqs", "list-queues", "[--prefix <prefix> | --regex <pattern>] [--page-size <n>] [--page-index <n>] [--sort-column <column>] [--sort-direction <direction>]",
                                   "Lists EQS queues, optionally filtered by name prefix or by a regular expression over the name, and paginated. The "
                                   "sort-column can be name, available, delayed, invisible, created, modified. The sort-direction can be one of 'asc', "
                                   "'desc'. The expression is matched by MongoDB (PCRE) and finds names that contain a match anywhere - \"dlq$\" for "
                                   "dead letter queues, \"^image\" for names starting with image. total in the answer counts the matching queues.",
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

        Dto::EQS::ListQueueRequest request;
        request.pageSize = vm["page-size"].as<long>();
        request.pageIndex = vm["page-index"].as<long>();
        request.sortColumn = vm["sort-column"].as<std::string>();
        request.sortDirection = vm["sort-direction"].as<std::string>();
        if (vm.contains("prefix") && vm.contains("regex")) {
            // One search text per request: the server reads the pattern from the same field.
            std::cerr << "error: --prefix and --regex cannot be combined; anchor the expression instead: --regex '^prefix...'" << std::endl;
            return 1;
        }
        if (vm.contains("prefix")) {
            request.prefix = vm["prefix"].as<std::string>();
        }
        if (vm.contains("regex")) {
            request.prefix = vm["regex"].as<std::string>();
            request.matchType = "regex";
        }

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eqs", "list-queues", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: list-queues failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EqsCli::getQueueCount(const std::vector<std::string> &args) const {
        po::options_description desc("get queue count options", kHelpLineLength);
        desc.add_options()
                ("prefix,p", po::value<std::string>(), "only count queues whose name starts with this")
                ("regex,r", po::value<std::string>(), "only count queues whose name matches this regular expression (MongoDB/PCRE syntax), "
                 "anywhere in the name unless anchored with ^ or $; not together with --prefix")
                ("include-internal", po::bool_switch(), "count euclid's internal queues too (administrators only)");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eqs", "get-queue-count", "[--prefix <prefix> | --regex <pattern>] [--include-internal]",
                                   "Counts the queues of the session's account and namespace, optionally only those whose name starts "
                                   "with a prefix or matches a regular expression. Prints {count}, with the filter echoed back as prefix "
                                   "and matchType, because a bare number does not say what it counted.\n\n"
                                   "Euclid's own queues - the plumbing behind listeners and deliveries - are left out unless "
                                   "--include-internal is given, and that is honoured for administrators only: the same rule "
                                   "list-queues follows, whose total this is.",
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

        // The count list-queues already answers with: its total is the server counting the queues
        // the filter matches, independent of the page. One queue per page rather than none, since
        // a page size of zero means "no paging" and would send every queue back.
        Dto::EQS::ListQueueRequest request;
        request.pageSize = 1;
        request.pageIndex = 0;
        request.includeInternal = vm["include-internal"].as<bool>();
        if (vm.contains("prefix")) {
            request.prefix = vm["prefix"].as<std::string>();
        }
        if (vm.contains("regex")) {
            request.prefix = vm["regex"].as<std::string>();
            request.matchType = "regex";
        }

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eqs", "list-queues", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: get-queue-count failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }

            const auto *answer = response.body.if_object();
            const auto *total = answer ? answer->if_contains("total") : nullptr;
            if (total == nullptr || !total->is_number()) {
                std::cerr << "error: get-queue-count: the server's answer carries no total: " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }

            boost::json::object result;
            if (const auto *metadata = answer->if_contains("metadata")) result["metadata"] = *metadata;
            if (!request.prefix.empty()) {
                result["prefix"] = request.prefix;
                result["matchType"] = request.matchType.empty() ? "prefix" : request.matchType;
            }
            result["includeInternal"] = request.includeInternal;
            result["count"] = total->to_number<std::int64_t>();
            Core::WriteJson(std::cout, result, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EqsCli::purgeQueue(const std::vector<std::string> &args) const {
        po::options_description desc("purge queue options", kHelpLineLength);
        desc.add_options()
                ("queue,q", po::value<std::string>()->required(), "queue name; a full ERN also works and is what reaches another namespace");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eqs", "purge-queue", "--queue <name|ern>",
                                   "Deletes all messages from a EQS queue identified by its Euclid resource name (ERN).",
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

        Dto::EQS::PurgeQueueRequest request;
        request.ern = vm["queue"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            if (const HttpResponse response = client.Post("eqs", "purge-queue", boost::json::value_from(request)); !response.IsSuccess()) {
                std::cerr << "error: purge-queue failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EqsCli::redriveDlq(const std::vector<std::string> &args) const {
        po::options_description desc("redrive dead letter queue options", kHelpLineLength);
        desc.add_options()
                ("queue,q", po::value<std::string>()->required(), "dead letter queue to empty; a full ERN also works and is what reaches another namespace")
                ("target-queue,t", po::value<std::string>(), "queue to move the messages into; only needed when several queues share this dead letter queue");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eqs", "redrive-dlq", "--queue <name|ern> [--target-queue <name|ern>]",
                                   "Moves every message out of a dead letter queue and back into the queue it failed "
                                   "in, which is what a dead letter queue is for: it holds what could not be processed "
                                   "so somebody can fix the cause and try again. "
                                   "The queue must actually be a dead letter queue - one that another queue names as "
                                   "its own - and naming an ordinary queue is refused rather than moving its messages "
                                   "somewhere arbitrary. "
                                   "A redriven message starts over as though it were new: available immediately, and "
                                   "with its receive count back to zero, so it gets the source queue's full allowance "
                                   "rather than returning one failure away from being dead again. Fix what made them "
                                   "fail first - messages redriven into a consumer that still rejects them simply "
                                   "come back. "
                                   "Where one queue feeds the dead letter queue, everything goes back to it and "
                                   "--target-queue is unnecessary. Where several do, each message returns to the queue "
                                   "it actually came from; any that predate euclid recording this are left in place "
                                   "and reported, and --target-queue is how to place them deliberately.",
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

        boost::json::object request{{"ern", vm["queue"].as<std::string>()}};
        if (vm.contains("target-queue")) request["targetErn"] = vm["target-queue"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eqs", "redrive-dlq", request);
            if (!response.IsSuccess()) {
                std::cerr << "error: redrive-dlq failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EqsCli::purgeAllQueues(const std::vector<std::string> &args) const {
        po::options_description desc("purge all queues options", kHelpLineLength);
        desc.add_options()
                ("region,r", po::value<std::string>()->required(), "region")
                ("accountId,a", po::value<std::string>()->required(), "account ID")
                ("namespace,n", po::value<std::string>(), "name space");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eqs", "purge-all-queues", "--region <region> --accountId <accountId> --namespace <namespace>",
                                   "Deletes all messages from every EQS queue in the given region, account and namespace. If no namespace is specified "
                                   "purges all queues of the region/accountId.",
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

        Dto::EQS::PurgeAllQueuesRequest request;
        request.region = vm["region"].as<std::string>();
        request.accountId = vm["accountId"].as<std::string>();
        if (vm.contains("namespace")) {
            request.nameSpace = vm["namespace"].as<std::string>();
        }

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            if (const HttpResponse response = client.Post("eqs", "purge-all-queues", boost::json::value_from(request)); !response.IsSuccess()) {
                std::cerr << "error: purge-all-queues failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EqsCli::getQueueMetadata(const std::vector<std::string> &args) const {
        po::options_description desc("returns the metadata of a queue", kHelpLineLength);
        desc.add_options()("queue,q", po::value<std::string>()->required(), "queue name; a full ERN also works and is what reaches another namespace");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eqs", "get-queue-metadata", "--queue <name|ern>",
                                   "Shows the metadata of a queue, i.e. region, accountId, namespace, size, number of messages.",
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

        Dto::EQS::GetQueueMetadataRequest request;
        request.ern = vm["queue"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eqs", "get-queue-metadata", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: get-queue-metadata failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EqsCli::deleteQueue(const std::vector<std::string> &args) const {
        po::options_description desc("delete queue options", kHelpLineLength);
        desc.add_options()
                ("queue,q", po::value<std::string>()->required(), "queue name; a full ERN also works and is what reaches another namespace")
                ("if-empty", po::bool_switch()->default_value(false), "refuse unless the queue holds no messages and none are on their way into it");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eqs", "delete-queue", "--queue <name|ern> [--if-empty]",
                                   "Deletes an EQS queue identified by its Euclid resource name (ERN), discarding the "
                                   "messages in it and any events still being delivered into it. "
                                   "Give --if-empty to remove it only while there is nothing to lose: a queue with messages, "
                                   "or with deliveries still on their way in, is left alone and reported with HTTP 409 naming "
                                   "how many. That is the form for scripts and provisioning, where the queue being deleted is "
                                   "one nobody has looked at rather than one somebody has decided about.",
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

        Dto::EQS::DeleteQueueRequest request;
        request.ern = vm["queue"].as<std::string>();
        request.ifEmpty = vm["if-empty"].as<bool>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            if (const HttpResponse response = client.Post("eqs", "delete-queue", boost::json::value_from(request)); !response.IsSuccess()) {
                std::cerr << "error: delete-queue failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EqsCli::sendMessage(const std::vector<std::string> &args) const {
        po::options_description desc("send message options", kHelpLineLength);
        desc.add_options()
                ("queue,q", po::value<std::string>()->required(), "queue resource name")
                ("body,b", po::value<std::string>()->required(), "message body")
                ("attributes,a", po::value<std::string>(), "message attributes")
                ("priority,p", po::value<std::string>()->default_value("MEDIUM"), "message priority (LOW|MEDIUM|HIGH)");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eqs", "send-message", "--queue <name|ern> --body <body|file://path> [--attributes <json|file://path>] [--priority <LOW|MEDIUM|HIGH>]",
                                   "Sends a message to an EQS queue. If --body starts with 'file://', the message "
                                   "body is read from the referenced file instead of being taken literally. The optional --attributes value sets the message "
                                   "attributes as a JSON object mapping attribute name to {\"type\": <int|long|double|float|bool|string|binary>, \"value\": <value>}, "
                                   "given either literally or via 'file://path' to a file containing the JSON. --priority defaults to MEDIUM and influences how "
                                   "the message is prioritized by receive-messages.",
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

        Dto::EQS::SendMessageRequest request;
        request.ern = vm["queue"].as<std::string>();
        request.priority = vm["priority"].as<std::string>();

        try {
            request.body = ResolveFileOrLiteral(vm["body"].as<std::string>());
            if (vm.contains("attributes")) {
                const std::string attributesJson = ResolveFileOrLiteral(vm["attributes"].as<std::string>());
                for (const boost::json::value attributesValue = Core::ParseJsonString(attributesJson); const auto &attribute: attributesValue.as_object()) {
                    request.attributes.emplace(attribute.key(), boost::json::value_to<Dto::COM::Variant>(attribute.value()));
                }
            }
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eqs", "send-message", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: send-message failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EqsCli::sendMessageBatch(const std::vector<std::string> &args) const {
        po::options_description desc("send batch options", kHelpLineLength);
        desc.add_options()
                ("queue,q", po::value<std::string>()->required(), "queue resource name")
                ("messages,m", po::value<std::string>()->required(), "the messages, as a JSON array (or file://path)");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eqs", "send-message-batch", "--queue <name|ern> --messages <json|file://path>",
                                   "Sends several messages to one queue in a single call. --messages is a JSON array of objects, each with the same fields "
                                   "send-message takes for one message - \"body\" and optionally \"attributes\", \"systemAttributes\" and \"priority\" - given "
                                   "literally or via 'file://path'. The queue is named once, so every message in a batch goes to the same queue. "
                                   "The saving over send-message in a loop is mostly in the database: the whole batch is written in one insert, and the queue's "
                                   "counters are adjusted once rather than per message. "
                                   "A message that cannot be sent does not stop the others. The response carries \"asked\" and \"sent\", the ids of what went in "
                                   "request order, and a \"failed\" list naming each rejected message by its position in the array you sent - so a producer can "
                                   "retry exactly those rather than the whole batch. "
                                   "An installation accepts at most euclid.modules.eqs.max-batch-size messages per call, 100 by default; an empty array or one "
                                   "over the cap is refused outright, because that is a mistake in the request rather than in a message.",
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

        try {
            const std::string messagesJson = ResolveFileOrLiteral(vm["messages"].as<std::string>());
            const auto messages = Core::ParseJsonString(messagesJson);
            if (!messages.is_array()) {
                std::cerr << "error: --messages must be a JSON array of objects" << std::endl;
                return 1;
            }

            // Built as a value rather than through the DTO: the array is already in the shape the
            // server wants, and round-tripping it through SendMessageBatchRequest would only re-serialise
            // what the caller wrote - while quietly dropping any field a newer server understands
            // and this build does not.
            const boost::json::value request{{"ern", vm["queue"].as<std::string>()}, {"messages", messages}};

            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eqs", "send-message-batch", request);
            if (!response.IsSuccess()) {
                std::cerr << "error: send-message-batch failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);

            // A batch that sent nothing is answered with 200 and a reason per message, so the exit
            // code has to say what the status code does not - a script that checks only the latter
            // would read "every message was refused" as success.
            if (const auto *object = response.body.if_object()) {
                if (const auto *sent = object->if_contains("sent"); sent != nullptr && sent->is_int64() && sent->as_int64() == 0) {
                    return 1;
                }
            }
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EqsCli::receiveMessages(const std::vector<std::string> &args) const {
        po::options_description desc("receive messages options", kHelpLineLength);
        desc.add_options()
                ("queue,q", po::value<std::string>()->required(), "queue resource name")
                ("maxCount,m", po::value<long>()->default_value(10), "maximal message count")
                ("waitTime,w", po::value<long>()->default_value(0), "maximal waiting time in seconds");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eqs", "receive-messages", "--queue <name|ern> [--maxCount <value>] [--waitTime <seconds>]",
                                   "Receive messages from an EQS queue. If messages are available return up to maxCount messages. "
                                   "The returned messages favor higher priority ones: maxCount slots are split across LOW/MEDIUM/HIGH priority "
                                   "proportionally to the server's configurable priority weights (4:2:1 by default), so most of a batch is "
                                   "HIGH priority, fewer MEDIUM, and fewer still LOW.",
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

        Dto::EQS::ReceiveMessagesRequest request;
        request.ern = vm["queue"].as<std::string>();
        request.maxCount = vm["maxCount"].as<long>();
        request.waitTime = vm["waitTime"].as<long>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eqs", "receive-messages", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: receive-messages failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EqsCli::setVisibility(const std::vector<std::string> &args) const {
        po::options_description desc("sets the message visibility", kHelpLineLength);
        desc.add_options()
                ("message-id,m", po::value<std::string>()->required(), "message ID")
                ("visibility,v", po::value<long>()->default_value(10), "visibility in seconds");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eqs", "set-message-visibility", "--message-id <messageId> --visibility <seconds>",
                                   "Sets the visibility timeout for one message that has already been received: how much "
                                   "longer it stays invisible to other consumers, counted from now. Use it to extend a lease "
                                   "a handler is going to overrun, or to shorten one so a message comes back sooner. "
                                   "To change the figure every receive starts from, rather than this one message, use "
                                   "\"eqs set-queue-visibility\". Must be between 0 and 43200 seconds (12 hours), the same "
                                   "range AWS SQS allows for ChangeMessageVisibility. "
                                   "This action was called \"set-visibility\" before its queue-level counterpart existed; "
                                   "that name still works.",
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

        Dto::EQS::SetMessageVisibilityRequest request;
        request.messageId = vm["message-id"].as<std::string>();
        request.visibility = vm["visibility"].as<long>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            if (const HttpResponse response = client.Post("eqs", "set-message-visibility", boost::json::value_from(request)); !response.IsSuccess()) {
                std::cerr << "error: set-message-visibility failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EqsCli::setQueueVisibility(const std::vector<std::string> &args) const {
        po::options_description desc("sets the queue visibility", kHelpLineLength);
        desc.add_options()
                ("queue,q", po::value<std::string>()->required(), "queue name; a full ERN also works and is what reaches another namespace")
                ("visibility,v", po::value<long>()->required(), "visibility in seconds (0 to 43200)");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eqs", "set-queue-visibility", "--queue <name|ern> --visibility <seconds>",
                                   "Sets a queue's default visibility timeout: how long a message received from it stays "
                                   "invisible to other consumers before it becomes available again. This is the figure every "
                                   "receive starts from, whereas \"eqs set-visibility\" changes it for one message that has "
                                   "already been received. "
                                   "Messages already in flight keep the window they were given - shortening it here would make "
                                   "a consumer's lease expire under it while it is still working, and lengthening it would hold "
                                   "back a message its consumer has already given up on - so the new value applies from the next "
                                   "receive onwards. Must be between 0 and 43200 seconds (12 hours), the same range AWS SQS "
                                   "allows.",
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

        Dto::EQS::SetQueueVisibilityRequest request;
        request.ern = vm["queue"].as<std::string>();
        request.visibility = vm["visibility"].as<long>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eqs", "set-queue-visibility", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: set-queue-visibility failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EqsCli::setQueueStopped(const std::vector<std::string> &args, const bool stopped) const {
        const std::string action = stopped ? "stop-queue" : "start-queue";

        po::options_description desc(action + " options", kHelpLineLength);
        desc.add_options()
                ("queue,q", po::value<std::string>()->required(), "queue name; a full ERN also works and is what reaches another namespace");

        if (IsHelpRequest(args)) {
            const std::string description = stopped
                                                ? "Stops receiving from a queue. Producers are unaffected - the queue goes on accepting "
                                                "everything sent to it, and messages accumulate exactly as they would while no consumer "
                                                "happened to be running - but \"eqs receive-messages\" is refused with HTTP 409 until "
                                                "\"eqs start-queue\" lifts it. Being a property of the queue rather than an access rule, "
                                                "it stops every consumer at once rather than one identity at a time. "
                                                "Refused rather than answered with an empty list, deliberately: a stopped queue that read "
                                                "as empty would look exactly like a queue nobody is writing to, which is the distinction "
                                                "whoever stopped it needs to be able to make - so expect consumers to log errors while it "
                                                "is stopped, which is the point. "
                                                "Messages already in flight are left alone: their consumer took them before the stop and "
                                                "is still entitled to delete them, since deleting is not receiving."
                                                : "Lets a queue that was stopped with \"eqs stop-queue\" be received from again. Consumers "
                                                "that have been polling and failing pick up on their next attempt, and whatever accumulated "
                                                "while it was stopped is delivered in the ordinary way. Starting a queue that was never "
                                                "stopped changes nothing and is not an error.";

            return PrintActionHelp("eqs", action, "--queue <name|ern>", description, desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << std::endl << std::endl << desc << std::endl;
            return 1;
        }

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eqs", action, boost::json::object{{"ern", vm["queue"].as<std::string>()}});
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

    int EqsCli::deleteMessage(const std::vector<std::string> &args) const {
        po::options_description desc("delete message options", kHelpLineLength);
        desc.add_options()
                ("receipt-handle,r", po::value<std::string>()->default_value(""), "receipt handle of a received message")
                ("message-id,m", po::value<std::string>()->default_value(""), "message ID; deletes the message even if it has not been received yet");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eqs", "delete-message", "--receipt-handle <handle> | --message-id <messageId>",
                                   "Deletes a single message. Use --receipt-handle for a message that was received, which is the "
                                   "standard SQS-compatible way. Use --message-id to delete a message directly, including one that has "
                                   "never been received (status AVAILABLE or DELAYED); this bypasses the receipt-handle lease and is a "
                                   "Euclid-specific extension with no AWS SQS equivalent. If both are given the receipt handle wins.\n\n"
                                   "Deleting a message that is not there succeeds: 0 means there is now no such message, not that there "
                                   "was one. An expired receipt handle is the case that bites - the message became AVAILABLE again and "
                                   "its handle was cleared, so the delete matches nothing, exits 0, and the message is redelivered to "
                                   "somebody else. Nothing is printed on success, because there is nothing it can honestly claim.",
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

        Dto::EQS::DeleteMessageRequest request;
        request.receiptHandle = vm["receipt-handle"].as<std::string>();
        request.messageId = vm["message-id"].as<std::string>();

        if (request.receiptHandle.empty() && request.messageId.empty()) {
            std::cerr << "error: either --receipt-handle or --message-id must be given\n\n"
                    << desc << std::endl;
            return 1;
        }

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            if (const HttpResponse response = client.Post("eqs", "delete-message", boost::json::value_from(request)); !response.IsSuccess()) {
                std::cerr << "error: delete-message failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EqsCli::getMessageCount(const std::vector<std::string> &args) const {
        po::options_description desc("returns the message counter", kHelpLineLength);
        desc.add_options()
                ("queue,q", po::value<std::string>()->required(), "queue name; a full ERN also works and is what reaches another namespace");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eqs", "get-message-count", "--queue <name|ern>",
                                   "Returns the message counter, like total, invisible, delayed.",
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

        Dto::EQS::GetMessageCountRequest request;
        request.ern = vm["queue"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eqs", "get-message-count", boost::json::value_from(request));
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

    int EqsCli::getMessageAttribute(const std::vector<std::string> &args) const {
        po::options_description desc("returns a message attribute by name", kHelpLineLength);
        desc.add_options()
                ("message-id,m", po::value<std::string>()->required(), "message ID")
                ("name,n", po::value<std::string>()->required(), "attribute name");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eqs", "get-message-attribute", "--message-id <messageId> --name <name>",
                                   "Returns a single message attribute by name.",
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

        Dto::EQS::GetMessageAttributeRequest request;
        request.messageId = vm["message-id"].as<std::string>();
        request.name = vm["name"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eqs", "get-message-attribute", boost::json::value_from(request));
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

    int EqsCli::setMessageAttribute(const std::vector<std::string> &args) const {
        po::options_description desc("set message attribute options", kHelpLineLength);
        desc.add_options()
                ("message-id,m", po::value<std::string>()->required(), "message ID")
                ("key,k", po::value<std::string>()->required(), "attribute key")
                ("value,v", po::value<std::string>()->required(), "attribute value")
                ("type,t", po::value<std::string>()->required(), "attribute type");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eqs", "set-message-attribute", "--message-id <messageId> --key <key> --value <value> --type <type>",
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

        Dto::EQS::SetMessageAttributeRequest request;
        request.messageId = vm["message-id"].as<std::string>();
        request.key = vm["key"].as<std::string>();
        request.value = optionToVariant(vm["value"].as<std::string>(), vm["type"].empty() ? "string" : vm["type"].as<std::string>());

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eqs", "set-message-attribute", boost::json::value_from(request));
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

    int EqsCli::updateMessageBody(const std::vector<std::string> &args) const {
        po::options_description desc("update message body options", kHelpLineLength);
        desc.add_options()
                ("message-id,m", po::value<std::string>()->required(), "message ID")
                ("body,b", po::value<std::string>()->required(), "new message body");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eqs", "update-message-body", "--message-id <messageId> --body <body|file://path>",
                                   "Replaces the body of a message already on a queue. The whole body is replaced, not part of it. "
                                   "If --body starts with 'file://', the new body is read from the referenced file instead of being "
                                   "taken literally, which is how a body that does not fit on a command line is given. "
                                   "The message keeps its ID, status, priority, visibility and attributes; only the body, its size and "
                                   "its content type change. The queue's maximum message length applies as it does to send-message. "
                                   "Answers with the message ID, the queue, the new size, the size it replaced and the new content type.",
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

        Dto::EQS::UpdateMessageBodyRequest request;
        request.messageId = vm["message-id"].as<std::string>();

        try {
            request.body = ResolveFileOrLiteral(vm["body"].as<std::string>());

            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eqs", "update-message-body", boost::json::value_from(request));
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

    int EqsCli::getMessageMetadata(const std::vector<std::string> &args) const {
        po::options_description desc("get message metadata options", kHelpLineLength);
        desc.add_options()
                ("message-id,m", po::value<std::string>()->required(), "message ID");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eqs", "get-message-metadata", "--message-id <messageId>",
                                   "Shows a message's metadata: messageId, queueErn, receiptHandle, status, priority, size (bytes), receivedCount, visibilityTimeout, contentType, created, modified.",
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

        Dto::EQS::GetMessageMetadataRequest request;
        request.messageId = vm["message-id"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eqs", "get-message-metadata", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: get-message-metadata failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EqsCli::addQueueTag(const std::vector<std::string> &args) const {
        po::options_description desc("add queue tag options", kHelpLineLength);
        desc.add_options()
                ("queue,q", po::value<std::string>()->required(), "queue name; a full ERN also works and is what reaches another namespace")
                ("key,k", po::value<std::string>()->required(), "tag key")
                ("value,v", po::value<std::string>()->required(), "tag value");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eqs", "add-queue-tag", "--queue <name|ern> --key <value> --value <value>",
                                   "Adds a tag to a queue.",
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

        Dto::EQS::AddQueueTagRequest request;
        request.ern = vm["queue"].as<std::string>();
        request.key = vm["key"].as<std::string>();
        request.value = vm["value"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            if (const HttpResponse response = client.Post("eqs", "add-queue-tag", boost::json::value_from(request)); !response.IsSuccess()) {
                std::cerr << "error: add-queue-tag failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EqsCli::setQueueTag(const std::vector<std::string> &args) const {
        po::options_description desc("set queue tag options", kHelpLineLength);
        desc.add_options()
                ("queue,q", po::value<std::string>()->required(), "queue name; a full ERN also works and is what reaches another namespace")
                ("key,k", po::value<std::string>()->required(), "tag key")
                ("value,v", po::value<std::string>()->required(), "tag value");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eqs", "set-queue-tag", "--queue <name|ern> --key <value> --value <value>",
                                   "Sets the value of a queue tag. The queue tag must exist already, otherwise an error is returned.",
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

        Dto::EQS::SetQueueTagRequest request;
        request.ern = vm["queue"].as<std::string>();
        request.key = vm["key"].as<std::string>();
        request.value = vm["value"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            if (const HttpResponse response = client.Post("eqs", "set-queue-tag", boost::json::value_from(request)); !response.IsSuccess()) {
                std::cerr << "error: set-queue-tag failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EqsCli::deleteQueueTag(const std::vector<std::string> &args) const {
        po::options_description desc("delete queue tag options", kHelpLineLength);
        desc.add_options()
                ("queue,q", po::value<std::string>()->required(), "queue name; a full ERN also works and is what reaches another namespace")
                ("key,k", po::value<std::string>()->required(), "tag key");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eqs", "delete-queue-tag", "--queue <name|ern> --key <value>",
                                   "Deletes a tag from a queue.",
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

        Dto::ESM::DeleteBucketTagRequest request;
        request.ern = vm["queue"].as<std::string>();
        request.key = vm["key"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            if (const HttpResponse response = client.Post("eqs", "delete-queue-tag", boost::json::value_from(request)); !response.IsSuccess()) {
                std::cerr << "error: delete-queue-tag failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }
}// namespace Euclid::CLI