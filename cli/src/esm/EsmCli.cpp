// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Euclid includes
#include <euclid/cli/esm/EsmCli.h>

#include <chrono>
#include <set>
#include <thread>

#include <boost/algorithm/string.hpp>

namespace Euclid::CLI {

    namespace po = boost::program_options;

    namespace {

        // Serializes stderr writes from uploadPart() when it's called concurrently from
        // uploadFile()'s worker futures, so two failing parts can't interleave their error lines.
        std::mutex &CerrMutex() {
            static std::mutex mutex;
            return mutex;
        }

        // Retry tuning for the whole create-upload/upload-part/complete-upload sequence. Parts are
        // the hot path (thousands of calls for a large file), so they're the ones most likely to
        // hit a transient failure - e.g. a request landing on a storage instance the gateway's
        // autoscaler is mid-way through killing. A handful of quick retries turns that into a brief
        // stall instead of aborting the whole upload. create-upload/complete-upload - and their
        // download counterparts - are called once each, but bracket every part: giving up on the
        // first transient 5xx there throws away the entire file, so they retry on the same terms.
        constexpr int kMaxPartAttempts = 4;
        constexpr std::chrono::milliseconds kPartRetryBaseDelay{500};

        // upload-file/download-file's --part-size/--concurrency defaults, overridable per
        // deployment via euclid.modules.esm.part-size/concurrency in the loaded configuration
        // file (see main.cpp's --config) instead of only ever falling back to the DEFAULT_PART_SIZE/
        // DEFAULT_CONCURRENCY compiled-in constants.
        long DefaultPartSize() {
            return Core::Configuration::instance().getOr<long>("euclid.modules.esm.part-size", static_cast<long>(DEFAULT_PART_SIZE));
        }

        int DefaultConcurrency() {
            return Core::Configuration::instance().getOr<int>("euclid.modules.esm.concurrency", DEFAULT_CONCURRENCY);
        }

        // Joins root with an object key's prefix-stripped remainder to get downloadBucket()'s
        // local destination path. Object keys are opaque strings, not real filesystem paths - a
        // key starting with '/' (e.g. someone having uploaded files keyed by their original
        // absolute local path) doesn't mean "OS-absolute", so it's normalized to relative rather
        // than rejected; std::filesystem::path::operator/ would otherwise silently discard root
        // and resolve to that absolute path directly, which relative_path() here prevents. ".."
        // components are still refused, though - a key is server-returned data, not necessarily
        // benign local input, so walking back out of root entirely is the one thing this guards
        // against, the same class of guard as unpacking an untrusted archive (zip-slip).
        // std::nullopt means "refuse it".
        std::optional<std::filesystem::path> SafeJoin(const std::filesystem::path &root, const std::string &remainder) {
            std::filesystem::path rel(remainder);
            if (rel.is_absolute()) rel = rel.relative_path();
            for (const auto &part: rel) {
                if (part == "..") return std::nullopt;
            }
            return root / rel;
        }

    }

    namespace {

        // The --prefix/--regex rules of the commands that delete or re-announce many objects at
        // once. One search text per request, since the server reads the pattern from the same
        // field. And an empty --regex is refused: to the server an empty text means the whole
        // bucket, and a pattern that arrived empty - an unset shell variable - must not turn into
        // deleting or re-announcing everything. The server refuses it too; this says so sooner.
        std::optional<std::string> CheckPrefixOrRegex(const po::variables_map &vm) {
            if (vm.contains("prefix") && vm.contains("regex")) {
                return "--prefix and --regex cannot be combined; anchor the expression instead: --regex '^prefix...'";
            }
            if (vm.contains("regex") && vm["regex"].as<std::string>().empty()) {
                return "--regex is empty; leave it out to mean the whole bucket";
            }
            return std::nullopt;
        }

    } // namespace

    EsmCli::EsmCli(std::string endpoint, Credentials::Entry authentication, const bool pretty, std::string caCertPath) : _endpoint(std::move(endpoint)), _authentication(std::move(authentication)), _pretty(pretty), _caCertPath(std::move(caCertPath)) {
    }

    /**
     * @brief Every action this module takes, with the one-line summary each is listed by.
     *
     * @par
     * A table rather than an initialiser inside the help branch, because two things read
     * it now: "help", and tab completion. An action listed in one and not the other is an
     * action somebody cannot find.
     */
    const std::vector<std::pair<std::string, std::string> > &EsmCli::Actions() {
        static const std::vector<std::pair<std::string, std::string> > kActions = {
            {"abort-upload", "Throw away a multipart upload that will not be finished"},
            {"add-bucket-tag", "Adds a tag to a bucket"},
            {"add-object-attribute", "Adds an attribute to an object"},
            {"archive-object", "Move an object to the archive: kept, but not readable until restore-object"},
            {"copy-bucket", "Create a bucket configured like another and copy its objects into it"},
            {"copy-object", "Copies an object to another key or bucket"},
            {"create-bucket", "Create a new bucket"},
            {"delete-objects", "Delete several objects from a bucket, by key or by prefix"},
            {"delete-bucket", "Delete a bucket"},
            {"delete-bucket-tag", "Deletes a tag from a bucket"},
            {"delete-bucket-lifecycle", "Remove a bucket's lifecycle rules; archived objects stay archived"},
            {"delete-object", "Deletes an object by ERN"},
            {"delete-object-attribute", "Deletes an attribute from an object"},
            {"disable-encryption", "Stop encrypting the objects written to a bucket from now on"},
            {"download-file", "Download an object from a bucket to a local file"},
            {"download-bucket", "Download a bucket's objects to a local directory"},
            {"enable-encryption", "Encrypt the objects written to a bucket from now on"},
            {"exists-bucket", "Whether a bucket exists; exit 0 yes, 1 no, 2 could not tell"},
            {"exists-object", "Whether an object exists, by bucket and key; exit 0 yes, 1 no, 2 could not tell"},
            {"get-bucket", "Show one bucket's definition"},
            {"get-bucket-count", "Count buckets, optionally by name prefix or regex"},
            {"get-bucket-ern", "Resolve a bucket's ERN by name"},
            {"get-copy-job", "Show how a bucket copy is getting on"},
            {"get-bucket-lifecycle", "Show a bucket's lifecycle rules"},
            {"get-bucket-size", "Returns the bucket size in bytes"},
            {"get-object-size", "Returns an object's size in bytes"},
            {"get-object-count", "Return a bucket's object count: the stored total, or counted with --exact/--prefix/--regex"},
            {"list-buckets", "List buckets"},
            {"list-objects", "List objects"},
            {"list-object-attributes", "Lists the attributes of an object"},
            {"list-object-versions", "Lists every version of an object in a bucket with versioning"},
            {"list-subscriptions", "Lists the subscriptions of a bucket"},
            {"move-object", "Moves an object to another key or bucket"},
            {"purge-bucket", "Removes all objects from a bucket"},
            {"rename-bucket", "Give a bucket another name"},
            {"rename-object", "Renames an object within its bucket"},
            {"restore-object", "Bring an archived object back online for a grace period"},
            {"set-bucket-internal", "Hide a bucket from listings, or stop hiding it"},
            {"set-bucket-versioning", "Keep replaced objects as versions, and ignore uploads of unchanged bytes"},
            {"set-bucket-lifecycle", "Set the rules that archive a bucket's unused objects"},
            {"set-bucket-priority", "Set the priority this bucket's notifications are sent with"},
            {"stop-bucket", "Hold a bucket's events in EES: still made, not delivered until start-bucket"},
            {"start-bucket", "Deliver a stopped bucket's held events, and stop holding new ones"},
            {"set-bucket-tag", "Sets the value of an existing bucket tag"},
            {"set-object-attribute", "Sets the value of an existing object attribute"},
            {"subscribe", "Subscribes a target resource (an EQS queue or an ENS topic) to a bucket's object-created events"},
            {"touch-object", "Re-send notifications for objects already in a bucket"},
            {"unsubscribe", "Deletes a subscription"},
            {"upload-file", "Upload a local file to a bucket"},
            {"upload-directory", "Upload every file in a local directory to a bucket"},
            {"verify-objects", "Find objects whose file on disk does not match their record"},
        };
        return kActions;
    }

    int EsmCli::process(const std::string &action, const std::vector<std::string> &args) const {
        if (action == "help" || action == "--help" || action == "-h") {
            return PrintModuleHelp("esm", Actions());
        }
        if (action == "delete-objects") {
            return deleteObjects(args);
        }
        if (action == "set-bucket-internal") {
            return setBucketInternal(args);
        }
        if (action == "set-bucket-versioning") {
            return setBucketVersioning(args);
        }
        if (action == "list-object-versions") {
            return listObjectVersions(args);
        }
        if (action == "stop-bucket" || action == "start-bucket") {
            return setBucketStopped(action, args);
        }
        if (action == "set-bucket-lifecycle" || action == "get-bucket-lifecycle" || action == "delete-bucket-lifecycle") {
            return bucketLifecycle(action, args);
        }
        if (action == "archive-object" || action == "restore-object") {
            return setObjectArchived(action, args);
        }
        if (action == "set-bucket-priority") {
            return setBucketPriority(args);
        }
        if (action == "create-bucket") {
            return createBucket(args);
        }
        if (action == "delete-bucket") {
            return deleteBucket(args);
        }
        if (action == "touch-object") {
            return touchObject(args);
        }
        if (action == "copy-bucket") return copyBucket(args);
        if (action == "get-copy-job") return getCopyJob(args);
        if (action == "rename-bucket") {
            return renameBucket(args);
        }
        if (action == "enable-encryption") {
            return enableEncryption(args);
        }
        if (action == "disable-encryption") {
            return disableEncryption(args);
        }
        if (action == "list-buckets") {
            return listBuckets(args);
        }
        if (action == "get-bucket-count") return getBucketCount(args);
        if (action == "get-bucket") return getBucket(args);
        if (action == "exists-bucket") return existsBucket(args);
        if (action == "exists-object") return existsObject(args);
        if (action == "get-bucket-ern") {
            return getBucketErn(args);
        }
        if (action == "get-object-size") {
            return getObjectSize(args);
        }
        if (action == "get-bucket-size") {
            return getBucketSize(args);
        }
        if (action == "abort-upload") {
            return abortUpload(args);
        }
        if (action == "upload-file") {
            return uploadFile(args);
        }
        if (action == "upload-directory") {
            return uploadDirectory(args);
        }
        if (action == "download-file") {
            return downloadFile(args);
        }
        if (action == "download-bucket") {
            return downloadBucket(args);
        }
        if (action == "list-objects") {
            return listObjects(args);
        }
        if (action == "get-object-count") {
            return getObjectCount(args);
        }
        if (action == "verify-objects") {
            return verifyObjects(args);
        }
        if (action == "delete-object") {
            return deleteObject(args);
        }
        if (action == "purge-bucket") {
            return purgeBucket(args);
        }
        if (action == "add-bucket-tag") {
            return addBucketTag(args);
        }
        if (action == "set-bucket-tag") {
            return setBucketTag(args);
        }
        if (action == "delete-bucket-tag") {
            return deleteBucketTag(args);
        }
        if (action == "copy-object") {
            return copyObject(args);
        }
        if (action == "move-object") {
            return moveObject(args);
        }
        if (action == "rename-object") {
            return renameObject(args);
        }
        if (action == "add-object-attribute") {
            return addObjectAttribute(args);
        }
        if (action == "set-object-attribute") {
            return setObjectAttribute(args);
        }
        if (action == "list-object-attributes") {
            return listObjectAttributes(args);
        }
        if (action == "delete-object-attribute") {
            return deleteObjectAttribute(args);
        }
        if (action == "subscribe") {
            return subscribe(args);
        }
        if (action == "unsubscribe") {
            return unsubscribe(args);
        }
        if (action == "list-subscriptions") {
            return listSubscriptions(args);
        }
        std::cerr << "error: unknown ESM action '" << action << "'\n";
        return 1;
    }

    int EsmCli::createBucket(const std::vector<std::string> &args) const {
        po::options_description desc("create bucket options", kHelpLineLength);
        desc.add_options()
                ("name,n", po::value<std::string>()->required(), "name")
                ("internal,i", po::bool_switch(), "euclid's own plumbing: create it, but leave it out of list-buckets and the bucket count")
                ("priority,p", po::value<std::string>()->default_value(""), "priority this bucket's notifications are sent with: LOW, MEDIUM or HIGH; omit for none");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "create-bucket", "--name <name> [--internal]",
                                   "Creates a new storage bucket with the given name. "
                                   "--internal marks it as euclid's own plumbing rather than somebody's bucket: it "
                                   "works in every way an ordinary bucket does, but is left out of list-buckets and "
                                   "the bucket count, so it does not clutter a listing for people who have no reason "
                                   "to act on it. Hidden, not protected - anyone who knows the name can still use it. "
                                   "Use \"esm set-bucket-internal\" to change this afterwards.\n\n"
                                   "--priority is for the notifications a subscription of this bucket produces, not "
                                   "for the bucket: a bucket is not consumed from and has nothing to do with one. "
                                   "Omit it and the queue a notification lands in applies its own default, which is "
                                   "what happens today. See \"esm set-bucket-priority\".",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::ESM::CreateBucketRequest request;
        request.name = vm["name"].as<std::string>();
        request.internal = vm["internal"].as<bool>();
        request.priority = vm["priority"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("esm", "create-bucket", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: create-bucket failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EsmCli::deleteBucket(const std::vector<std::string> &args) const {
        po::options_description desc("delete bucket options", kHelpLineLength);
        desc.add_options()
                ("bucket,b", po::value<std::string>()->required(), "bucket name; a full ERN also works and is what reaches another namespace")
                ("async", po::bool_switch()->default_value(false), "return at once and remove the objects in the background; for buckets too large to empty within one request")
                ("if-empty", po::bool_switch()->default_value(false), "refuse unless the bucket is empty, instead of deleting what is in it");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "delete-bucket", "--bucket <name|ern> [--async] [--if-empty]",
                                   "Deletes a storage bucket identified by its Euclid resource name (ERN), "
                                   "along with every object it contains - their stored files are removed and one "
                                   "\"esm.object.deleted\" event is published per object, exactly as if each had been "
                                   "deleted on its own, so anything listening for objects in the bucket learns what "
                                   "went. Use \"esm purge-bucket\" to empty a bucket while keeping it, optionally "
                                   "restricted to a key prefix. "
                                   "Give --async for a bucket large enough that emptying it takes minutes: the request is answered at once "
                                   "with HTTP 202, and a background thread inside ESM removes the objects and then the bucket - which stays "
                                   "listed, and still deletable, until it is genuinely gone. Without it the call sits there until the "
                                   "gateway times out while the removal carries on unseen behind it. This cannot be undone. "
                                   "Give --if-empty to make it undoable by never being done: the bucket goes only while it holds "
                                   "nothing, and one with objects in it is left alone and reported with HTTP 409 naming how many. "
                                   "That is the form for scripts and provisioning - removing a line from a file should not be able "
                                   "to destroy a bucket full of deliveries.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::ESM::DeleteBucketRequest request;
        request.ern = vm["bucket"].as<std::string>();
        request.ifEmpty = vm["if-empty"].as<bool>();

        auto body = boost::json::value_from(request);
        if (vm["async"].as<bool>()) body.as_object()["async"] = true;

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            if (const HttpResponse response = client.Post("esm", "delete-bucket", body); !response.IsSuccess()) {
                std::cerr << "error: delete-bucket failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EsmCli::listBuckets(const std::vector<std::string> &args) const {
        po::options_description desc("list buckets options", kHelpLineLength);
        desc.add_options()
                ("prefix,p", po::value<std::string>(), "bucket name prefix")
                ("regex,r", po::value<std::string>(), "only buckets whose name matches this regular expression (MongoDB/PCRE syntax), anywhere in "
                 "the name unless anchored with ^ or $; not together with --prefix")
                ("page-size,s", po::value<long>()->default_value(-1), "page size")
                ("page-index,i", po::value<long>()->default_value(-1), "page index")
                ("sort-column,c", po::value<std::string>()->default_value("name"), "sort column")
                ("sort-direction,d", po::value<std::string>()->default_value("asc"), "sort direction")
                ("include-internal", po::bool_switch(), "include euclid's internal buckets (administrators only)");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "list-buckets", "[--prefix <prefix> | --regex <pattern>] [--page-size <n>] [--page-index <n>] [--sort-column <column>] [--sort-direction <direction>] [--include-internal]",
                                   "Lists storage buckets, optionally filtered by name prefix or by a regular expression over the name, and paginated. "
                                   "Paginated: page-size defaults to 10, page-index to 0,"
                                   " sort-column to \"created\" and sort-direction to \"asc\". The expression is matched by MongoDB (PCRE) and finds "
                                   "names that contain a match anywhere - \"export$\" for names ending in export, \"^abc\\d+\" for names starting "
                                   "with abc and a number. total in the answer counts the matching buckets.\n\n"
                                   "Euclid's own buckets are left out unless --include-internal is given, and that is honoured for administrators only. "
                                   "The bucket EAP deploys applications from is one of them - see \"esm set-bucket-internal\" for what the flag means.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::ESM::ListBucketsRequest request;
        request.pageSize = vm["page-size"].as<long>();
        request.pageIndex = vm["page-index"].as<long>();
        request.sortColumn = vm["sort-column"].as<std::string>();
        // Parsed since the option was added and never sent, so "--sort-direction desc" listed
        // ascending and said nothing about it.
        request.sortDirection = vm["sort-direction"].as<std::string>();
        request.includeInternal = vm["include-internal"].as<bool>();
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
            const HttpResponse response = client.Post("esm", "list-buckets", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: list-buckets failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EsmCli::getBucketCount(const std::vector<std::string> &args) const {
        po::options_description desc("get bucket count options", kHelpLineLength);
        desc.add_options()
                ("prefix,p", po::value<std::string>(), "only count buckets whose name starts with this")
                ("regex,r", po::value<std::string>(), "only count buckets whose name matches this regular expression (MongoDB/PCRE syntax), "
                 "anywhere in the name unless anchored with ^ or $; not together with --prefix")
                ("include-internal", po::bool_switch(), "count euclid's internal buckets too (administrators only)");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "get-bucket-count", "[--prefix <prefix> | --regex <pattern>] [--include-internal]",
                                   "Counts the buckets of the session's account and namespace, optionally only those whose name starts "
                                   "with a prefix or matches a regular expression. Prints {count}, with the filter echoed back as prefix "
                                   "and matchType, because a bare number does not say what it counted.\n\n"
                                   "Euclid's own buckets are left out unless --include-internal is given, and that is honoured for "
                                   "administrators only - the same rule list-buckets follows, whose total this is.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        if (vm.contains("prefix") && vm.contains("regex")) {
            // One search text per request: the server reads the pattern from the same field.
            std::cerr << "error: --prefix and --regex cannot be combined; anchor the expression instead: --regex '^prefix...'" << std::endl;
            return 1;
        }

        // The count list-buckets already answers with: its total is the server counting the
        // buckets the filter matches, independent of the page. One bucket per page rather than
        // none, since a page size of zero means "no paging" and would send every bucket back.
        Dto::ESM::ListBucketsRequest request;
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
            const HttpResponse response = client.Post("esm", "list-buckets", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: get-bucket-count failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }

            const auto *answer = response.body.if_object();
            const auto *total = answer ? answer->if_contains("total") : nullptr;
            if (total == nullptr || !total->is_number()) {
                std::cerr << "error: get-bucket-count: the server's answer carries no total: " << boost::json::serialize(response.body) << std::endl;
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

    int EsmCli::existsBucket(const std::vector<std::string> &args) const {

        po::options_description desc("exists bucket options", kHelpLineLength);
        desc.add_options()("bucket,b", po::value<std::string>()->required(), "bucket name or ERN");

        if (IsHelpRequest(args)) {
            PrintActionHelp("esm", "exists-bucket", "--bucket <name>",
                            "Answers whether a bucket exists as an exit code, for use in a script: 0 if it "
                            "exists, 1 if it does not, 2 if the question could not be answered at all - an "
                            "expired session, an unreachable gateway, a refused permission. Writes \"true\" "
                            "or \"false\" to stdout and nothing else. Use as: "
                            "if euclid-cli esm exists-bucket -b mine; then ...",
                            desc);
            return Exists::kYes;
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            // A missing --bucket is not "the bucket is absent", it is a broken command line.
            return Exists::Unknown("exists-bucket", ex.what());
        }

        Dto::ESM::GetBucketErnRequest request;
        request.name = vm["bucket"].as<std::string>();

        // A bucket, not an object in one: exists-bucket asks whether the container is there.
        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("esm", "get-bucket-ern", boost::json::value_from(request));
            return Exists::FromLookup("exists-bucket", response.statusCode, response.IsSuccess(), response.body);
        } catch (const std::exception &ex) {
            // Never reached the gateway at all, which is the case a script most needs not to read
            // as "false" - see Exists.
            return Exists::Unknown("exists-bucket", ex.what());
        }
    }

    int EsmCli::existsObject(const std::vector<std::string> &args) const {

        po::options_description desc("exists object options", kHelpLineLength);
        desc.add_options()
                ("bucket,b", po::value<std::string>()->required(), "the object's bucket; a name is enough, a full ERN also works")
                ("key,k", po::value<std::string>()->required(), "the object's key within the bucket");

        if (IsHelpRequest(args)) {
            PrintActionHelp("esm", "exists-object", "--bucket <name|ern> --key <key>",
                            "Answers whether an object exists as an exit code, for use in a script: 0 if it "
                            "exists, 1 if it does not, 2 if the question could not be answered at all - an "
                            "expired session, an unreachable gateway, a refused permission, a bucket that is "
                            "not there. Writes \"true\" or \"false\" to stdout and nothing else. The key is "
                            "matched exactly. An object still being uploaded counts as not there: it has no "
                            "bytes to read yet. Use as: "
                            "if euclid-cli esm exists-object -b file-delivery -k USER123/a.xml; then ...",
                            desc);
            return Exists::kYes;
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            // A missing --key is not "the object is absent", it is a broken command line.
            return Exists::Unknown("exists-object", ex.what());
        }

        const auto bucket = vm["bucket"].as<std::string>();
        const auto key = vm["key"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);

            // The bucket first: get-object-size answers 404 alike for a bucket that is not there and
            // a key that is not in it, and "no" about a mistyped bucket name is the wrong answer -
            // a script would go on to upload, or to report a file missing, on the strength of it.
            // get-bucket rather than get-bucket-ern, which takes only a name: --bucket may be either.
            Dto::ESM::GetBucketRequest bucketRequest;
            if (bucket.starts_with("ern:")) {
                bucketRequest.ern = bucket;
            } else {
                bucketRequest.name = bucket;
            }
            const HttpResponse bucketResponse = client.Post("esm", "get-bucket", boost::json::value_from(bucketRequest));
            if (bucketResponse.statusCode == 404) return Exists::Unknown("exists-object", "no such bucket: " + bucket);
            if (!bucketResponse.IsSuccess()) {
                return Exists::Unknown("exists-object", "HTTP " + std::to_string(bucketResponse.statusCode) + ": " + boost::json::serialize(bucketResponse.body));
            }

            // The object's record, by bucket and key, without its bytes: get-object-size reads one
            // row, whatever the object's size, and is permission-checked against the bucket before
            // it looks - so a caller without a grant learns nothing about which keys exist.
            const HttpResponse response = client.Post("esm", "get-object-size", boost::json::object{{"bucketErn", bucket}, {"key", key}});
            // 409: the record is there but the upload has not completed - no bytes to read yet.
            if (response.statusCode == 409) return Exists::Answer(false);
            return Exists::FromLookup("exists-object", response.statusCode, response.IsSuccess(), response.body);
        } catch (const std::exception &ex) {
            // Never reached the gateway at all, which is the case a script most needs not to read
            // as "false" - see Exists.
            return Exists::Unknown("exists-object", ex.what());
        }
    }

    int EsmCli::getBucketErn(const std::vector<std::string> &args) const {
        po::options_description desc("get bucket ern options", kHelpLineLength);
        desc.add_options()
                ("name,n", po::value<std::string>()->required(), "name");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "get-bucket-ern", "--name <name>",
                                   "Resolves the Euclid resource name (ERN) of a bucket by its name.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::ESM::GetBucketErnRequest request;
        request.name = vm["name"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("esm", "get-bucket-ern", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: get-bucket-ern failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EsmCli::getBucket(const std::vector<std::string> &args) const {
        po::options_description desc("get bucket options", kHelpLineLength);
        desc.add_options()
                ("bucket,b", po::value<std::string>()->required(), "bucket name; a full ERN also works and is what reaches another namespace");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "get-bucket", "--bucket <name|ern>",
                                   "Shows one bucket as JSON: its ERN, the account and namespace it belongs to, its size "
                                   "and object count, whether it is encrypted, its tags and when it was created.\n\n"
                                   "The same description \"list-buckets\" gives of each of its own, for one bucket asked "
                                   "for by name - so what a listing shows and what this shows cannot drift apart.\n\n"
                                   "A name is resolved in the session's own account and namespace, which is where "
                                   "\"create-bucket\" would have put it; an ERN names one bucket in the installation and "
                                   "is what reaches another namespace's.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        // Sent as whichever of the two it is, rather than always as an ERN: the server resolves a
        // name against the caller's own account and namespace, and a name put in the ERN field
        // would simply not be found.
        const auto bucket = vm["bucket"].as<std::string>();
        Dto::ESM::GetBucketRequest request;
        if (bucket.starts_with("ern:")) {
            request.ern = bucket;
        } else {
            request.name = bucket;
        }

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("esm", "get-bucket", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: get-bucket failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EsmCli::getBucketSize(const std::vector<std::string> &args) const {
        po::options_description desc("get bucket size options", kHelpLineLength);
        desc.add_options()
                ("bucket,b", po::value<std::string>()->required(), "bucket name; a full ERN also works and is what reaches another namespace");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "get-bucket-size", "--bucket <name|ern>",
                                   "Returns the bucket size in bytes.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::ESM::GetBucketSizeRequest request;
        request.ern = vm["bucket"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("esm", "get-bucket-size", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: get-bucket-size failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EsmCli::getObjectSize(const std::vector<std::string> &args) const {
        po::options_description desc("get object size options", kHelpLineLength);
        desc.add_options()
                ("bucket,b", po::value<std::string>(), "the object's bucket; a name is enough, a full ERN also works")
                ("key,k", po::value<std::string>(), "the object's key within the bucket")
                ("ern,e", po::value<std::string>(), "the object's ERN, instead of --bucket and --key")
                ("bytes", po::bool_switch(), "print the size alone, as a number, for a script");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "get-object-size", "(--bucket <name|ern> --key <key> | --ern <object ern>) [--bytes]",
                                   "Returns an object's size in bytes, without downloading it. An object whose upload has "
                                   "not finished has no final size yet, and is refused saying so. With --bytes only the "
                                   "number is printed, e.g. size=$(euclid-cli esm get-object-size -b incoming -k a.xml --bytes).",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        boost::json::object request;
        if (vm.contains("ern") && !vm.contains("bucket") && !vm.contains("key")) {
            request["ern"] = vm["ern"].as<std::string>();
        } else if (!vm.contains("ern") && vm.contains("bucket") && vm.contains("key")) {
            request["bucketErn"] = vm["bucket"].as<std::string>();
            request["key"] = vm["key"].as<std::string>();
        } else {
            std::cerr << "error: name the object either with --bucket and --key, or with --ern\n";
            return 1;
        }

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("esm", "get-object-size", request);
            if (!response.IsSuccess()) {
                std::cerr << "error: get-object-size failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            if (vm["bytes"].as<bool>()) {
                std::cout << Core::GetLongValue(response.body, "size") << std::endl;
                return 0;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    std::optional<boost::json::value> EsmCli::putObject(const std::string &bucketErn, const std::string &key, const std::string &data) const {
        const std::vector<std::pair<std::string, std::string> > headers{
            {"x-euclid-bucket-ern", bucketErn},
            {"x-euclid-key", key},
        };

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.PostBinary("esm", "put-object", headers, data);
            if (!response.IsSuccess()) {
                std::cerr << "error: put-object failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return std::nullopt;
            }
            return response.body;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return std::nullopt;
        }
    }

    std::optional<std::string> EsmCli::createUpload(const std::string &bucketErn, const std::string &key, const int concurrency) const {
        Dto::ESM::CreateUploadRequest request;
        request.bucketErn = bucketErn;
        request.key = key;

        // Declares the concurrency the upload is about to use so the gateway's autoscaler can
        // ramp storage instances toward it directly instead of waiting to sample busy instances -
        // see ServiceController::declareExpectedConcurrency()'s doc comment for why that reactive
        // sampling alone falls short for this workload (many short-lived part uploads).
        const std::vector<std::pair<std::string, std::string> > headers{
            {"x-euclid-expected-concurrency", std::to_string(concurrency)},
        };

        // Retried on 5xx exactly like uploadPart() below. Safe to repeat: the object row the server
        // seeds is upserted on bucketErn+key, so a second attempt updates the same row rather than
        // adding another one - the only cost of a retry is the scratch directory the abandoned
        // upload ID left behind.
        for (int attempt = 1; attempt <= kMaxPartAttempts; ++attempt) {
            const bool lastAttempt = attempt == kMaxPartAttempts;

            try {
                const HttpClient client(_endpoint, _authentication, _caCertPath);
                const HttpResponse response = client.Post("esm", "create-upload", boost::json::value_from(request), headers);
                if (response.IsSuccess()) {
                    return boost::json::value_to<Dto::ESM::CreateUploadResponse>(response.body).uploadId;
                }

                if (response.statusCode < 500 || lastAttempt) {
                    std::cerr << "error: create-upload failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                    return std::nullopt;
                }
                std::cerr << "warning: create-upload failed (attempt " << attempt << "/" << kMaxPartAttempts << ", HTTP " << response.statusCode << "), retrying..." << std::endl;
            } catch (const std::exception &ex) {
                if (lastAttempt) {
                    std::cerr << "error: " << ex.what() << std::endl;
                    return std::nullopt;
                }
                std::cerr << "warning: create-upload failed (attempt " << attempt << "/" << kMaxPartAttempts << "): " << ex.what() << ", retrying..." << std::endl;
            }

            std::this_thread::sleep_for(kPartRetryBaseDelay * attempt);
        }
        return std::nullopt; // unreachable
    }

    // upload-part does NOT conform to the JSON in/out convention every other action uses here -
    // uploadId/partNumber ride as headers and data goes as a raw "application/octet-stream" body
    // instead of a base64 JSON field, to speed up transfer of what's typically the bulk of an
    // upload's bytes. It's internal-only (uploadFile() is the only caller), so there's no external
    // client relying on a stable JSON schema for it.
    bool EsmCli::uploadPart(const std::string &uploadId, const long partNumber, const std::string &data) const {
        const std::vector<std::pair<std::string, std::string> > headers{
            {"x-euclid-upload-id", uploadId},
            {"x-euclid-part-number", std::to_string(partNumber)},
        };

        for (int attempt = 1; attempt <= kMaxPartAttempts; ++attempt) {
            const bool lastAttempt = attempt == kMaxPartAttempts;

            try {
                const HttpClient client(_endpoint, _authentication, _caCertPath);
                const HttpResponse response = client.PostBinary("esm", "upload-part", headers, data);
                if (response.IsSuccess()) return true;

                // A 4xx means the request itself is wrong (bad upload ID, malformed part, etc.) -
                // retrying won't change that. 5xx/network failures are the transient kind retries
                // are for.
                const bool retryable = response.statusCode >= 500;
                const std::lock_guard lock(CerrMutex());
                if (!retryable || lastAttempt) {
                    std::cerr << "error: upload-part failed for part " << partNumber << " (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                    return false;
                }
                std::cerr << "warning: upload-part failed for part " << partNumber << " (attempt " << attempt << "/" << kMaxPartAttempts << ", HTTP " << response.statusCode << "), retrying..." << std::endl;
            } catch (const std::exception &ex) {
                const std::lock_guard lock(CerrMutex());
                if (lastAttempt) {
                    std::cerr << "error: upload-part failed for part " << partNumber << " after " << kMaxPartAttempts << " attempts: " << ex.what() << std::endl;
                    return false;
                }
                std::cerr << "warning: upload-part failed for part " << partNumber << " (attempt " << attempt << "/" << kMaxPartAttempts << "): " << ex.what() << ", retrying..." << std::endl;
            }

            std::this_thread::sleep_for(kPartRetryBaseDelay * attempt);
        }
        return false; // unreachable
    }

    std::optional<boost::json::value> EsmCli::completeUpload(const std::string &uploadId) const {
        Dto::ESM::CompleteUploadRequest request;
        request.uploadId = uploadId;

        // Retried on 5xx like createUpload() above, and for the same reason: failing here discards
        // every part already uploaded. Safe to repeat as long as the request is rejected before the
        // server takes ownership of the staged parts - it validates and hands assembly to a
        // background pass, so a 5xx from that validation means nothing was consumed. An upload the
        // server did accept fails a retry with 404 (upload not found), which is not retried.
        for (int attempt = 1; attempt <= kMaxPartAttempts; ++attempt) {
            const bool lastAttempt = attempt == kMaxPartAttempts;

            try {
                const HttpClient client(_endpoint, _authentication, _caCertPath);
                const HttpResponse response = client.Post("esm", "complete-upload", boost::json::value_from(request));
                if (response.IsSuccess()) return response.body;

                if (response.statusCode < 500 || lastAttempt) {
                    std::cerr << "error: complete-upload failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                    return std::nullopt;
                }
                std::cerr << "warning: complete-upload failed (attempt " << attempt << "/" << kMaxPartAttempts << ", HTTP " << response.statusCode << "), retrying..." << std::endl;
            } catch (const std::exception &ex) {
                if (lastAttempt) {
                    std::cerr << "error: " << ex.what() << std::endl;
                    return std::nullopt;
                }
                std::cerr << "warning: complete-upload failed (attempt " << attempt << "/" << kMaxPartAttempts << "): " << ex.what() << ", retrying..." << std::endl;
            }

            std::this_thread::sleep_for(kPartRetryBaseDelay * attempt);
        }
        return std::nullopt; // unreachable
    }

    BinaryHttpResponse EsmCli::getObject(const std::string &bucketErn, const std::string &key, const long maxInlineSize, const std::string &versionId) const {
        std::vector<std::pair<std::string, std::string> > headers{
            {"x-euclid-bucket-ern", bucketErn},
            {"x-euclid-key", key},
            {"x-euclid-part-size", std::to_string(maxInlineSize)},
        };
        if (!versionId.empty()) headers.emplace_back("x-euclid-version-id", versionId);

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            return client.PostForBinary("esm", "get-object", headers);
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return {.statusCode = 0};
        }
    }

    std::optional<Dto::ESM::CreateDownloadResponse> EsmCli::createDownload(const std::string &bucketErn, const std::string &key, const int concurrency, const std::string &versionId) const {
        Dto::ESM::CreateDownloadRequest request;
        request.bucketErn = bucketErn;
        request.key = key;
        request.versionId = versionId;

        // Declares the concurrency the download is about to use so the gateway's autoscaler can
        // ramp storage instances toward it directly instead of waiting to sample busy instances -
        // see createUpload()'s identical comment. Without this, downloadFile()'s burst of part
        // requests arrives faster than reactive sampling can react to, so the autoscaler ends up
        // thrashing (spinning up an instance, letting it go idle, tearing it down, repeat) instead
        // of holding a steady pool sized for the declared concurrency.
        const std::vector<std::pair<std::string, std::string> > headers{
            {"x-euclid-expected-concurrency", std::to_string(concurrency)},
        };

        // Retried on 5xx exactly like createUpload() and downloadPart(). Safe to repeat: the
        // download session it opens is server-side scratch state keyed by a fresh download ID, so a
        // retried attempt starts a new one and the abandoned session is simply never used.
        for (int attempt = 1; attempt <= kMaxPartAttempts; ++attempt) {
            const bool lastAttempt = attempt == kMaxPartAttempts;

            try {
                const HttpClient client(_endpoint, _authentication, _caCertPath);
                const HttpResponse response = client.Post("esm", "create-download", boost::json::value_from(request), headers);
                if (response.IsSuccess()) {
                    return boost::json::value_to<Dto::ESM::CreateDownloadResponse>(response.body);
                }

                if (response.statusCode < 500 || lastAttempt) {
                    std::cerr << "error: create-download failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                    return std::nullopt;
                }
                std::cerr << "warning: create-download failed (attempt " << attempt << "/" << kMaxPartAttempts << ", HTTP " << response.statusCode << "), retrying..." << std::endl;
            } catch (const std::exception &ex) {
                if (lastAttempt) {
                    std::cerr << "error: " << ex.what() << std::endl;
                    return std::nullopt;
                }
                std::cerr << "warning: create-download failed (attempt " << attempt << "/" << kMaxPartAttempts << "): " << ex.what() << ", retrying..." << std::endl;
            }

            std::this_thread::sleep_for(kPartRetryBaseDelay * attempt);
        }
        return std::nullopt; // unreachable
    }

    // download-part does NOT conform to the JSON in/out convention every other action uses here -
    // downloadId/partNumber/partSize ride as headers, and the response body is raw
    // "application/octet-stream" bytes instead of JSON (see HttpClient::PostForBinary()). It's
    // internal-only (downloadFile() is the only caller), so there's no external client relying on
    // a stable JSON schema for it.
    bool EsmCli::downloadPart(const std::string &downloadId, const long partNumber, const long partSize, const std::string &filePath) const {
        const std::vector<std::pair<std::string, std::string> > headers{
            {"x-euclid-download-id", downloadId},
            {"x-euclid-part-number", std::to_string(partNumber)},
            {"x-euclid-part-size", std::to_string(partSize)},
        };

        for (int attempt = 1; attempt <= kMaxPartAttempts; ++attempt) {
            const bool lastAttempt = attempt == kMaxPartAttempts;

            try {
                const HttpClient client(_endpoint, _authentication, _caCertPath);
                const BinaryHttpResponse response = client.PostForBinary("esm", "download-part", headers);
                if (response.IsSuccess()) {
                    // A separate file handle per part rather than one shared across all worker
                    // futures: parts land in this function concurrently (up to <concurrency> at a
                    // time), and each only ever writes its own non-overlapping byte range, so
                    // independent handles avoid contending on a shared std::fstream's single file
                    // position for no benefit.
                    std::fstream out(filePath, std::ios::binary | std::ios::in | std::ios::out);
                    if (!out.is_open()) {
                        const std::lock_guard lock(CerrMutex());
                        std::cerr << "error: could not open file '" << filePath << "' to write part " << partNumber << "\n";
                        return false;
                    }
                    out.seekp((partNumber - 1) * partSize);
                    out.write(response.data.data(), static_cast<std::streamsize>(response.data.size()));
                    return true;
                }

                // A 4xx means the request itself is wrong (bad download ID, malformed part, etc.) -
                // retrying won't change that. 5xx/network failures are the transient kind retries
                // are for.
                const bool retryable = response.statusCode >= 500;
                const std::lock_guard lock(CerrMutex());
                if (!retryable || lastAttempt) {
                    std::cerr << "error: download-part failed for part " << partNumber << " (HTTP " << response.statusCode << "): " << boost::json::serialize(response.errorBody) << std::endl;
                    return false;
                }
                std::cerr << "warning: download-part failed for part " << partNumber << " (attempt " << attempt << "/" << kMaxPartAttempts << ", HTTP " << response.statusCode << "), retrying..." << std::endl;
            } catch (const std::exception &ex) {
                const std::lock_guard lock(CerrMutex());
                if (lastAttempt) {
                    std::cerr << "error: download-part failed for part " << partNumber << " after " << kMaxPartAttempts << " attempts: " << ex.what() << std::endl;
                    return false;
                }
                std::cerr << "warning: download-part failed for part " << partNumber << " (attempt " << attempt << "/" << kMaxPartAttempts << "): " << ex.what() << ", retrying..." << std::endl;
            }

            std::this_thread::sleep_for(kPartRetryBaseDelay * attempt);
        }
        return false; // unreachable
    }

    bool EsmCli::completeDownload(const std::string &downloadId) const {
        Dto::ESM::CompleteDownloadRequest request;
        request.downloadId = downloadId;

        // Retried on 5xx like completeUpload(), and for the same reason: failing here throws away
        // every part already downloaded. Safe to repeat - it only releases the session's server-side
        // scratch state, and a session already released fails a retry with 404, which is not retried.
        for (int attempt = 1; attempt <= kMaxPartAttempts; ++attempt) {
            const bool lastAttempt = attempt == kMaxPartAttempts;

            try {
                const HttpClient client(_endpoint, _authentication, _caCertPath);
                const HttpResponse response = client.Post("esm", "complete-download", boost::json::value_from(request));
                if (response.IsSuccess()) return true;

                if (response.statusCode < 500 || lastAttempt) {
                    std::cerr << "error: complete-download failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                    return false;
                }
                std::cerr << "warning: complete-download failed (attempt " << attempt << "/" << kMaxPartAttempts << ", HTTP " << response.statusCode << "), retrying..." << std::endl;
            } catch (const std::exception &ex) {
                if (lastAttempt) {
                    std::cerr << "error: " << ex.what() << std::endl;
                    return false;
                }
                std::cerr << "warning: complete-download failed (attempt " << attempt << "/" << kMaxPartAttempts << "): " << ex.what() << ", retrying..." << std::endl;
            }

            std::this_thread::sleep_for(kPartRetryBaseDelay * attempt);
        }
        return false; // unreachable
    }

    int EsmCli::uploadOneFile(const std::string &bucketErn, const std::string &key, const std::string &filePath, long partSize, int concurrency, boost::json::value &outResult) const {

        // A caller that has no opinion about how the file is cut up says so by passing nothing,
        // and gets the same defaults "esm upload-file" would have applied - the configured ones,
        // not whatever constant happened to be nearest.
        if (partSize <= 0) partSize = DefaultPartSize();
        if (concurrency <= 0) concurrency = DefaultConcurrency();

        std::error_code fsEc;
        const auto fileSize = std::filesystem::file_size(filePath, fsEc);
        if (fsEc) {
            std::cerr << "error: could not stat file '" << filePath << "': " << fsEc.message() << std::endl;
            return 1;
        }

        std::ifstream in(filePath, std::ios::binary);
        if (!in.is_open()) {
            std::cerr << "error: could not open file '" << filePath << "'\n";
            return 1;
        }

        // Objects that fit under a single part skip multipart entirely: put-object stores them in
        // one request/response round trip instead of paying for create-upload + one upload-part +
        // complete-upload, none of which buys anything when there's only ever going to be one part.
        if (fileSize < static_cast<std::uintmax_t>(partSize)) {
            std::string data(static_cast<std::size_t>(fileSize), '\0');
            if (fileSize > 0) {
                in.read(data.data(), static_cast<std::streamsize>(fileSize));
                data.resize(static_cast<std::size_t>(in.gcount()));
            }
            const auto result = putObject(bucketErn, key, data);
            if (!result) return 1;
            outResult = *result;
            return 0;
        }

        const auto uploadId = createUpload(bucketErn, key, concurrency);
        if (!uploadId) return 1;

        // Bounded pipeline: parts are read from disk sequentially (cheap, and std::ifstream isn't
        // safe to read concurrently) but their uploads run in the background, up to <concurrency>
        // at a time, so network latency for one part overlaps with reading/uploading the next.
        bool ok = true;
        std::vector<std::future<bool> > inFlight;

        // Reaps ANY finished future, not just the oldest submission: a plain FIFO wait-on-front
        // means one slow-for-any-reason part (retry backoff, a scheduling hiccup, whatever) blocks
        // the entire pipeline from submitting new work even while every other slot has long since
        // finished - observed in practice as long flat stretches with zero progress followed by a
        // burst once the stuck one finally resolves. Polling for whichever slot finishes first
        // keeps all <concurrency> slots genuinely busy instead of head-of-line-blocked on one.
        const auto reapOneCompleted = [&]() -> bool {
            for (auto it = inFlight.begin(); it != inFlight.end(); ++it) {
                if (it->wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
                    if (!it->get()) ok = false;
                    inFlight.erase(it);
                    return true;
                }
            }
            return false;
        };

        const auto waitForSlot = [&] {
            while (!reapOneCompleted()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        };

        const auto submitPart = [&](const long partNumber, std::string data) {
            if (static_cast<int>(inFlight.size()) >= concurrency) waitForSlot();
            inFlight.push_back(std::async(std::launch::async, [this, id = *uploadId, partNumber, data = std::move(data)] {
                return uploadPart(id, partNumber, data);
            }));
        };

        if (fileSize == 0) {
            submitPart(1, {});
        } else {
            std::vector<char> buffer(static_cast<std::size_t>(partSize));
            long partNumber = 1;
            while (ok && (in.read(buffer.data(), static_cast<std::streamsize>(buffer.size())) || in.gcount() > 0)) {
                submitPart(partNumber, std::string(buffer.data(), static_cast<std::size_t>(in.gcount())));
                ++partNumber;
            }
        }

        while (!inFlight.empty()) waitForSlot();
        if (!ok) return 1;

        const auto result = completeUpload(*uploadId);
        if (!result) return 1;

        outResult = *result;
        return 0;
    }

    int EsmCli::uploadFile(const std::vector<std::string> &args) const {
        po::options_description desc("upload file options", kHelpLineLength);
        desc.add_options()
                ("bucket,b", po::value<std::string>()->required(), "bucket ERN of the target bucket")
                ("key,k", po::value<std::string>()->required(), "destination key (path) within the bucket")
                ("file,f", po::value<std::string>()->required(), "local file to upload")
                ("part-size,s", po::value<long>()->default_value(DefaultPartSize()), "part size in bytes")
                ("concurrency,j", po::value<int>()->default_value(DefaultConcurrency()), "number of parts to upload in parallel");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "upload-file", "--bucket <name|ern> --key <key> --file <path> [--part-size <bytes>] [--concurrency <n>]",
                                   "Uploads a local file to a bucket. Files smaller than --part-size are stored in a single request; "
                                   "larger files are transparently split into parts for a multipart upload, uploading up to <concurrency> "
                                   "parts at a time in background threads.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        const auto bucketErn = vm["bucket"].as<std::string>();
        const auto key = vm["key"].as<std::string>();
        const auto filePath = vm["file"].as<std::string>();
        const auto partSize = vm["part-size"].as<long>();
        const auto concurrency = std::max(1, vm["concurrency"].as<int>());

        boost::json::value result;
        if (uploadOneFile(bucketErn, key, filePath, partSize, concurrency, result) != 0) return 1;

        Core::WriteJson(std::cout, result, _pretty);
        return 0;
    }

    int EsmCli::abortUpload(const std::vector<std::string> &args) const {
        po::options_description desc("abort upload options", kHelpLineLength);
        desc.add_options()
                ("upload-id,u", po::value<std::string>()->required(), "the upload to discard, as create-upload returned it");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "abort-upload", "--upload-id <id>",
                                   "Throws away a multipart upload that will not be finished: its staged parts, and - for a "
                                   "first upload - the object row that was seeded for bytes which never arrived. "
                                   "\n\n"
                                   "A re-upload's object row is left exactly as it is. That row is the previous version of "
                                   "the object: still published, still readable, and not this upload's to delete. The answer "
                                   "says which happened in \"objectRemoved\", because \"the upload is gone\" and \"the object "
                                   "is gone\" are different outcomes and a caller cleaning up after a failure needs to know "
                                   "which one they got. "
                                   "\n\n"
                                   "upload-file does not need this: it completes or it fails within one command. What needs it "
                                   "is an upload nothing is driving any more - one whose client was killed, or one the API "
                                   "gateway abandoned because the body did not match the digest that was signed. An upload "
                                   "that has already completed answers 404, because there is no longer any such upload.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::ESM::AbortUploadRequest request;
        request.uploadId = vm["upload-id"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("esm", "abort-upload", boost::json::value_from(request));

            if (!response.IsSuccess()) {
                std::cerr << "error: abort-upload failed (HTTP " << response.statusCode << "): "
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

    int EsmCli::uploadDirectory(const std::vector<std::string> &args) const {
        po::options_description desc("upload directory options", kHelpLineLength);
        desc.add_options()
                ("bucket,b", po::value<std::string>()->required(), "bucket ERN of the target bucket")
                ("dir,d", po::value<std::string>()->required(), "local directory to upload")
                ("prefix,p", po::value<std::string>()->default_value(""), "prefix prepended to each object's key")
                ("recursive,r", po::bool_switch()->default_value(false), "recurse into subdirectories")
                ("part-size,s", po::value<long>()->default_value(DefaultPartSize()), "part size in bytes")
                ("concurrency,j", po::value<int>()->default_value(DefaultConcurrency()), "number of parts to upload in parallel, per file");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "upload-directory", "--bucket <name|ern> --dir <path> [--prefix <prefix>] [--recursive] [--part-size <bytes>] [--concurrency <n>]",
                                   "Uploads every file in a local directory to a bucket, one object per file. Each object's key is "
                                   "--prefix followed by the file's path relative to --dir (forward slashes regardless of platform). "
                                   "Without --recursive, only files directly inside --dir are uploaded; with it, subdirectories are "
                                   "walked too. Each file uses the same put-object/multipart logic as upload-file, chosen by its own "
                                   "size relative to --part-size.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        const auto bucketErn = vm["bucket"].as<std::string>();
        const auto dirPath = vm["dir"].as<std::string>();
        const auto prefix = vm["prefix"].as<std::string>();
        const bool recursive = vm["recursive"].as<bool>();
        const auto partSize = vm["part-size"].as<long>();
        const auto concurrency = std::max(1, vm["concurrency"].as<int>());

        std::error_code fsEc;
        const std::filesystem::path root(dirPath);
        if (!std::filesystem::is_directory(root, fsEc) || fsEc) {
            std::cerr << "error: '" << dirPath << "' is not a directory\n";
            return 1;
        }

        // Walked up front into a sorted list rather than uploaded while iterating, so the
        // directory_iterator is closed (and any transient walk error caught) before the first
        // upload starts, and files are processed in a deterministic order regardless of what
        // order the filesystem happens to hand them back in.
        std::vector<std::filesystem::path> files;
        std::error_code walkEc;
        constexpr auto walkOpts = std::filesystem::directory_options::skip_permission_denied;
        if (recursive) {
            for (auto it = std::filesystem::recursive_directory_iterator(root, walkOpts, walkEc);
                 !walkEc && it != std::filesystem::recursive_directory_iterator(); it.increment(walkEc)) {
                if (it->is_regular_file(walkEc)) files.push_back(it->path());
            }
        } else {
            for (auto it = std::filesystem::directory_iterator(root, walkOpts, walkEc);
                 !walkEc && it != std::filesystem::directory_iterator(); it.increment(walkEc)) {
                if (it->is_regular_file(walkEc)) files.push_back(it->path());
            }
        }
        if (walkEc) {
            std::cerr << "error: could not walk directory '" << dirPath << "': " << walkEc.message() << "\n";
            return 1;
        }
        std::ranges::sort(files);

        if (files.empty()) {
            std::cerr << "warning: no files found under '" << dirPath << "'" << (recursive ? "" : " (use --recursive to include subdirectories)") << "\n";
        }

        bool ok = true;
        boost::json::array results;
        for (const auto &file: files) {
            const auto relative = std::filesystem::relative(file, root, fsEc);
            const std::string key = prefix + (fsEc ? file.filename().string() : relative.generic_string());

            boost::json::value uploadResult;
            if (uploadOneFile(bucketErn, key, file.string(), partSize, concurrency, uploadResult) != 0) {
                std::cerr << "error: failed to upload '" << file.string() << "' to key '" << key << "'\n";
                ok = false;
                results.push_back(boost::json::object{{"key", key}, {"file", file.string()}, {"error", true}});
                continue;
            }
            results.push_back(boost::json::object{{"key", key}, {"file", file.string()}, {"result", uploadResult}});
        }

        Core::WriteJson(std::cout, results, _pretty);
        return ok ? 0 : 1;
    }

    int EsmCli::downloadOneFile(const std::string &bucketErn, const std::string &key, const std::string &filePath, const long partSize, const int concurrency, boost::json::value &outResult, const std::string &versionId) const {
        if (const auto parent = std::filesystem::path(filePath).parent_path(); !parent.empty()) {
            std::error_code mkEc;
            std::filesystem::create_directories(parent, mkEc);
            if (mkEc) {
                std::cerr << "error: could not create directory '" << parent.string() << "': " << mkEc.message() << "\n";
                return 1;
            }
        }

        // Objects that fit under a single part skip multipart entirely: get-object fetches them in
        // one request/response round trip instead of paying for create-download + one
        // download-part + complete-download. Unlike uploadOneFile() (which stats the local file
        // upfront and so already knows before making any request whether it's small), a download's
        // size isn't known until asked, so this is tried unconditionally first; HTTP 413 means the
        // object turned out to be too large, and the multipart path below takes over instead.
        constexpr int kPayloadTooLarge = 413;
        if (const auto inlineResponse = getObject(bucketErn, key, partSize, versionId); inlineResponse.statusCode != kPayloadTooLarge) {
            if (inlineResponse.statusCode == 0) return 1; // network failure, already printed
            if (!inlineResponse.IsSuccess()) {
                std::cerr << "error: get-object failed (HTTP " << inlineResponse.statusCode << "): " << boost::json::serialize(inlineResponse.errorBody) << std::endl;
                return 1;
            }

            std::ofstream out(filePath, std::ios::binary | std::ios::trunc);
            if (!out.is_open()) {
                std::cerr << "error: could not open file '" << filePath << "' for writing\n";
                return 1;
            }
            out.write(inlineResponse.data.data(), static_cast<std::streamsize>(inlineResponse.data.size()));
            out.close();

            outResult = boost::json::value{
                {"bucketErn", bucketErn},
                {"key", key},
                {"size", static_cast<long>(inlineResponse.data.size())},
                {"file", filePath},
            };
            return 0;
        }

        const auto created = createDownload(bucketErn, key, concurrency, versionId);
        if (!created) return 1;

        const auto &downloadId = created->downloadId;
        const auto totalSize = created->size;

        // Pre-sizes the destination file so worker threads below can each write their assigned
        // byte range directly at the right offset regardless of completion order - the download
        // equivalent of uploadOneFile() reading its source file sequentially while letting uploads
        // themselves complete out of order.
        {
            std::ofstream out(filePath, std::ios::binary | std::ios::trunc);
            if (!out.is_open()) {
                std::cerr << "error: could not open file '" << filePath << "' for writing\n";
                return 1;
            }
            if (totalSize > 0) {
                out.seekp(totalSize - 1);
                out.put('\0');
            }
        }

        // Bounded pipeline, same shape as uploadOneFile()'s: up to <concurrency> part downloads run
        // in the background at a time, and whichever slot finishes first is reaped so one
        // slow-for-any-reason part can't head-of-line-block the rest (see uploadOneFile()'s
        // reapOneCompleted() for why that matters in practice).
        bool ok = true;
        std::vector<std::future<bool> > inFlight;

        const auto reapOneCompleted = [&]() -> bool {
            for (auto it = inFlight.begin(); it != inFlight.end(); ++it) {
                if (it->wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
                    if (!it->get()) ok = false;
                    inFlight.erase(it);
                    return true;
                }
            }
            return false;
        };

        const auto waitForSlot = [&] {
            while (!reapOneCompleted()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        };

        const auto submitPart = [&](const long partNumber) {
            if (static_cast<int>(inFlight.size()) >= concurrency) waitForSlot();
            inFlight.push_back(std::async(std::launch::async, [this, downloadId, partNumber, partSize, filePath] {
                return downloadPart(downloadId, partNumber, partSize, filePath);
            }));
        };

        for (long offset = 0, partNumber = 1; offset < totalSize; offset += partSize, ++partNumber) {
            submitPart(partNumber);
        }

        while (!inFlight.empty()) waitForSlot();
        if (!ok) return 1;

        if (!completeDownload(downloadId)) return 1;

        outResult = boost::json::value{
            {"bucketErn", created->bucketErn},
            {"key", created->key},
            {"ern", created->ern},
            {"size", created->size},
            {"contentType", created->contentType},
            {"file", filePath},
        };
        return 0;
    }

    int EsmCli::downloadFile(const std::vector<std::string> &args) const {
        po::options_description desc("download file options", kHelpLineLength);
        desc.add_options()
                ("bucket,b", po::value<std::string>()->required(), "bucket ERN of the source bucket")
                ("key,k", po::value<std::string>()->required(), "key (path) of the object within the bucket")
                ("file,f", po::value<std::string>()->required(), "local destination file")
                ("part-size,s", po::value<long>()->default_value(DefaultPartSize()), "part size in bytes")
                ("concurrency,j", po::value<int>()->default_value(DefaultConcurrency()), "number of parts to download in parallel")
                ("version-id,V", po::value<std::string>()->default_value(""), "a non-current version to download instead of the current object; see list-object-versions");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "download-file", "--bucket <name|ern> --key <key> --file <path> [--part-size <bytes>] [--concurrency <n>] [--version-id <id>]",
                                   "Downloads an object from a bucket to a local file. Objects smaller than --part-size are fetched in a "
                                   "single request; larger objects are transparently split into parts for a multipart download, downloading "
                                   "up to <concurrency> parts at a time in background threads. In a bucket with versioning, --version-id "
                                   "downloads an earlier version of the object instead of the current one.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        const auto bucketErn = vm["bucket"].as<std::string>();
        const auto key = vm["key"].as<std::string>();
        const auto filePath = vm["file"].as<std::string>();
        const auto partSize = vm["part-size"].as<long>();
        const auto concurrency = std::max(1, vm["concurrency"].as<int>());

        boost::json::value result;
        if (downloadOneFile(bucketErn, key, filePath, partSize, concurrency, result, vm["version-id"].as<std::string>()) != 0) return 1;

        Core::WriteJson(std::cout, result, _pretty);
        return 0;
    }

    std::optional<std::vector<Dto::ESM::Object> > EsmCli::listAllObjects(const std::string &bucketErn, const std::string &prefix,
                                                                         const std::string &matchType) const {
        std::vector<Dto::ESM::Object> objects;

        for (long pageIndex = 0;; ++pageIndex) {
            constexpr long kPageSize = 1000;
            Dto::ESM::ListObjectsRequest request;
            request.bucketErn = bucketErn;
            request.prefix = prefix;
            request.matchType = matchType;
            request.pageSize = kPageSize;
            request.pageIndex = pageIndex;
            request.sortColumn = "key";

            try {
                const HttpClient client(_endpoint, _authentication, _caCertPath);
                const HttpResponse response = client.Post("esm", "list-objects", boost::json::value_from(request));
                if (!response.IsSuccess()) {
                    std::cerr << "error: list-objects failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                    return std::nullopt;
                }
                const auto page = boost::json::value_to<Dto::ESM::ListObjectsResponse>(response.body);
                objects.insert(objects.end(), page.objects.begin(), page.objects.end());
                if (static_cast<long>(page.objects.size()) < kPageSize) break;
            } catch (const std::exception &ex) {
                std::cerr << "error: " << ex.what() << std::endl;
                return std::nullopt;
            }
        }
        return objects;
    }

    int EsmCli::downloadBucket(const std::vector<std::string> &args) const {
        po::options_description desc("download bucket options", kHelpLineLength);
        desc.add_options()
                ("bucket,b", po::value<std::string>()->required(), "bucket ERN of the source bucket")
                ("dir,d", po::value<std::string>()->required(), "local directory to download into")
                ("prefix,p", po::value<std::string>()->default_value(""), "object key prefix filter")
                ("regex", po::value<std::string>(), "download every key matching this regular expression (MongoDB/PCRE syntax), anywhere in "
                 "the key unless anchored with ^ or $, each to its full key under --dir; not together with --prefix")
                ("recursive,r", po::bool_switch()->default_value(false), "recurse through all matching keys, not just direct descendants")
                ("part-size,s", po::value<long>()->default_value(DefaultPartSize()), "part size in bytes")
                ("concurrency,j", po::value<int>()->default_value(DefaultConcurrency()), "number of parts to download in parallel, per file")
                ("zip,z", po::value<std::string>(), "also pack --dir's contents into a ZIP archive at this path once downloaded");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "download-bucket", "--bucket <name|ern> --dir <path> [--prefix <prefix> [--recursive] | --regex <pattern>] [--part-size <bytes>] [--concurrency <n>] [--zip <path>]",
                                   "Downloads objects from a bucket to a local directory, one file per object. Without --recursive, only "
                                   "an object's direct descendants are downloaded - keys matching --prefix with no further '/' after it; "
                                   "with --recursive, every key matching --prefix is downloaded, however deeply nested. Each local file's "
                                   "path is --dir followed by the object's key with --prefix stripped off the front.\n\n"
                                   "With --regex instead, every key the expression matches is downloaded, however deeply nested, and "
                                   "each file's path is --dir followed by the whole key - there is no prefix to strip, and two matches "
                                   "in different directories must not land on the same file. --recursive changes nothing then. The "
                                   "expression is matched by MongoDB (PCRE) and finds keys that contain a match anywhere - \"\\.xml$\" "
                                   "for every .xml file, \"^USER123/.*_wk29_\" for the wk29 files under USER123/. One that starts with ^ "
                                   "and a literal can be narrowed with the key index; any other has every key of the bucket looked at.\n\n"
                                   "Each object uses the "
                                   "same get-object/multipart logic as download-file, chosen by its own size relative to --part-size. If "
                                   "--zip is given, --dir's contents are additionally packed into a ZIP archive at that path once every "
                                   "object has been downloaded; the files downloaded under --dir are left in place.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        const auto bucketErn = vm["bucket"].as<std::string>();
        const auto dirPath = vm["dir"].as<std::string>();
        // --prefix has a default, so it is always "contained"; only one given on the command line counts.
        if (!vm["prefix"].defaulted() && vm.contains("regex")) {
            std::cerr << "error: --prefix and --regex cannot be combined; anchor the expression instead: --regex '^prefix...'" << std::endl;
            return 1;
        }
        const bool byRegex = vm.contains("regex");
        // With --regex nothing is stripped from the front of a key: the whole key is the file's
        // path under --dir, so an empty prefix makes the code below do exactly that.
        const auto prefix = byRegex ? std::string() : vm["prefix"].as<std::string>();
        // A pattern can match at any depth, and "direct descendants" means nothing without a
        // prefix to be the directory - every match is downloaded.
        const bool recursive = byRegex || vm["recursive"].as<bool>();
        const auto partSize = vm["part-size"].as<long>();
        const auto concurrency = std::max(1, vm["concurrency"].as<int>());
        const bool wantZip = vm.contains("zip");
        const auto zipPath = wantZip ? vm["zip"].as<std::string>() : std::string();

        const auto objects = byRegex ? listAllObjects(bucketErn, vm["regex"].as<std::string>(), "regex") : listAllObjects(bucketErn, prefix);
        if (!objects) return 1;

        // Direct descendants only (no --recursive): a key's remainder after stripping --prefix
        // must have no further '/' - the same "delimiter" semantics S3-style listings use to
        // simulate a directory's immediate contents, since objects don't actually have real
        // parent directories.
        std::vector<const Dto::ESM::Object *> matched;
        for (const auto &object: *objects) {
            if (const std::string remainder = object.key.size() >= prefix.size() ? object.key.substr(prefix.size()) : object.key; !recursive && remainder.find('/') != std::string::npos) continue;
            matched.push_back(&object);
        }

        if (matched.empty()) {
            if (byRegex) std::cerr << "warning: no objects match '" << vm["regex"].as<std::string>() << "'\n";
            else std::cerr << "warning: no matching objects under prefix '" << prefix << "'" << (recursive ? "" : " (use --recursive to include nested keys)") << "\n";
        }

        const std::filesystem::path root(dirPath);
        std::error_code mkRootEc;
        std::filesystem::create_directories(root, mkRootEc);
        if (mkRootEc) {
            std::cerr << "error: could not create directory '" << dirPath << "': " << mkRootEc.message() << "\n";
            return 1;
        }

        bool ok = true;
        boost::json::array results;
        for (const auto *object: matched) {
            const std::string remainder = object->key.size() >= prefix.size() ? object->key.substr(prefix.size()) : object->key;
            const auto filePath = SafeJoin(root, remainder);
            if (!filePath) {
                std::cerr << "error: refusing key '" << object->key << "' - its path would escape '" << dirPath << "'\n";
                ok = false;
                results.push_back(boost::json::object{{"key", object->key}, {"error", true}});
                continue;
            }

            boost::json::value downloadResult;
            if (downloadOneFile(bucketErn, object->key, filePath->string(), partSize, concurrency, downloadResult) != 0) {
                std::cerr << "error: failed to download key '" << object->key << "' to '" << filePath->string() << "'\n";
                ok = false;
                results.push_back(boost::json::object{{"key", object->key}, {"file", filePath->string()}, {"error", true}});
                continue;
            }
            results.push_back(boost::json::object{{"key", object->key}, {"file", filePath->string()}, {"result", downloadResult}});
        }

        if (wantZip) {
            try {
                Core::ZipUtils::Zip(dirPath, zipPath);
            } catch (const std::exception &ex) {
                std::cerr << "error: could not create zip file '" << zipPath << "': " << ex.what() << "\n";
                ok = false;
            }

            boost::json::object out;
            out["objects"] = results;
            out["zip"] = zipPath;
            Core::WriteJson(std::cout, out, _pretty);
        } else {
            Core::WriteJson(std::cout, results, _pretty);
        }
        return ok ? 0 : 1;
    }

    int EsmCli::listObjects(const std::vector<std::string> &args) const {
        po::options_description desc("list objects options", kHelpLineLength);
        desc.add_options()
                ("bucket,b", po::value<std::string>()->required(), "bucket name; a full ERN also works and is what reaches another namespace")
                ("prefix,p", po::value<std::string>(), "object name prefix")
                ("regex,r", po::value<std::string>(), "only keys matching this regular expression (MongoDB/PCRE syntax), anywhere in the key unless anchored with ^ or $; not together with --prefix")
                ("page-size,s", po::value<long>()->default_value(-1), "page size")
                ("page-index,i", po::value<long>()->default_value(-1), "page index")
                ("sort-column,c", po::value<std::string>()->default_value("name"), "sort column")
                ("sort-direction,d", po::value<std::string>()->default_value("asc"), "sort direction");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "list-objects", "--bucket <name|ern> [--prefix <prefix> | --regex <pattern>] [--page-size <n>] [--page-index <n>] [--sort-column <column>] [--sort-direction <direction>]",
                                   "Lists storage objects by bucket, optionally filtered by name prefix or by a regular expression over the key, and paginated. Paginated: page-size defaults to 10, page-index to 0,"
                                   " sort-column to \"name\" and sort-direction to \"asc\". The expression is matched by MongoDB "
                                   "(PCRE) and finds keys that contain a match anywhere - \"\\.xml$\" for keys ending in .xml, "
                                   "\"^USER123/.*wk29\" for wk29 files in USER123/. One that starts with ^ and a literal can be narrowed "
                                   "with the key index; any other has every key of the bucket looked at, so it is slow on a large one. "
                                   "total in the answer counts the matching keys.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::ESM::ListObjectsRequest request;
        request.bucketErn = vm["bucket"].as<std::string>();
        request.pageSize = vm["page-size"].as<long>();
        request.pageIndex = vm["page-index"].as<long>();
        request.sortColumn = vm["sort-column"].as<std::string>();
        request.sortDirection = vm["sort-direction"].as<std::string>();
        if (vm.contains("prefix") && vm.contains("regex")) {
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
            const HttpResponse response = client.Post("esm", "list-objects", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: list-objects failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EsmCli::verifyObjects(const std::vector<std::string> &args) const {
        po::options_description desc("verify objects options", kHelpLineLength);
        desc.add_options()
                ("bucket,b", po::value<std::string>(), "bucket name; a full ERN also works and is what reaches another namespace")
                ("all-buckets,a", "every bucket of the account's namespace, one after the other")
                ("from-bucket,f", po::value<std::string>(), "with --all-buckets: start at this bucket (name or ERN), skipping those before it")
                ("after-key,k", po::value<std::string>()->default_value(""), "start after this key - where an interrupted run stopped; "
                 "with --all-buckets it needs --from-bucket, to say whose key it is")
                ("page-size,s", po::value<long>()->default_value(10000), "objects looked at per request, 1 to 100000")
                ("one-page", "check one page and print it, with the key the next one starts after")
                ("delete", "delete the objects found, record and file, as delete-object does; only the --kinds named")
                ("kinds", po::value<std::string>()->default_value("empty,missing"),
                 "with --delete: comma-separated problems to delete - missing, empty, short, long, mismatch, unreadable - or all");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "verify-objects", "(--bucket <name|ern> | --all-buckets [--from-bucket <name|ern>]) [--after-key <key>] [--page-size <n>] [--one-page] [--delete [--kinds <list>]]",
                                   "Finds the objects whose file on disk is not the one their record describes: missing, empty, "
                                   "cut short or too long. That is what a machine going down leaves behind when it takes the last "
                                   "seconds of written files with it - the record, kept by the database, says COMPLETED with a "
                                   "size and an MD5, and the file behind it is empty or gone. Reading such an object fails, or "
                                   "used to return the empty file as if it were the object. By size, not by content: one stat "
                                   "per object, and a header read for an encrypted one, so it is quick and never reads the "
                                   "bytes. Objects still being uploaded, archived ones and directory markers are skipped. Walks "
                                   "the whole bucket a page at a time, printing progress to standard error, and ends with every "
                                   "problem found; --after-key resumes a run from where the progress said it was - with --all-buckets "
                                   "together with --from-bucket, naming the bucket the progress line named. A page the server "
                                   "takes too long to answer is asked for again at half the size, so a busy moment slows a run "
                                   "down rather than ending it. Exit status 2 when anything was found that is still there. What "
                                   "to do with an object it reports is to delete it and have it sent again - the bytes are gone. "
                                   "--delete does that as it goes, page by page, through ESM's delete-object, so the bucket's counters "
                                   "and the delete event are what any other delete gives; by default only the objects with nothing left "
                                   "of them (empty, missing), --kinds names others. Every version of a versioned object goes with it. "
                                   "Each problem in the report then says whether it was deleted.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }
        if (vm.contains("bucket") == vm.contains("all-buckets")) {
            std::cerr << "error: exactly one of --bucket and --all-buckets is required" << std::endl;
            return 1;
        }
        // Refused rather than ignored: a key alone does not say which bucket it is in, and a run
        // that quietly started every bucket from the beginning is hours of work nobody asked for.
        if (vm.contains("all-buckets") && !vm["after-key"].as<std::string>().empty() && !vm.contains("from-bucket")) {
            std::cerr << "error: with --all-buckets, --after-key needs --from-bucket to say which bucket the key is in - "
                    "the bucket the progress line named" << std::endl;
            return 1;
        }
        if (vm.contains("from-bucket") && !vm.contains("all-buckets")) {
            std::cerr << "error: --from-bucket only goes with --all-buckets; with --bucket, the bucket is already named" << std::endl;
            return 1;
        }

        // Which problems --delete removes. Checked up front: a misspelt kind would otherwise match
        // nothing, and a run of hours would end having deleted none of what it was meant to.
        const bool deleteFound = vm.contains("delete");
        std::set<std::string> deleteKinds;
        {
            static const std::set<std::string> known{"missing", "empty", "short", "long", "mismatch", "unreadable"};
            std::vector<std::string> named;
            boost::split(named, vm["kinds"].as<std::string>(), boost::is_any_of(","));
            for (auto &kind: named) {
                boost::trim(kind);
                if (kind.empty()) continue;
                if (kind == "all") {
                    deleteKinds = known;
                } else if (known.contains(kind)) {
                    deleteKinds.insert(kind);
                } else {
                    std::cerr << "error: --kinds: unknown problem \"" << kind << "\"; known: missing, empty, short, long, mismatch, unreadable, all" << std::endl;
                    return 1;
                }
            }
            if (deleteFound && deleteKinds.empty()) {
                std::cerr << "error: --delete with an empty --kinds deletes nothing" << std::endl;
                return 1;
            }
            if (!deleteFound && !vm["kinds"].defaulted()) {
                std::cerr << "error: --kinds only goes with --delete" << std::endl;
                return 1;
            }
        }

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);

            std::vector<std::string> buckets;
            if (vm.contains("bucket")) {
                buckets.push_back(vm["bucket"].as<std::string>());
            } else {
                const HttpResponse response = client.Post("esm", "list-buckets", boost::json::object{});
                if (!response.IsSuccess()) {
                    std::cerr << "error: list-buckets failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                    return 1;
                }
                for (const auto &bucket: response.body.at("buckets").as_array()) buckets.emplace_back(bucket.at("ern").as_string());

                if (vm.contains("from-bucket")) {
                    // By name or ERN, the way --bucket takes it: the progress line prints the ERN.
                    const auto from = vm["from-bucket"].as<std::string>();
                    const auto start = std::ranges::find_if(buckets, [&](const std::string &ern) {
                        return ern == from || ern.ends_with(":bucket:" + from);
                    });
                    if (start == buckets.end()) {
                        std::cerr << "error: --from-bucket " << from << " is not one of this namespace's buckets" << std::endl;
                        return 1;
                    }
                    buckets.erase(buckets.begin(), start);
                }
            }

            // With --delete, removes a page's problems of the kinds asked for, as soon as the page is
            // in: an interrupted run has then deleted what it found so far. Through delete-object,
            // one object at a time, so the counters, the versions and the event are what any delete
            // does - and one that fails is reported rather than ending the run.
            long totalDeleted = 0;
            long totalDeleteFailed = 0;
            const auto deleteProblems = [&](boost::json::array &problems) {
                if (!deleteFound) return;
                for (auto &entry: problems) {
                    auto &problem = entry.as_object();
                    if (!deleteKinds.contains(std::string(problem.at("problem").as_string()))) continue;
                    Dto::ESM::DeleteObjectRequest request;
                    request.ern = std::string(problem.at("ern").as_string());
                    try {
                        if (const HttpResponse response = client.Post("esm", "delete-object", boost::json::value_from(request)); response.IsSuccess()) {
                            problem["deleted"] = true;
                            ++totalDeleted;
                            continue;
                        } else {
                            problem["deleteError"] = "HTTP " + std::to_string(response.statusCode) + ": " + boost::json::serialize(response.body);
                        }
                    } catch (const std::exception &ex) {
                        problem["deleteError"] = ex.what();
                    }
                    problem["deleted"] = false;
                    ++totalDeleteFailed;
                    std::cerr << "error: could not delete " << problem.at("key").as_string() << ": " << problem.at("deleteError").as_string() << std::endl;
                }
            };

            const auto pageSize = vm["page-size"].as<long>();
            boost::json::array results;
            long totalChecked = 0;
            long totalProblems = 0;
            for (std::size_t index = 0; index < buckets.size(); ++index) {
                const auto &bucket = buckets[index];
                // The key belongs to the first bucket of the run: the one --bucket named, or the one
                // --from-bucket started at. Every bucket after it starts from its beginning.
                std::string afterKey = index == 0 ? vm["after-key"].as<std::string>() : std::string();
                std::string bucketErn = bucket;
                long checked = 0;
                long skipped = 0;
                boost::json::array problems;
                long limit = pageSize;
                do {
                    // A page that takes longer than the client waits is asked for again at half the
                    // size, down to 100 objects: the server was busy, which slows a run but should
                    // not end one that has been going for an hour.
                    HttpResponse response;
                    while (true) {
                        try {
                            response = client.Post("esm", "verify-objects", boost::json::object{{"bucketErn", bucket}, {"afterKey", afterKey}, {"limit", limit}});
                            break;
                        } catch (const std::exception &ex) {
                            if (std::string(ex.what()).find("timeout") == std::string::npos || limit <= 100) throw;
                            limit = std::max(100L, limit / 2);
                            std::cerr << "page timed out, retrying with --page-size " << limit << ", after: " << afterKey << std::endl;
                        }
                    }
                    if (!response.IsSuccess()) {
                        std::cerr << "error: verify-objects failed (HTTP " << response.statusCode << "), bucket: " << bucket
                                << ", after: " << afterKey << ": " << boost::json::serialize(response.body) << std::endl;
                        return 1;
                    }
                    auto &page = response.body.as_object();
                    auto &pageProblems = page.at("problems").as_array();
                    deleteProblems(pageProblems);
                    if (vm.contains("one-page")) {
                        Core::WriteJson(std::cout, response.body, _pretty);
                        if (totalDeleteFailed > 0) return 1;
                        return static_cast<long>(pageProblems.size()) == totalDeleted ? 0 : 2;
                    }
                    bucketErn = std::string(page.at("bucketErn").as_string());
                    checked += page.at("checked").to_number<long>();
                    skipped += page.at("skipped").to_number<long>();
                    for (const auto &problem: pageProblems) problems.push_back(problem);
                    afterKey = std::string(page.at("nextKey").as_string());
                    // On standard error, so the report on standard output stays one JSON document -
                    // and so a run that is stopped says where to resume it from.
                    std::cerr << bucketErn << ": " << checked << " checked, " << problems.size() << " problems"
                            << (deleteFound ? ", " + std::to_string(totalDeleted) + " deleted in all" : std::string())
                            << (afterKey.empty() ? ", done" : ", next after: " + afterKey) << std::endl;
                } while (!afterKey.empty());

                totalChecked += checked;
                totalProblems += static_cast<long>(problems.size());
                results.push_back(boost::json::object{{"bucketErn", bucketErn}, {"checked", checked}, {"skipped", skipped}, {"problems", std::move(problems)}});
            }

            boost::json::object report{{"checked", totalChecked}, {"problems", totalProblems}};
            if (deleteFound) {
                report["deleted"] = totalDeleted;
                report["deleteFailed"] = totalDeleteFailed;
            }
            report["buckets"] = std::move(results);
            Core::WriteJson(std::cout, report, _pretty);
            // A delete that failed is the run not doing what it was asked; problems left - of a kind
            // not asked for - are what a run without --delete reports.
            if (totalDeleteFailed > 0) return 1;
            return totalProblems == totalDeleted ? 0 : 2;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EsmCli::getObjectCount(const std::vector<std::string> &args) const {
        po::options_description desc("get object count options", kHelpLineLength);
        desc.add_options()
                ("bucket,b", po::value<std::string>()->required(), "bucket name; a full ERN also works and is what reaches another namespace")
                ("prefix,p", po::value<std::string>(), "only count objects whose key starts with this (counts for real)")
                ("regex,r", po::value<std::string>(), "only count keys matching this regular expression (MongoDB/PCRE syntax), anywhere in "
                 "the key unless anchored with ^ or $; not together with --prefix (counts for real)")
                ("include-directories,d", po::bool_switch(), "count the markers that stand for directories too (counts for real)")
                ("exact,x", po::bool_switch(), "count for real rather than read the bucket's stored total");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "get-object-count", "--bucket <name|ern> [--prefix <prefix> | --regex <pattern>] [--include-directories] [--exact]",
                                   "Returns the number of objects in a bucket, one of two ways.\n\n"
                                   "Without options: the bucket's stored object count, a running total kept as objects come and go "
                                   "and recomputed periodically by the monitoring module. One document read whatever the bucket "
                                   "holds, always the whole bucket, and only as current as the last recount. Prints {ern, count}.\n\n"
                                   "With --exact, --prefix, --regex or --include-directories: the objects are counted, exact at the "
                                   "moment of asking and narrowed to the prefix or expression if one is given - costing what counting "
                                   "a large bucket costs. Prints {ern, prefix, includeDirectories, count, matchType}. Use this when the "
                                   "answer has to be right or has to be about part of a bucket, and the stored total when it has to be "
                                   "cheap or is being polled.\n\n"
                                   "The expression is matched by MongoDB (PCRE) and finds keys that contain a match anywhere - "
                                   "\"\\.xml$\" for keys ending in .xml, \"^USER123/.*wk29\" for wk29 files in USER123/. One that starts "
                                   "with ^ and a literal can be narrowed with the key index; any other has every key of the bucket "
                                   "looked at, so it is slow on a large one. This replaces the former \"esm count-objects\".",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        // Anything the stored total cannot answer makes this a real count: the total is a property
        // of the whole bucket, so there is no per-prefix one to read, and it never includes the
        // directory markers.
        if (vm.contains("prefix") && vm.contains("regex")) {
            // One search text per request: the server reads the pattern from the same field.
            std::cerr << "error: --prefix and --regex cannot be combined; anchor the expression instead: --regex '^prefix...'" << std::endl;
            return 1;
        }
        const bool exact = vm["exact"].as<bool>() || vm.contains("prefix") || vm.contains("regex") || vm["include-directories"].as<bool>();

        boost::json::value body;
        std::string action;
        if (exact) {
            Dto::ESM::CountObjectsRequest request;
            request.ern = vm["bucket"].as<std::string>();
            request.prefix = vm.contains("prefix") ? vm["prefix"].as<std::string>() : std::string();
            if (vm.contains("regex")) {
                request.prefix = vm["regex"].as<std::string>();
                request.matchType = "regex";
            }
            request.includeDirectories = vm["include-directories"].as<bool>();
            body = boost::json::value_from(request);
            action = "count-objects";
        } else {
            Dto::ESM::GetObjectCountRequest request;
            request.ern = vm["bucket"].as<std::string>();
            body = boost::json::value_from(request);
            action = "get-object-count";
        }

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("esm", action, body);
            if (!response.IsSuccess()) {
                std::cerr << "error: get-object-count failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EsmCli::deleteObject(const std::vector<std::string> &args) const {
        po::options_description desc("delete object options", kHelpLineLength);
        desc.add_options()
                ("ern,e", po::value<std::string>()->required(), "euclid resource name")
                ("version-id,V", po::value<std::string>()->default_value(""), "delete only this version of the object; see list-object-versions");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "delete-object", "--ern <ern> [--version-id <id>]",
                                   "Deletes a storage object identified by its Euclid resource name (ERN), and every version of it kept by "
                                   "a bucket with versioning. With --version-id only that version goes: a non-current one is simply "
                                   "removed, and deleting the current one makes the newest remaining version the current object.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::ESM::DeleteObjectRequest request;
        request.ern = vm["ern"].as<std::string>();
        request.versionId = vm["version-id"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            if (const HttpResponse response = client.Post("esm", "delete-object", boost::json::value_from(request)); !response.IsSuccess()) {
                std::cerr << "error: delete-object failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EsmCli::purgeBucket(const std::vector<std::string> &args) const {
        po::options_description desc("purge bucket options", kHelpLineLength);
        desc.add_options()
                ("bucket,b", po::value<std::string>()->required(), "bucket name; a full ERN also works and is what reaches another namespace")
                ("prefix,p", po::value<std::string>(), "object key prefix")
                ("regex,r", po::value<std::string>(), "only objects whose key matches this regular expression (MongoDB/PCRE syntax), anywhere "
                 "in the key unless anchored with ^ or $; not together with --prefix")
                ("async", po::bool_switch()->default_value(false), "return at once and remove the objects in the background; for buckets too large to empty within one request")
                ("no-notify", po::bool_switch()->default_value(false), "remove the objects without announcing any of them to the bucket's subscribers");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "purge-bucket", "--bucket <name|ern> [--prefix <value> | --regex <pattern>] [--async] [--no-notify]",
                                   "Removes all objects from a bucket identified by its Euclid resource name (ERN), leaving the (empty) "
                                   "bucket itself in place, optionally filtered by object key prefix or by a regular expression over the "
                                   "key. It returns the ERN and the number of remaining objects. "
                                   "The expression is matched by MongoDB (PCRE) and finds keys that contain a match anywhere - \"\\.tmp$\" for every .tmp file, \"^USER123/.*_wk29_\" for the wk29 files under USER123/. One that starts with ^ and a literal can be narrowed with the key index; any other has every key of the bucket looked at. Check what a pattern selects first with \"esm get-object-count --regex\" - it counts the same objects. "
                                   "Give --async for a bucket large enough that emptying it takes minutes: the request is answered at once "
                                   "with HTTP 202 and the object count at the time of asking, and the objects are removed by a background "
                                   "thread inside ESM, instead of the call sitting there until the gateway times out while the removal "
                                   "carries on unseen behind it. Watch the progress with \"esm get-bucket-size\" or \"esm get-object-count\". "
                                   "Every removed object is announced to the bucket's subscribers as one esm.object.deleted event, because a "
                                   "subscriber keeping an index of keys has to be told which ones went - \"the bucket was purged\" does not "
                                   "say. Give --no-notify to remove them in silence. That is the right choice for clearing test data, where "
                                   "nothing wants a million delete notifications and sending them is not free at either end: a purge of 1.3 "
                                   "million objects fed a listener's queue at 1,600 a minute for hours and held an application pool at its "
                                   "ceiling for the duration. It is the wrong choice anywhere a subscriber keeps its own record of what the "
                                   "bucket holds, which goes quietly stale and stays that way - there is no later event to reconcile it, and "
                                   "touch-object re-announces only what is still there, never what was removed.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        if (const auto error = CheckPrefixOrRegex(vm)) {
            std::cerr << "error: purge-bucket failed: " << *error << std::endl;
            return 1;
        }

        Dto::ESM::PurgeBucketRequest request;
        request.ern = vm["bucket"].as<std::string>();
        if (vm.contains("prefix")) {
            request.prefix = vm["prefix"].as<std::string>();
        }
        if (vm.contains("regex")) {
            request.prefix = vm["regex"].as<std::string>();
            request.matchType = "regex";
        }

        // Added to the serialized request rather than carried on the DTO: "async" says how the
        // caller wants to be answered, not what it wants done, and every other field here
        // describes the latter.
        auto body = boost::json::value_from(request);
        if (vm["async"].as<bool>()) body.as_object()["async"] = true;
        // Only sent when asked for. The server reads an absent "notify" as true, so an older CLI
        // and a newer one mean the same thing by the same request.
        if (vm["no-notify"].as<bool>()) body.as_object()["notify"] = false;

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("esm", "purge-bucket", body);
            if (!response.IsSuccess()) {
                std::cerr << "error: purge-bucket failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EsmCli::addBucketTag(const std::vector<std::string> &args) const {
        po::options_description desc("add bucket tag options", kHelpLineLength);
        desc.add_options()
                ("bucket,b", po::value<std::string>()->required(), "bucket name; a full ERN also works and is what reaches another namespace")
                ("key,k", po::value<std::string>()->required(), "tag key")
                ("value,v", po::value<std::string>()->required(), "tag value");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "add-bucket-tag", "--bucket <name|ern> --key <value> --value <value>",
                                   "Adds a tag to a bucket. If the bucket tag exists already the tag value will be set, otherwise "
                                   "the value will be updated.",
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

        Dto::ESM::AddBucketTagRequest request;
        request.ern = vm["bucket"].as<std::string>();
        request.key = vm["key"].as<std::string>();
        request.value = vm["value"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            if (const HttpResponse response = client.Post("esm", "add-bucket-tag", boost::json::value_from(request)); !response.IsSuccess()) {
                std::cerr << "error: add-bucket-tag failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EsmCli::setBucketTag(const std::vector<std::string> &args) const {
        po::options_description desc("set bucket tag options", kHelpLineLength);
        desc.add_options()
                ("bucket,b", po::value<std::string>()->required(), "bucket name; a full ERN also works and is what reaches another namespace")
                ("key,k", po::value<std::string>()->required(), "tag key")
                ("value,v", po::value<std::string>()->required(), "tag value");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "set-bucket-tag", "--bucket <name|ern> --key <value> --value <value>",
                                   "Sets a value for an existing bucket tag. The bucket tag must be existing already.",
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

        Dto::ESM::SetBucketTagRequest request;
        request.ern = vm["bucket"].as<std::string>();
        request.key = vm["key"].as<std::string>();
        request.value = vm["value"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            if (const HttpResponse response = client.Post("esm", "set-bucket-tag", boost::json::value_from(request)); !response.IsSuccess()) {
                std::cerr << "error: set-bucket-tag failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EsmCli::deleteBucketTag(const std::vector<std::string> &args) const {
        po::options_description desc("delete bucket tag options", kHelpLineLength);
        desc.add_options()
                ("bucket,b", po::value<std::string>()->required(), "bucket name; a full ERN also works and is what reaches another namespace")
                ("key,k", po::value<std::string>()->required(), "tag key");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "delete-bucket-tag", "--bucket <name|ern> --key <value>",
                                   "Deletes a tag from a bucket.",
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
        request.ern = vm["bucket"].as<std::string>();
        request.key = vm["key"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            if (const HttpResponse response = client.Post("esm", "delete-bucket-tag", boost::json::value_from(request)); !response.IsSuccess()) {
                std::cerr << "error: delete-bucket-tag failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    // copy-object and move-object take the same arguments and differ only in what becomes of the
    // source, so they are one implementation with a flag - the same way the module handles them.
    int EsmCli::transferObject(const std::vector<std::string> &args, const bool keepSource) const {
        const std::string action = keepSource ? "copy-object" : "move-object";

        po::options_description desc(keepSource ? "copy object options" : "move object options", kHelpLineLength);
        desc.add_options()
                ("source-bucket,b", po::value<std::string>()->required(), "ERN of the bucket the object is in")
                ("source-key,k", po::value<std::string>()->required(), "key of the object within that bucket")
                ("target-bucket,B", po::value<std::string>(), "ERN of the bucket it should end up in; defaults to the source bucket")
                ("target-key,K", po::value<std::string>()->required(), "key it should have there");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", action,
                                   "--source-bucket <ern> --source-key <key> --target-key <key> [--target-bucket <ern>]",
                                   keepSource
                                       ? "Copies an object to another key, in the same bucket or a different one. The copy gets its own "
                                       "bytes and its own lifetime, so deleting either object leaves the other intact, and it starts with "
                                       "the source's content type, checksum and attributes. Refuses rather than overwriting if something "
                                       "is already stored at the target key."
                                       : "Moves an object to another key, in the same bucket or a different one. Nothing is copied - an "
                                       "object's bytes are addressed internally, so a move is a change of key however large the object is. "
                                       "Refuses rather than overwriting if something is already stored at the target key.",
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

        const auto sourceBucket = vm["source-bucket"].as<std::string>();
        Dto::ESM::CopyObjectRequest request;
        request.sourceBucketErn = sourceBucket;
        request.sourceKey = vm["source-key"].as<std::string>();
        request.targetBucketErn = vm.contains("target-bucket") ? vm["target-bucket"].as<std::string>() : sourceBucket;
        request.targetKey = vm["target-key"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("esm", action, boost::json::value_from(request));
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

    int EsmCli::copyObject(const std::vector<std::string> &args) const {
        return transferObject(args, true);
    }

    int EsmCli::moveObject(const std::vector<std::string> &args) const {
        return transferObject(args, false);
    }

    int EsmCli::deleteObjects(const std::vector<std::string> &args) const {
        po::options_description desc("delete objects options", kHelpLineLength);
        desc.add_options()
                ("bucket,b", po::value<std::string>()->required(), "bucket to delete from; a name is enough, a full ERN also works")
                ("keys,k", po::value<std::string>(), "comma-separated object keys to delete")
                ("prefix,p", po::value<std::string>(), "delete everything whose key starts with this; omit both to delete every object in the bucket")
                ("regex,r", po::value<std::string>(), "delete everything whose key matches this regular expression (MongoDB/PCRE syntax), "
                 "anywhere in the key unless anchored with ^ or $; not together with --keys or --prefix")
                ("async", po::bool_switch()->default_value(false), "return at once and delete in the background; for lists or prefixes too large to remove within one request");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "delete-objects",
                                   "--bucket <name|ern> [--keys <list> | --prefix <key-prefix> | --regex <pattern>] [--async]",
                                   "Deletes objects from one bucket: the ones named by --keys, everything under "
                                   "--prefix, or everything whose key matches --regex. Each object's file, its row and "
                                   "one delete event go, exactly as a single-object delete would do it, so subscribers "
                                   "see the same thing either way. "
                                   "This is the middle case between \"delete-object\", which takes one object and is "
                                   "what an SDK calls per object, and \"purge-bucket\", which is about emptying a "
                                   "bucket rather than removing things from it. "
                                   "--keys, --prefix and --regex ask different questions and cannot be combined: naming "
                                   "two is refused rather than guessed at, since the mistake is not recoverable. Naming "
                                   "none deletes every object in the bucket, which is what \"purge-bucket\" does "
                                   "and worth being sure about. "
                                   "The expression is matched by MongoDB (PCRE) and finds keys that contain a match anywhere - \"\\.tmp$\" for every .tmp file, \"^USER123/.*_wk29_\" for the wk29 files under USER123/. One that starts with ^ and a literal can be narrowed with the key index; any other has every key of the bucket looked at. Check what a pattern selects first with \"esm get-object-count --regex\" - it counts the same objects. "
                                   "A key that names nothing is skipped rather than failing the batch - a list "
                                   "assembled earlier should not fail because one object went in the meantime, and the "
                                   "answer reports how many were asked for and how many actually went. "
                                   "Give --async for a list or prefix large enough that removing it takes minutes: the "
                                   "request is answered at once with HTTP 202, and the deleting is done by a "
                                   "background thread inside ESM instead of the call sitting there until the gateway "
                                   "times out while the removal carries on unseen behind it.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        if (vm.contains("keys") && (vm.contains("prefix") || vm.contains("regex"))) {
            std::cerr << "error: delete-objects failed: name either --keys or --prefix/--regex, not both\n";
            return 1;
        }
        if (const auto error = CheckPrefixOrRegex(vm)) {
            std::cerr << "error: delete-objects failed: " << *error << std::endl;
            return 1;
        }

        boost::json::object request{
            {"ern", vm["bucket"].as<std::string>()},
            {"async", vm["async"].as<bool>()}
        };

        if (vm.contains("keys")) {
            boost::json::array keys;
            std::stringstream ss(vm["keys"].as<std::string>());
            for (std::string part; std::getline(ss, part, ',');) {
                const auto first = part.find_first_not_of(" \t");
                const auto last = part.find_last_not_of(" \t");
                if (first == std::string::npos) continue;
                keys.push_back(boost::json::string(part.substr(first, last - first + 1)));
            }
            if (keys.empty()) {
                std::cerr << "error: delete-objects failed: --keys named no key\n";
                return 1;
            }
            request["keys"] = keys;
        }
        if (vm.contains("prefix")) request["prefix"] = vm["prefix"].as<std::string>();
        if (vm.contains("regex")) {
            request["prefix"] = vm["regex"].as<std::string>();
            request["matchType"] = "regex";
        }

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("esm", "delete-objects", request);
            if (!response.IsSuccess()) {
                std::cerr << "error: delete-objects failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EsmCli::touchObject(const std::vector<std::string> &args) const {
        po::options_description desc("touch object options", kHelpLineLength);
        desc.add_options()
                ("bucket,b", po::value<std::string>()->required(), "bucket holding the objects; a name is enough, a full ERN also works")
                ("prefix,p", po::value<std::string>(), "only objects whose key starts with this; omit for every object in the bucket")
                ("regex,r", po::value<std::string>(), "only objects whose key matches this regular expression (MongoDB/PCRE syntax), anywhere "
                 "in the key unless anchored with ^ or $; not together with --prefix")
                ("async", po::bool_switch()->default_value(false), "return at once and announce the objects in the background; for buckets too large to announce within one request");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "touch-object", "--bucket <name|ern> [--prefix <key-prefix> | --regex <pattern>] [--async]",
                                   "Announces objects that are already in a bucket, as though each had just been "
                                   "uploaded: the same esm.object.created event and the same bucket subscription "
                                   "deliveries an upload would have produced. "
                                   "Nothing about the objects changes - not a byte of them, and not their timestamps "
                                   "either. \"Touch\" here means what it does to listeners, not what it does to "
                                   "storage; a modified time is something consumers compare against, and moving it "
                                   "would make this destructive in exactly the way it is meant not to be. "
                                   "It exists because a notification can be lost in ways an object never is - a "
                                   "consumer that was down while its subscription was live rather than durable, a "
                                   "queue deleted with deliveries still queued for it, or a subscription created "
                                   "after the objects had already arrived. In all of those the data is intact and "
                                   "only the announcement was lost, and re-uploading gigabytes to re-send a few "
                                   "kilobytes of notification is the wrong repair. "
                                   "The prefix is matched against the whole key, so it selects one object when it is "
                                   "a full key and a directory when it ends in a slash. Omitting it announces every "
                                   "object in the bucket, which on a large one is a great many notifications - the "
                                   "answer says how many were sent. "
                                   "Directory markers are left out, since an upload never announces those either. "
                                   "Note that this is a replay, not a repair of one: every subscriber of the bucket "
                                   "hears about every selected object, including consumers that processed it the "
                                   "first time. Only run it where the consumers are idempotent - one that is not "
                                   "will do its work twice, and on a whole bucket it will do it twice for "
                                   "everything. Narrowing the prefix to what was actually missed is usually safer "
                                   "than touching the bucket, and --regex narrows further than a prefix can - one "
                                   "supplier's week, one file type. "
                                   "The expression is matched by MongoDB (PCRE) and finds keys that contain a match anywhere - \"\\.tmp$\" for every .tmp file, \"^USER123/.*_wk29_\" for the wk29 files under USER123/. One that starts with ^ and a literal can be narrowed with the key index; any other has every key of the bucket looked at. Check what a pattern selects first with \"esm get-object-count --regex\" - it counts the same objects. "
                                   "Give --async for a bucket with enough objects that announcing them takes minutes: "
                                   "the request is answered at once with HTTP 202 and the object count at the time of "
                                   "asking, and the notifications are sent by a background thread inside ESM, instead "
                                   "of the call sitting there until the gateway times out while the announcing carries "
                                   "on unseen behind it. Nothing is resumable either way - a run that is interrupted "
                                   "has simply announced fewer objects, and asking again announces all of them.",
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

        if (const auto error = CheckPrefixOrRegex(vm)) {
            std::cerr << "error: touch-object failed: " << *error << std::endl;
            return 1;
        }

        boost::json::object request{
            {"ern", vm["bucket"].as<std::string>()},
            {"prefix", vm.contains("prefix") ? vm["prefix"].as<std::string>() : std::string()},
            {"async", vm["async"].as<bool>()}
        };
        if (vm.contains("regex")) {
            request["prefix"] = vm["regex"].as<std::string>();
            request["matchType"] = "regex";
        }

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("esm", "touch-object", request);
            if (!response.IsSuccess()) {
                std::cerr << "error: touch-object failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EsmCli::setBucketInternal(const std::vector<std::string> &args) const {
        po::options_description desc("set bucket internal options", kHelpLineLength);
        desc.add_options()
                ("bucket,b", po::value<std::string>()->required(), "bucket to change; a name is enough, a full ERN also works")
                ("internal,i", po::value<bool>()->default_value(true), "true to hide it from listings, false to show it again");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "set-bucket-internal", "--bucket <name|ern> [--internal true|false]",
                                   "Marks a bucket as euclid's own plumbing, or stops doing so. An internal bucket "
                                   "works in every way an ordinary one does - objects are written, read, copied, "
                                   "moved and deleted the same - but it is left out of list-buckets and the bucket "
                                   "count, so it does not clutter a listing for people who have no reason to act on "
                                   "it. "
                                   "The bucket applications are deployed from is what this exists for: its contents "
                                   "are artifacts EAP puts there and replaces on a redeploy, and nobody browsing "
                                   "their own buckets needs to step around it. "
                                   "Hidden, not protected. Anyone who knows the name can still read and write the "
                                   "bucket, which is exactly what the component that created it does - so this is a "
                                   "tidiness measure, not an access control. Use \"eam\" grants for that. "
                                   "Reversible: --internal false puts it back in the listing exactly as it was.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        const boost::json::object request{
            {"ern", vm["bucket"].as<std::string>()},
            {"internal", vm["internal"].as<bool>()}
        };

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("esm", "set-bucket-internal", request);
            if (!response.IsSuccess()) {
                std::cerr << "error: set-bucket-internal failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EsmCli::setBucketVersioning(const std::vector<std::string> &args) const {
        po::options_description desc("set bucket versioning options", kHelpLineLength);
        desc.add_options()
                ("bucket,b", po::value<std::string>()->required(), "bucket to change; a name is enough, a full ERN also works")
                ("enabled,e", po::value<bool>(), "true to keep replaced objects as versions, false to replace them as before")
                ("max-versions,m", po::value<long>(), "the most non-current versions an object keeps, oldest deleted first; 0 keeps them all");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "set-bucket-versioning", "--bucket <name|ern> [--enabled true|false] [--max-versions <n>]",
                                   "Turns versioning on or off for a bucket. With versioning on, an upload to a key that already holds "
                                   "an object is compared with it by MD5: different bytes become the current object and the one they "
                                   "replace is kept as a non-current version, file and all; the same bytes are ignored - nothing is "
                                   "stored, no event is published, and the answer says \"unchanged\": true. "
                                   "list-object-versions shows a key's versions, download-file --version-id reads one, and "
                                   "delete-object --version-id removes one. "
                                   "Turning versioning off makes uploads replace objects again; the versions already kept stay until "
                                   "they are deleted. The bucket's size and object counters describe its current objects only. "
                                   "--max-versions caps how many non-current versions each object keeps, not counting the current one: "
                                   "when an upload makes a new version, the oldest beyond the limit are deleted, files included. "
                                   "Lowering it applies to each object the next time it gets a new version. Give --enabled, "
                                   "--max-versions or both; the one left out is not changed.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        if (!vm.contains("enabled") && !vm.contains("max-versions")) {
            std::cerr << "error: give --enabled, --max-versions or both\n\n" << desc << std::endl;
            return 1;
        }
        if (vm.contains("max-versions") && vm["max-versions"].as<long>() < 0) {
            std::cerr << "error: --max-versions must be 0 (keep every version) or more" << std::endl;
            return 1;
        }

        boost::json::object request{{"ern", vm["bucket"].as<std::string>()}};
        if (vm.contains("enabled")) request["enabled"] = vm["enabled"].as<bool>();
        if (vm.contains("max-versions")) request["maxVersions"] = vm["max-versions"].as<long>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("esm", "set-bucket-versioning", request);
            if (!response.IsSuccess()) {
                std::cerr << "error: set-bucket-versioning failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EsmCli::listObjectVersions(const std::vector<std::string> &args) const {
        po::options_description desc("list object versions options", kHelpLineLength);
        desc.add_options()
                ("bucket,b", po::value<std::string>()->required(), "the object's bucket; a name is enough, a full ERN also works")
                ("key,k", po::value<std::string>()->required(), "the object's key within the bucket");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "list-object-versions", "--bucket <name|ern> --key <key>",
                                   "Lists every version of one object: the current one first, marked \"latest\", then the non-current "
                                   "versions a bucket with versioning kept, newest first. Each carries its versionId, size, MD5, content "
                                   "type and when it was stored. An object stored before versioning was turned on has an empty versionId "
                                   "until it is replaced.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        const boost::json::object request{
            {"bucketErn", vm["bucket"].as<std::string>()},
            {"key", vm["key"].as<std::string>()}
        };

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("esm", "list-object-versions", request);
            if (!response.IsSuccess()) {
                std::cerr << "error: list-object-versions failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EsmCli::setBucketPriority(const std::vector<std::string> &args) const {
        po::options_description desc("set bucket priority options", kHelpLineLength);
        desc.add_options()
                ("bucket,b", po::value<std::string>()->required(), "bucket to change; a name is enough, a full ERN also works")
                ("priority,p", po::value<std::string>()->default_value(""), "LOW, MEDIUM or HIGH; empty clears it");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "set-bucket-priority", "--bucket <name|ern> [--priority LOW|MEDIUM|HIGH]",
                                   "Sets the priority the notifications this bucket sends are given. The bucket does "
                                   "nothing with it: a bucket is not consumed from and has no queue of its own, so "
                                   "there is nothing here for a priority to mean. It exists to be handed on, to the "
                                   "messages a subscription of this bucket turns an object event into - \"everything "
                                   "that lands in this bucket is urgent\" is the statement it makes, and the queue on "
                                   "the other side of the subscription is where it finally has an effect.\n\n"
                                   "Less specific than an object's own. Whatever writes an object may set a priority "
                                   "in its system attributes, and that is a statement about one object where this is "
                                   "a statement about all of them - so the object's wins. Below both is the target "
                                   "queue's own default.\n\n"
                                   "An empty --priority clears it, which is the only way back to letting the queue "
                                   "decide. Empty is not MEDIUM: a bucket that says nothing leaves a queue created "
                                   "with LOW delivering at LOW, where a bucket saying MEDIUM would override it.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        const boost::json::object request{
            {"ern", vm["bucket"].as<std::string>()},
            {"priority", vm["priority"].as<std::string>()}
        };

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("esm", "set-bucket-priority", request);
            if (!response.IsSuccess()) {
                std::cerr << "error: set-bucket-priority failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EsmCli::setBucketStopped(const std::string &action, const std::vector<std::string> &args) const {
        const auto stop = action == "stop-bucket";
        po::options_description desc(action + " options", kHelpLineLength);
        desc.add_options()
                ("bucket,b", po::value<std::string>()->required(), "the bucket; a name is enough, a full ERN also works");

        if (IsHelpRequest(args)) {
            if (stop) {
                return PrintActionHelp("esm", "stop-bucket", "--bucket <name|ern>",
                                       "Stops a bucket's events. Objects are put, read, moved and deleted exactly as before, "
                                       "and every event about them is still made and stored in EES for every subscriber it "
                                       "would have reached - but held there: no queue subscribed to the bucket is sent one, "
                                       "no receive-events returns one, and none of them expires. The deliveries that were "
                                       "still waiting when the bucket was stopped are held too.\n\n"
                                       "What it is for: a consumer downstream is broken or being redeployed, and what arrives "
                                       "in the meantime should wait for it rather than be lost or pile up as failures.\n\n"
                                       "\"esm start-bucket\" lets them all go, oldest first. A subscriber that is only pushed "
                                       "events live, and stores none, misses those made while the bucket was stopped: there "
                                       "is nothing to hold them in. \"esm get-bucket\" shows whether a bucket is stopped.",
                                       desc);
            }
            return PrintActionHelp("esm", "start-bucket", "--bucket <name|ern>",
                                   "Starts a bucket stopped with \"esm stop-bucket\": every event held for it becomes "
                                   "deliverable again, with a fresh retention period, and new events are delivered as "
                                   "they are made. Answers how many were released. Safe to run on a bucket that is not "
                                   "stopped, which releases nothing.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        const boost::json::object request{{"ern", vm["bucket"].as<std::string>()}};
        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("esm", action, request);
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

    int EsmCli::bucketLifecycle(const std::string &action, const std::vector<std::string> &args) const {
        const auto set = action == "set-bucket-lifecycle";
        po::options_description desc(action + " options", kHelpLineLength);
        desc.add_options()
                ("bucket,b", po::value<std::string>()->required(), "the bucket; a name is enough, a full ERN also works");
        if (set) {
            desc.add_options()
            ("rule,r", po::value<std::vector<std::string> >()->composing(),
             "a rule, as id=<id>,after=<days>,restore=<days>[,prefix=<key prefix>][,disabled]; repeatable");
        }

        if (IsHelpRequest(args)) {
            if (set) {
                return PrintActionHelp("esm", "set-bucket-lifecycle", "--bucket <name|ern> --rule id=<id>,after=<days>,restore=<days>[,prefix=<p>][,disabled] ...",
                                       "Replaces a bucket's lifecycle rules with the ones given. A rule archives every object "
                                       "under its prefix (the whole bucket without one) that has not been used for <after> days: "
                                       "read, written, copied or moved - see lastAccessed in \"esm list-objects\". Where several "
                                       "rules match a key, the one with the longest prefix decides.\n\n"
                                       "An archived object keeps its key, attributes and listing entry, but its bytes move into "
                                       "a zip in euclid.modules.esm.archive-dir - one per bucket and month, e.g. "
                                       "archive-file-delivery-012026.zip - and reading it is refused with 409 until \"esm "
                                       "restore-object\". A restore keeps it online for <restore> days, the grace period; if "
                                       "nobody reads it in that time it is archived again, and if somebody does, the rule "
                                       "counts from that read.\n\n"
                                       "The sweep runs in the background: a pass starts at most every "
                                       "euclid.modules.esm.lifecycle-sweep-period seconds (an hour by default), so a rule takes "
                                       "effect within about that, plus however long a pass over the bucket takes.\n\n"
                                       "Example: --rule id=cold,after=90,restore=7 --rule id=logs,prefix=logs/,after=14,restore=2",
                                       desc);
            }
            if (action == "get-bucket-lifecycle") {
                return PrintActionHelp("esm", "get-bucket-lifecycle", "--bucket <name|ern>", "Shows a bucket's lifecycle rules.", desc);
            }
            return PrintActionHelp("esm", "delete-bucket-lifecycle", "--bucket <name|ern>",
                                   "Removes a bucket's lifecycle rules, so nothing more in it is archived. Objects already "
                                   "archived stay archived; \"esm restore-object\" brings them back.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        boost::json::object request{{"ern", vm["bucket"].as<std::string>()}};
        if (set) {
            if (!vm.contains("rule")) {
                std::cerr << "error: give at least one --rule; \"esm delete-bucket-lifecycle\" removes them all\n";
                return 1;
            }
            boost::json::array rules;
            for (const auto &text: vm["rule"].as<std::vector<std::string> >()) {
                boost::json::object rule{{"enabled", true}};
                std::vector<std::string> parts;
                boost::split(parts, text, boost::is_any_of(","));
                for (const auto &part: parts) {
                    if (part.empty()) continue;
                    if (part == "disabled") {
                        rule["enabled"] = false;
                        continue;
                    }
                    const auto eq = part.find('=');
                    const auto name = part.substr(0, eq);
                    const auto value = eq == std::string::npos ? std::string{} : part.substr(eq + 1);
                    try {
                        if (name == "id") rule["id"] = value;
                        else if (name == "prefix") rule["prefix"] = value;
                        else if (name == "after") rule["archiveAfterDays"] = std::stol(value);
                        else if (name == "restore") rule["restoreDays"] = std::stol(value);
                        else {
                            std::cerr << "error: unknown rule field \"" << name << "\" in " << text << "\n";
                            return 1;
                        }
                    } catch (const std::exception &) {
                        std::cerr << "error: " << name << " has to be a number of days in " << text << "\n";
                        return 1;
                    }
                }
                rules.push_back(rule);
            }
            request["rules"] = rules;
        }

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("esm", action, request);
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

    int EsmCli::setObjectArchived(const std::string &action, const std::vector<std::string> &args) const {
        const auto archive = action == "archive-object";
        po::options_description desc(action + " options", kHelpLineLength);
        desc.add_options()
                ("bucket,b", po::value<std::string>(), "the object's bucket; a name is enough, a full ERN also works")
                ("key,k", po::value<std::string>(), "the object's key within the bucket")
                ("ern,e", po::value<std::string>(), "the object's ERN, instead of --bucket and --key");
        if (!archive) {
            desc.add_options()("days,d", po::value<long>(), "days to keep it online; default: the covering rule's restore days");
        }

        if (IsHelpRequest(args)) {
            if (archive) {
                return PrintActionHelp("esm", "archive-object", "(--bucket <name|ern> --key <key> | --ern <object ern>)",
                                       "Archives one object now, whatever the bucket's rules say: its bytes are appended to "
                                       "the bucket's zip for this month in euclid.modules.esm.archive-dir, and reading or "
                                       "copying it is refused until \"esm "
                                       "restore-object\". Listing, sizing, attributes and deleting work as before. "
                                       "Archiving an archived object changes nothing.",
                                       desc);
            }
            return PrintActionHelp("esm", "restore-object", "(--bucket <name|ern> --key <key> | --ern <object ern>) [--days <n>]",
                                   "Brings an archived object back online. It stays online for --days, or the restore days "
                                   "of the rule that covers it, or euclid.modules.esm.restore-days (7); after that, if nobody "
                                   "has read it, the lifecycle sweep archives it again. Restoring an object that is online "
                                   "changes nothing.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        boost::json::object request;
        if (vm.contains("ern") && !vm.contains("bucket") && !vm.contains("key")) {
            request["ern"] = vm["ern"].as<std::string>();
        } else if (!vm.contains("ern") && vm.contains("bucket") && vm.contains("key")) {
            request["bucketErn"] = vm["bucket"].as<std::string>();
            request["key"] = vm["key"].as<std::string>();
        } else {
            std::cerr << "error: name the object either with --bucket and --key, or with --ern\n";
            return 1;
        }
        if (vm.contains("days")) request["days"] = vm["days"].as<long>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("esm", action, request);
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

    int EsmCli::renameBucket(const std::vector<std::string> &args) const {
        po::options_description desc("rename bucket options", kHelpLineLength);
        desc.add_options()
                ("bucket,b", po::value<std::string>()->required(), "ERN of the bucket to rename")
                ("new-name,n", po::value<std::string>()->required(), "name it should have");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "rename-bucket", "--bucket <name|ern> --new-name <name>",
                                   "Gives a bucket another name. Nothing is copied and no object moves: what changes is the name, and "
                                   "with it everything that spells it out - the bucket's own ERN, every object's reference to it, every "
                                   "object's ERN (which carries the bucket name before the key) and every subscription watching it - "
                                   "and, outside ESM, every application whose artifact or resource list names the bucket, every grant "
                                   "on the bucket or on objects in it, and every API gateway upload route writing into it. Applications "
                                   "are repointed without being restarted. The answer says how many of each were rewritten. "
                                   "Refused if the new name is taken; if a transfer server is serving the bucket, since that server would "
                                   "keep pointing at an ERN that no longer exists - stop it or move it with \"ets update-server\" first; "
                                   "and if an application's euclid/ folder declares the bucket, since its next apply would create the old "
                                   "one again - rename it in the declaration instead.",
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

        Dto::ESM::RenameBucketRequest request;
        request.ern = vm["bucket"].as<std::string>();
        request.newName = vm["new-name"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("esm", "rename-bucket", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: rename-bucket failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EsmCli::copyBucket(const std::vector<std::string> &args) const {
        po::options_description desc("copy bucket options", kHelpLineLength);
        desc.add_options()
                ("bucket,b", po::value<std::string>()->required(), "name or ERN of the bucket to copy")
                ("new-name,n", po::value<std::string>()->required(), "name of the new bucket")
                ("notify", po::bool_switch()->default_value(false), "announce each copied object to the new bucket's subscribers")
                ("wait,w", po::bool_switch()->default_value(false), "wait for the copy to finish, showing progress");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "copy-bucket", "--bucket <name|ern> --new-name <name> [--notify] [--wait]",
                                   "Creates a bucket configured like an existing one - its encryption key, versioning, lifecycle "
                                   "rules, priority, tags and internal flag - and copies every object into it. The bucket exists as "
                                   "soon as this returns; the objects follow in the background, and the answer carries a job id for "
                                   "get-copy-job. The copy survives an ESM restart: another instance carries on where it stopped. "
                                   "\n\n"
                                   "Objects share their file with the original through a hard link where both are on one disk, which "
                                   "takes no time and no space - the data is freed when the last object using it is deleted. Where a "
                                   "storage directory is on another disk, the bytes are copied. "
                                   "\n\n"
                                   "Only current objects are copied: not their earlier versions, and not objects the lifecycle rules "
                                   "have archived (restore those first). An object already in the new bucket is never overwritten. "
                                   "Copied objects raise no events unless --notify is given.",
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

        const boost::json::object request{
            {"ern", vm["bucket"].as<std::string>()},
            {"newName", vm["new-name"].as<std::string>()},
            {"notify", vm["notify"].as<bool>()}
        };
        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("esm", "copy-bucket", request);
            if (!response.IsSuccess()) {
                std::cerr << "error: copy-bucket failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            if (!vm["wait"].as<bool>()) {
                Core::WriteJson(std::cout, response.body, _pretty);
                return 0;
            }

            // Progress on stderr, so stdout carries only the final state and stays parseable.
            const auto jobId = std::string(response.body.at("jobId").as_string());
            const auto total = response.body.as_object().contains("sourceObjects") ? response.body.at("sourceObjects").as_int64() : 0;
            while (true) {
                std::this_thread::sleep_for(std::chrono::seconds(2));
                const HttpResponse status = client.Post("esm", "get-copy-job", boost::json::object{{"jobId", jobId}});
                if (!status.IsSuccess()) {
                    std::cerr << "\nerror: get-copy-job failed (HTTP " << status.statusCode << "): " << boost::json::serialize(status.body) << std::endl;
                    return 1;
                }
                const auto copied = status.body.at("copiedObjects").as_int64();
                std::cerr << "\rcopied " << copied << (total > 0 ? " of " + std::to_string(total) : std::string()) << " objects" << std::flush;
                if (const auto state = std::string(status.body.at("state").as_string()); state != "RUNNING") {
                    std::cerr << std::endl;
                    Core::WriteJson(std::cout, status.body, _pretty);
                    return state == "FINISHED" ? 0 : 1;
                }
            }
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EsmCli::getCopyJob(const std::vector<std::string> &args) const {
        po::options_description desc("get copy job options", kHelpLineLength);
        desc.add_options()("job-id,j", po::value<std::string>()->required(), "the job id copy-bucket answered with");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "get-copy-job", "--job-id <id>",
                                   "Shows a bucket copy: RUNNING, FINISHED or FAILED, how many objects and bytes have been copied, "
                                   "how many of them share their file through a hard link, how many were skipped and why it "
                                   "stopped if it failed. A finished copy can be asked after for a week.",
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
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("esm", "get-copy-job", boost::json::object{{"jobId", vm["job-id"].as<std::string>()}});
            if (!response.IsSuccess()) {
                std::cerr << "error: get-copy-job failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EsmCli::enableEncryption(const std::vector<std::string> &args) const {
        po::options_description desc("enable encryption options", kHelpLineLength);
        desc.add_options()
                ("bucket,b", po::value<std::string>()->required(), "ERN of the bucket to encrypt")
                ("key,k", po::value<std::string>(), "ID or ERN of the EKM key to encrypt under; a key is created if this is left out");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "enable-encryption", "--bucket <name|ern> [--key <id>]",
                                   "Encrypts the objects written to a bucket from now on. This applies to new uploads and puts only. "
                                   "Each one is encrypted with the bucket's "
                                   "EKM key before it reaches the disk and decrypted on the way back out, so uploads and downloads "
                                   "are unchanged - what changes is that the files under the storage directory are no longer the "
                                   "objects. Without --key a fresh AES-256 key is created for the bucket and belongs to EKM like any "
                                   "other: \"ekm list-keys\" shows it, and deleting it is what makes the bucket's objects "
                                   "unrecoverable. "
                                   "Objects the bucket already holds are left exactly as they are - they stay readable, but they stay "
                                   "as they were stored, and the answer says how many there are; re-upload or copy them through a new "
                                   "bucket if they have to be encrypted too. "
                                   "Enabling it again with another key rotates: new objects go under the new key, existing ones keep "
                                   "the key they name.",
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

        Dto::ESM::EnableEncryptionRequest request;
        request.bucketErn = vm["bucket"].as<std::string>();
        if (vm.contains("key")) request.keyId = vm["key"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("esm", "enable-encryption", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: enable-encryption failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EsmCli::disableEncryption(const std::vector<std::string> &args) const {
        po::options_description desc("disable encryption options", kHelpLineLength);
        desc.add_options()
                ("bucket,b", po::value<std::string>()->required(), "ERN of the bucket to stop encrypting");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "disable-encryption", "--bucket <name|ern>",
                                   "Stops encrypting the objects written to a bucket. This applies to new uploads and puts only: "
                                   "from here on they are stored in the clear, and nothing else changes. "
                                   "Objects already in the bucket are NOT decrypted and NOT rewritten - each one still names the key "
                                   "it was written under and is still decrypted on the way out, so downloads keep working exactly as "
                                   "before. The answer says how many objects are still stored encrypted. "
                                   "The bucket's EKM key is left untouched - not revoked, not scheduled for deletion - because those "
                                   "objects are under it, and deleting it with \"ekm delete-key\" is what would make them "
                                   "unrecoverable. Retire it only once nothing in the bucket is encrypted any more.",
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

        Dto::ESM::DisableEncryptionRequest request;
        request.bucketErn = vm["bucket"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("esm", "disable-encryption", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: disable-encryption failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EsmCli::renameObject(const std::vector<std::string> &args) const {
        po::options_description desc("rename object options", kHelpLineLength);
        desc.add_options()
                ("bucket,b", po::value<std::string>()->required(), "ERN of the bucket the object is in")
                ("key,k", po::value<std::string>()->required(), "current key of the object")
                ("new-key,n", po::value<std::string>()->required(), "key it should have");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "rename-object", "--bucket <name|ern> --key <key> --new-key <key>",
                                   "Renames an object within its bucket. The same thing as \"move-object\" with one bucket, said the way it "
                                   "is usually meant: nothing is copied, and the object keeps its content type, checksum and attributes. "
                                   "Refuses rather than overwriting if something is already stored under the new key.",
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

        Dto::ESM::RenameObjectRequest request;
        request.bucketErn = vm["bucket"].as<std::string>();
        request.key = vm["key"].as<std::string>();
        request.newKey = vm["new-key"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("esm", "rename-object", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: rename-object failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EsmCli::addObjectAttribute(const std::vector<std::string> &args) const {
        po::options_description desc("add object attribute options", kHelpLineLength);
        desc.add_options()
                ("ern,e", po::value<std::string>()->required(), "object ERN")
                ("name,n", po::value<std::string>()->required(), "attribute name")
                ("value,v", po::value<std::string>()->required(), "attribute value")
                ("type,t", po::value<std::string>()->default_value("string"), "attribute type");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "add-object-attribute", "--ern <ern> --name <name> --value <value> [--type <type>]",
                                   "Adds an attribute to an object. The object must not have an attribute of that name yet - use "
                                   "set-object-attribute to change one that exists. The type can be one of int, long, double, float, "
                                   "bool, string, binary, and defaults to string.",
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

        Dto::ESM::ObjectAttributeRequest request;
        request.ern = vm["ern"].as<std::string>();
        request.name = vm["name"].as<std::string>();
        request.value = optionToVariant(vm["value"].as<std::string>(), vm["type"].as<std::string>());

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("esm", "add-object-attribute", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: add-object-attribute failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EsmCli::setObjectAttribute(const std::vector<std::string> &args) const {
        po::options_description desc("set object attribute options", kHelpLineLength);
        desc.add_options()
                ("ern,e", po::value<std::string>()->required(), "object ERN")
                ("name,n", po::value<std::string>()->required(), "attribute name")
                ("value,v", po::value<std::string>()->required(), "attribute value")
                ("type,t", po::value<std::string>()->default_value("string"), "attribute type");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "set-object-attribute", "--ern <ern> --name <name> --value <value> [--type <type>]",
                                   "Sets the value of an existing object attribute. The attribute must exist already - use "
                                   "add-object-attribute to create one. The type can be one of int, long, double, float, bool, "
                                   "string, binary, and defaults to string.",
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

        Dto::ESM::ObjectAttributeRequest request;
        request.ern = vm["ern"].as<std::string>();
        request.name = vm["name"].as<std::string>();
        request.value = optionToVariant(vm["value"].as<std::string>(), vm["type"].as<std::string>());

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("esm", "set-object-attribute", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: set-object-attribute failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EsmCli::listObjectAttributes(const std::vector<std::string> &args) const {
        po::options_description desc("list object attributes options", kHelpLineLength);
        desc.add_options()
                ("ern,e", po::value<std::string>()->required(), "object ERN");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "list-object-attributes", "--ern <ern>",
                                   "Lists every attribute of an object, with each value's type. An object with no attributes "
                                   "lists an empty set rather than failing.",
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

        Dto::ESM::ListObjectAttributesRequest request;
        request.ern = vm["ern"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("esm", "list-object-attributes", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                std::cerr << "error: list-object-attributes failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EsmCli::deleteObjectAttribute(const std::vector<std::string> &args) const {
        po::options_description desc("delete object attribute options", kHelpLineLength);
        desc.add_options()
                ("ern,e", po::value<std::string>()->required(), "object ERN")
                ("name,n", po::value<std::string>()->required(), "attribute name");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "delete-object-attribute", "--ern <ern> --name <name>",
                                   "Deletes an attribute from an object. The attribute must exist; deleting one that was never "
                                   "stored is reported as an error rather than silently succeeding.",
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

        Dto::ESM::DeleteObjectAttributeRequest request;
        request.ern = vm["ern"].as<std::string>();
        request.name = vm["name"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            if (const HttpResponse response = client.Post("esm", "delete-object-attribute", boost::json::value_from(request)); !response.IsSuccess()) {
                std::cerr << "error: delete-object-attribute failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EsmCli::subscribe(const std::vector<std::string> &args) const {
        po::options_description desc("subscribe options", kHelpLineLength);
        desc.add_options()
                ("source-ern,s", po::value<std::string>()->required(), "source bucket ERN")
                ("type,t", po::value<std::string>()->default_value("SQS"), "subscription type: SQS or SNS")
                ("target-ern,q", po::value<std::string>()->required(), "target ERN (an EQS queue ERN for SQS, an ENS topic ERN for SNS)");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "subscribe", "--source-ern <bucketErn> --target-ern <queueErn|topicErn> [--type SQS|SNS]",
                                   "Subscribes a target resource to a bucket, so a notification is sent to the target "
                                   "every time an object is created in the bucket. Type SQS (the default) delivers "
                                   "straight to an EQS queue; type SNS delivers to an ENS topic, from where it fans "
                                   "out further to that topic's own SQS subscribers.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::ESM::SubscribeRequest request;
        request.sourceErn = vm["source-ern"].as<std::string>();
        request.type = vm["type"].as<std::string>();
        request.targetErn = vm["target-ern"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("esm", "subscribe", boost::json::value_from(request));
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

    int EsmCli::unsubscribe(const std::vector<std::string> &args) const {
        po::options_description desc("unsubscribe options", kHelpLineLength);
        desc.add_options()
                ("subscription,s", po::value<std::string>()->required(), "subscription ERN");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "unsubscribe", "--subscription <ern>",
                                   "Deletes a subscription, identified by the ERN returned by euclid-cli-esm-subscribe(1). "
                                   "Deleting an ERN with no matching subscription is not an error.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::ESM::UnsubscribeRequest request;
        request.ern = vm["subscription"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            if (const HttpResponse response = client.Post("esm", "unsubscribe", boost::json::value_from(request)); !response.IsSuccess()) {
                std::cerr << "error: unsubscribe failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EsmCli::listSubscriptions(const std::vector<std::string> &args) const {
        po::options_description desc("list subscriptions options", kHelpLineLength);
        desc.add_options()
                ("bucket,b", po::value<std::string>()->required(), "bucket name; a full ERN also works and is what reaches another namespace");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("esm", "list-subscriptions", "--bucket <name|ern>",
                                   "Lists the subscriptions of a bucket, identified by its Euclid resource name (ERN).",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::ESM::ListSubscriptionsRequest request;
        request.bucketErn = vm["bucket"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("esm", "list-subscriptions", boost::json::value_from(request));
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
}