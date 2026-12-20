// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// C++ includes
#include <algorithm>
#include <cctype>
#include <sstream>

// Euclid includes
#include <euclid/cli/eag/EagCli.h>

namespace Euclid::CLI {

    namespace po = boost::program_options;

    namespace {

        // Sends one route-management request and prints whatever comes back. Every action here is
        // the same shape - build an object, post it, print it - so the only thing worth writing
        // per action is the object itself.
        int Send(const std::string &endpoint, const Credentials::Entry &authentication, const std::string &caCertPath,
                 const bool pretty, const std::string &action, const boost::json::object &request) {
            try {
                const HttpClient client(endpoint, authentication, caCertPath);
                const HttpResponse response = client.Post("eag", action, request);
                if (!response.IsSuccess()) {
                    std::cerr << "error: " << action << " failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                    return 1;
                }
                Core::WriteJson(std::cout, response.body, pretty);
                return 0;
            } catch (const std::exception &ex) {
                std::cerr << "error: " << ex.what() << std::endl;
                return 1;
            }
        }

        // Caught here rather than server-side, because a path typed without its leading slash is
        // the mistake somebody actually makes, and the answer should name the argument.
        bool ValidPath(const std::string &path, const std::string &action) {
            if (path.starts_with("/")) return true;
            std::cerr << "error: " << action << " failed: --path must start with '/', e.g. /resource\n";
            return false;
        }

        // Splits a comma-separated list of addresses or CIDR ranges, e.g. "10.0.0.0/8, 2001:db8::/32".
        // Kept as typed: the server parses and canonicalises them, and its error names the bad one.
        boost::json::array SplitSources(const std::string &value) {
            boost::json::array sources;
            std::stringstream ss(value);
            for (std::string part; std::getline(ss, part, ',');) {
                const auto first = part.find_first_not_of(" \t");
                const auto last = part.find_last_not_of(" \t");
                if (first == std::string::npos) continue;
                sources.push_back(boost::json::string(part.substr(first, last - first + 1)));
            }
            return sources;
        }

        // Splits a comma-separated method list into upper-cased entries, e.g. "get, post" -> two.
        // Empty stays empty, which is what the server reads as "every method".
        boost::json::array SplitMethods(const std::string &value) {
            boost::json::array methods;
            std::stringstream ss(value);
            for (std::string part; std::getline(ss, part, ',');) {
                const auto first = part.find_first_not_of(" \t");
                const auto last = part.find_last_not_of(" \t");
                if (first == std::string::npos) continue;

                auto method = part.substr(first, last - first + 1);
                std::ranges::transform(method, method.begin(), [](const unsigned char c) { return static_cast<char>(std::toupper(c)); });
                methods.push_back(boost::json::string(method));
            }
            return methods;
        }

        // The same for content types, which unlike methods are lower-cased: "application/JSON" and
        // "application/json" are one type, and a header is matched against these as it arrives.
        boost::json::array SplitContentTypes(const std::string &value) {
            boost::json::array contentTypes;
            std::stringstream ss(value);
            for (std::string part; std::getline(ss, part, ',');) {
                const auto first = part.find_first_not_of(" \t");
                const auto last = part.find_last_not_of(" \t");
                if (first == std::string::npos) continue;

                auto contentType = part.substr(first, last - first + 1);
                std::ranges::transform(contentType, contentType.begin(), [](const unsigned char c) { return static_cast<char>(std::tolower(c)); });
                contentTypes.push_back(boost::json::string(contentType));
            }
            return contentTypes;
        }

        bool ValidAuthentication(const std::string &authentication, const std::string &action) {
            if (authentication == "none" || authentication == "euclid" || authentication == "basic") return true;
            std::cerr << "error: " << action << " failed: --authentication must be \"none\", \"euclid\" or \"basic\"\n";
            return false;
        }

        // The changes update-route and copy-route both accept: one list, so a setting that can be
        // changed on a route can be changed on a copy of it, and the two cannot drift apart.
        void addRouteChangeOptions(po::options_description &desc) {
            desc.add_options()
                    ("path,p", po::value<std::string>(), "new path prefix")
                    ("type,t", po::value<std::string>(), "proxy or upload")
                    ("application,a", po::value<std::string>(), "application the requests are sent to")
                    ("module,M", po::value<std::string>(), "euclid module the requests are sent to instead of an application")
                    ("action", po::value<std::string>(), "the action the module answers for on this route")
                    ("bucket,b", po::value<std::string>(), "upload routes only: ERN of the bucket bodies are written to")
                    ("key-prefix,k", po::value<std::string>(), "upload routes only: prefix every key is confined to")
                    ("max-bytes,x", po::value<std::int64_t>(), "upload routes only: largest body accepted, in bytes; 0 for no limit")
                    ("part-size,s", po::value<std::int64_t>(), "upload routes only: bytes per part streamed to ESM")
                    ("content-types,c", po::value<std::string>(), "upload routes only: comma-separated content types accepted; an empty string for any")
                    ("methods,m", po::value<std::string>(), "comma-separated HTTP methods, or an empty string for all of them")
                    ("region,R", po::value<std::string>(), "region requests on this route act in")
                    ("namespace,N", po::value<std::string>(), "namespace requests on this route act in")
                    ("authentication,A", po::value<std::string>(), "none, euclid or basic")
                    ("timeout,T", po::value<std::int64_t>(), "seconds the backend has to answer, 1 to 3600; 0 to go back to the gateway's default")
                    ("allowed-sources", po::value<std::string>(), "comma-separated client addresses or CIDR ranges allowed to call the route, e.g. 10.0.0.0/8,192.168.1.7; an empty string for anywhere")
                    ("active", po::value<bool>(), "true to put the route into service, false to take it out");
        }

        // Adds to request every change the command line names. False, having said why, when one of
        // them cannot be sent.
        bool readRouteChanges(const po::variables_map &vm, boost::json::object &request, const std::string &action) {
            if (vm.contains("path")) {
                const auto path = vm["path"].as<std::string>();
                if (!ValidPath(path, action)) return false;
                request["path"] = path;
            }
            if (vm.contains("type")) {
                auto type = vm["type"].as<std::string>();
                std::ranges::transform(type, type.begin(), [](const unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (type != "proxy" && type != "upload") {
                    std::cerr << "error: " << action << " failed: --type must be proxy or upload\n";
                    return false;
                }
                request["type"] = type;
            }
            if (vm.contains("application")) request["applicationId"] = vm["application"].as<std::string>();
            if (vm.contains("module")) request["moduleTarget"] = vm["module"].as<std::string>();
            if (vm.contains("action")) request["moduleAction"] = vm["action"].as<std::string>();
            if (vm.contains("bucket")) request["bucket"] = vm["bucket"].as<std::string>();
            if (vm.contains("key-prefix")) request["keyPrefix"] = vm["key-prefix"].as<std::string>();
            if (vm.contains("max-bytes")) request["maxBytes"] = vm["max-bytes"].as<std::int64_t>();
            if (vm.contains("part-size")) request["partSize"] = vm["part-size"].as<std::int64_t>();
            if (vm.contains("content-types")) request["contentTypes"] = SplitContentTypes(vm["content-types"].as<std::string>());
            if (vm.contains("region")) request["region"] = vm["region"].as<std::string>();
            if (vm.contains("namespace")) request["namespace"] = vm["namespace"].as<std::string>();
            if (vm.contains("methods")) request["methods"] = SplitMethods(vm["methods"].as<std::string>());
            if (vm.contains("authentication")) {
                const auto authentication = vm["authentication"].as<std::string>();
                if (!ValidAuthentication(authentication, action)) return false;
                request["authentication"] = authentication;
            }
            if (vm.contains("timeout")) request["timeout"] = vm["timeout"].as<std::int64_t>();
            if (vm.contains("allowed-sources")) request["allowedSources"] = SplitSources(vm["allowed-sources"].as<std::string>());
            if (vm.contains("active")) request["active"] = vm["active"].as<bool>();
            return true;
        }

    }// namespace

    EagCli::EagCli(std::string endpoint, Credentials::Entry authentication, const bool pretty, std::string caCertPath) : _endpoint(std::move(endpoint)), _authentication(std::move(authentication)), _pretty(pretty), _caCertPath(std::move(caCertPath)) {}

    /**
     * @brief Every action this module takes, with the one-line summary each is listed by.
     *
     * @par
     * A table rather than an initialiser inside the help branch, because two things read
     * it now: "help", and tab completion. An action listed in one and not the other is an
     * action somebody cannot find.
     */
    const std::vector<std::pair<std::string, std::string> > &EagCli::Actions() {
        static const std::vector<std::pair<std::string, std::string> > kActions = {
                {"add-allowed-source", "Allow more client addresses or CIDR ranges to call a route"},
                {"copy-route", "Create a route from an existing one, changing only what is named"},
                {"create-route", "Publish a path through the gateway, pointing it at an application"},
                {"delete-route", "Remove a route, taking its path out of service"},
                {"get-route", "Show one route's definition"},
                {"get-route-count", "Count routes, optionally by route ID prefix or regex"},
                {"list-allowed-sources", "List the client addresses and CIDR ranges a route accepts requests from"},
                {"list-listeners", "List the ports the gateway answers on and what each speaks"},
                {"list-routes", "List the configured routes"},
                {"remove-allowed-source", "Stop allowing client addresses or CIDR ranges to call a route"},
                {"rename-route", "Give a route another name, leaving everything else as it is"},
                {"update-route", "Change an existing route's path, application or authentication"},
        };
        return kActions;
    }
    int EagCli::process(const std::string &action, const std::vector<std::string> &args) const {
        if (action == "help" || action == "--help" || action == "-h") {
            return PrintModuleHelp("eag", Actions());
        }

        // Administrator-only, for the same reason ets is: a route decides what the installation
        // exposes to the outside world and whether reaching it needs a credential at all. Checked
        // here for a clearer message than the 403 the server would return; the server checks
        // regardless, so this is a fail-fast and not the security boundary.
        if (!IsHelpRequest(args)) {
            if (_authentication.token.empty()) {
                std::cerr << "error: " << action << " failed: not authenticated; run 'euclid-cli eam login' again\n";
                return 1;
            }
            if (!_authentication.isAdmin) {
                std::cerr << "error: " << action << " failed: administrator privileges required\n";
                return 1;
            }
        }

        if (action == "create-route") return createRoute(args);
        if (action == "update-route") return updateRoute(args);
        if (action == "copy-route") return copyRoute(args);
        if (action == "rename-route") return renameRoute(args);
        if (action == "list-routes") return listRoutes(args);
        if (action == "get-route") return getRoute(args);
        if (action == "get-route-count") return getRouteCount(args);
        if (action == "list-allowed-sources") return listAllowedSources(args);
        if (action == "add-allowed-source") return addAllowedSource(args);
        if (action == "remove-allowed-source") return removeAllowedSource(args);
        if (action == "delete-route") return deleteRoute(args);
        if (action == "list-listeners") return listListeners(args);

        std::cerr << "error: unknown eag action '" << action << "'\n";
        return 1;
    }

    int EagCli::createRoute(const std::vector<std::string> &args) const {
        po::options_description desc("create a route", kHelpLineLength);
        desc.add_options()
                ("route-id,r", po::value<std::string>()->required(), "name for the route, unique within the installation")
                ("path,p", po::value<std::string>()->required(), "path prefix to publish, e.g. /resource")
                ("type,t", po::value<std::string>()->default_value("proxy"), "proxy (forward the request to an application or module) or upload (write the body into a bucket)")
                ("application,a", po::value<std::string>(), "application the requests are sent to")
                ("module,M", po::value<std::string>(), "euclid module the requests are sent to instead of an application, e.g. eam")
                ("action", po::value<std::string>(), "the one action the module answers for on this route, e.g. login")
                ("bucket,b", po::value<std::string>(), "upload routes only: ERN of the bucket bodies are written to")
                ("key-prefix,k", po::value<std::string>(), "upload routes only: prefix every key is confined to")
                ("max-bytes,x", po::value<std::int64_t>(), "upload routes only: largest body accepted, in bytes; 0 for no limit")
                ("part-size,s", po::value<std::int64_t>(), "upload routes only: bytes per part streamed to ESM; defaults to 5 MB")
                ("content-types,c", po::value<std::string>(), "upload routes only: comma-separated content types accepted; omit for any")
                ("methods,m", po::value<std::string>(), "comma-separated HTTP methods this route answers for, e.g. GET,POST; omit for all of them")
                ("region,R", po::value<std::string>(), "region requests on this route act in; defaults to your own")
                ("namespace,N", po::value<std::string>(), "namespace requests on this route act in; defaults to the one you are working in")
                ("authentication,A", po::value<std::string>()->default_value("none"), "none (anybody may call it), euclid (a bearer token, RFC 9421 signature or SigV4) or basic (HTTP Basic against a euclid user password)")
                ("timeout,T", po::value<std::int64_t>(), "seconds the backend has to answer, 1 to 3600; omit or 0 for the gateway's default (euclid.gateway.http.backend-timeout)")
                ("allowed-sources", po::value<std::string>(), "comma-separated client addresses or CIDR ranges allowed to call the route, e.g. 10.0.0.0/8,2001:db8::/32; omit for anywhere. Others get 403 Forbidden")
                ("inactive,i", po::bool_switch(), "create the route but leave it out of service until update-route activates it");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eag", "create-route",
                                   "--route-id <id> --path <prefix> "
                                   "(--application <name> | --module <name> --action <name> | --type upload --bucket <ern>) "
                                   "[--methods <list>] [--region <name>] [--namespace <name>] "
                                   "[--authentication none|euclid|basic] [--key-prefix <prefix>] [--max-bytes <n>] "
                                   "[--part-size <n>] [--content-types <list>] [--timeout <seconds>] [--allowed-sources <list>] [--inactive]",
                                   "Publishes a path prefix on the gateway's port and sends everything beneath it to "
                                   "an application, one instance at a time in turn. The path is forwarded unchanged, "
                                   "so a route on /resource reaches the application as "
                                   "/resource/searchById?id=123 - the application sees the URL its callers "
                                   "typed, and nothing about the route appears in it. "
                                   "The instances are found from the ports the manager handed them, so an application "
                                   "that scales from one instance to eight is spread across eight backends within a "
                                   "few seconds without the route being touched. "
                                   "Longest prefix wins: a route on /resource carries everything below it, and "
                                   "a later, more specific /resource/export takes precedence for its own "
                                   "subtree. A prefix only matches whole segments, so /resource never claims "
                                   "/resource-intern. "
                                   "--module publishes a euclid module's own action instead of an application: "
                                   "\"--module eam --action login\" makes the named path a login endpoint, which is what "
                                   "lets something outside euclid get a token without also having to reach euclid's "
                                   "own gateway on another port. One action per route, deliberately - a route that "
                                   "took its action from the path would publish every action the module has, "
                                   "including the ones that delete things. The request goes to euclid's own gateway, "
                                   "since a module listens on a socket nothing outside the host can reach. "
                                   "The route carries the region and namespace its requests act in, and the gateway "
                                   "puts them on every request it forwards - so a browser or a curl script needs to "
                                   "know nothing about euclid's own headers. They default to yours, and are worth "
                                   "naming when they differ: a route published for one namespace should not act in "
                                   "another just because an administrator of the first configured it. A caller that "
                                   "does send them keeps what it sent, and is refused if it is not permitted, rather "
                                   "than being quietly moved. "
                                   "Without --methods the route answers for every method. Naming some restricts it to "
                                   "those, and anything else on the path is answered with 405 and an Allow header "
                                   "rather than 404 - the caller is told the resource is there and they asked the "
                                   "wrong way round. Two routes may share a path as long as their methods do not "
                                   "overlap, which is how reads and writes of one resource can go to different "
                                   "applications without the caller seeing a seam. "
                                   "With --authentication euclid the gateway requires a euclid credential - a bearer "
                                   "token from \"eam login\", an RFC 9421 signature or SigV4 - and refuses the request "
                                   "before any application sees it. With basic it requires HTTP Basic instead, checked "
                                   "against the same euclid user passwords, and answers an unauthenticated caller with "
                                   "WWW-Authenticate so a browser prompts for a username and password; that is the one "
                                   "to reach for when the caller is a person at a browser or a script with nothing but "
                                   "curl. With none it forwards everything, which is what a route behind an external "
                                   "gateway or an application doing its own authentication wants. "
                                   "--timeout is how long the backend has to answer a request on this route before the "
                                   "caller is given 504 Gateway Timeout. Without it the route follows the gateway's "
                                   "own setting, euclid.gateway.http.backend-timeout, 60 seconds unless changed; set it "
                                   "for a route whose calls are known to take longer, such as a bulk export. "
                                   "\n\n"
                                   "--type upload makes the gateway the endpoint rather than a way to one: the body is "
                                   "streamed into the bucket named by --bucket, under the key given by the rest of the "
                                   "path, and nothing is forwarded. Such a route takes no --application and no "
                                   "--module, and must set --authentication, since without one it would be a public "
                                   "write endpoint into the bucket. "
                                   "--key-prefix confines every key it writes, the way a transfer server's home "
                                   "directory does - without it anybody who may upload at all may overwrite anything "
                                   "the bucket holds. --max-bytes caps one body and --content-types restricts what is "
                                   "accepted, both refused before the body is read rather than after. --part-size is "
                                   "how much is held in memory at a time on the way to ESM, and the size under which "
                                   "an object is stored in one piece instead of as a multipart upload.",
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

        const auto path = vm["path"].as<std::string>();
        const auto authentication = vm["authentication"].as<std::string>();
        if (!ValidPath(path, "create-route")) return 1;
        if (!ValidAuthentication(authentication, "create-route")) return 1;

        auto type = vm["type"].as<std::string>();
        std::ranges::transform(type, type.begin(), [](const unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (type != "proxy" && type != "upload") {
            std::cerr << "error: create-route failed: --type must be proxy or upload\n";
            return 1;
        }

        const auto hasApplication = vm.contains("application");
        const auto hasModule = vm.contains("module");
        if (type == "upload") {
            // Said here rather than letting the server say it, because the difference between the
            // two kinds of route is exactly what a caller writing their first upload route is
            // liable to get wrong, and a message naming the flag they used is more use than one
            // naming the field it became.
            if (hasApplication || hasModule) {
                std::cerr << "error: create-route failed: an upload route takes --bucket, not --application or --module\n";
                return 1;
            }
            if (!vm.contains("bucket")) {
                std::cerr << "error: create-route failed: an upload route needs --bucket\n";
                return 1;
            }
            if (authentication == "none") {
                std::cerr << "error: create-route failed: an upload route needs --authentication euclid or basic;"
                             " without one it is a public write endpoint into the bucket\n";
                return 1;
            }
        } else {
            if (hasApplication == hasModule) {
                std::cerr << "error: create-route failed: name either --application or --module, not both and not neither\n";
                return 1;
            }
            if (hasModule && !vm.contains("action")) {
                std::cerr << "error: create-route failed: --module also needs --action\n";
                return 1;
            }
            if (vm.contains("bucket")) {
                std::cerr << "error: create-route failed: --bucket is only meaningful with --type upload\n";
                return 1;
            }
        }

        boost::json::object request{
                {"routeId", vm["route-id"].as<std::string>()},
                {"path", path},
                {"type", type},
                {"applicationId", hasApplication ? vm["application"].as<std::string>() : std::string()},
                {"moduleTarget", hasModule ? vm["module"].as<std::string>() : std::string()},
                {"moduleAction", vm.contains("action") ? vm["action"].as<std::string>() : std::string()},
                // region and namespace are added below, and only when they were named - see there.
                {"methods", vm.contains("methods") ? SplitMethods(vm["methods"].as<std::string>()) : boost::json::array{}},
                {"authentication", authentication},
                {"active", !vm["inactive"].as<bool>()}
        };
        // Sent only when the caller named them. An empty string is not the same as saying nothing:
        // the server falls back to the request's own x-euclid-namespace when the field is absent,
        // and a present-but-empty one wins over that fallback - which put every route created
        // without --namespace into namespace "", where get-route and list-routes (both scoped to
        // the caller's namespace) could no longer see it. The route was served, because a listener
        // carries the routes of no namespace whatever it is bound to, and was unmanageable.
        if (vm.contains("region")) request["region"] = vm["region"].as<std::string>();
        if (vm.contains("namespace")) request["namespace"] = vm["namespace"].as<std::string>();
        if (vm.contains("timeout")) request["timeout"] = vm["timeout"].as<std::int64_t>();
        if (vm.contains("allowed-sources")) request["allowedSources"] = SplitSources(vm["allowed-sources"].as<std::string>());

        if (type == "upload") {
            request["bucket"] = vm["bucket"].as<std::string>();
            if (vm.contains("key-prefix")) request["keyPrefix"] = vm["key-prefix"].as<std::string>();
            if (vm.contains("max-bytes")) request["maxBytes"] = vm["max-bytes"].as<std::int64_t>();
            if (vm.contains("part-size")) request["partSize"] = vm["part-size"].as<std::int64_t>();
            if (vm.contains("content-types")) request["contentTypes"] = SplitContentTypes(vm["content-types"].as<std::string>());
        }

        return Send(_endpoint, _authentication, _caCertPath, _pretty, "create-route", request);
    }

    int EagCli::updateRoute(const std::vector<std::string> &args) const {
        po::options_description desc("update a route", kHelpLineLength);
        desc.add_options()
                ("route-id,r", po::value<std::string>()->required(), "route to change");
        addRouteChangeOptions(desc);

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eag", "update-route",
                                   "--route-id <id> [--path <prefix>] [--application <name>] [--methods <list>] "
                                   "[--authentication none|euclid|basic] [--timeout <seconds>] [--allowed-sources <list>] [--active true|false]",
                                   "Changes an existing route. Anything not named is left as it is, so one setting can "
                                   "be changed without restating the rest. "
                                   "The gateway re-reads its routes every few seconds, so a change takes effect "
                                   "shortly after this returns rather than at the next restart. "
                                   "--methods replaces the whole list rather than adding to it, and \"--methods ''\" "
                                   "puts the route back to answering for every method. "
                                   "--allowed-sources replaces the whole list too, and \"--allowed-sources ''\" "
                                   "opens the route to every address again. "
                                   "--active false is the way to take a path out of service without losing its "
                                   "definition: the gateway stops carrying it and answers 404, and --active true puts "
                                   "it back exactly as it was. "
                                   "--timeout changes how long the backend has to answer before the caller is given "
                                   "504, and \"--timeout 0\" puts the route back on the gateway's default. "
                                   "\n\n"
                                   "The upload settings - --bucket, --key-prefix, --max-bytes, --part-size and "
                                   "--content-types - apply to a route of --type upload. What makes a route coherent "
                                   "is the combination, so the result is checked as a whole rather than field by "
                                   "field: an upload route still has to name a bucket and no application, and still "
                                   "has to require authentication, however few of those this one command changed.",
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

        boost::json::object request{{"routeId", vm["route-id"].as<std::string>()}};

        if (!readRouteChanges(vm, request, "update-route")) return 1;

        return Send(_endpoint, _authentication, _caCertPath, _pretty, "update-route", request);
    }

    int EagCli::copyRoute(const std::vector<std::string> &args) const {
        po::options_description desc("copy a route", kHelpLineLength);
        desc.add_options()
                ("route-id,r", po::value<std::string>()->required(), "route to copy")
                ("new-route-id,n", po::value<std::string>(), "the copy's routeId; defaults to the source's, which needs --namespace");
        addRouteChangeOptions(desc);

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eag", "copy-route",
                                   "--route-id <id> [--new-route-id <id>] [--path <prefix>] [--namespace <ns>] [--methods <list>] "
                                   "[--application <name>] [...any option update-route takes]",
                                   "Creates a route from an existing one. The copy has everything the source has, with "
                                   "the options given here changed exactly as update-route would change them, and is "
                                   "stored under its own routeId - the source is not touched. "
                                   "\n\n"
                                   "A copy cannot answer for the same path and methods as the route it was copied from "
                                   "in the same namespace, so it has to differ in at least one: --path, --methods or "
                                   "--namespace. Copying into another namespace keeps the source's routeId unless "
                                   "--new-route-id names another; within the same namespace, --new-route-id is needed. "
                                   "The result is checked as a whole, as an update is: the application has to exist in "
                                   "the copy's namespace, and an upload route still needs a bucket and authentication. "
                                   "\n\n"
                                   "--inactive is not an option here; add \"--active false\" to create the copy out of "
                                   "service.",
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

        boost::json::object request{{"routeId", vm["route-id"].as<std::string>()}};
        if (vm.contains("new-route-id")) request["newRouteId"] = vm["new-route-id"].as<std::string>();

        if (!readRouteChanges(vm, request, "copy-route")) return 1;

        return Send(_endpoint, _authentication, _caCertPath, _pretty, "copy-route", request);
    }

    int EagCli::renameRoute(const std::vector<std::string> &args) const {
        po::options_description desc("rename a route", kHelpLineLength);
        desc.add_options()
                ("route-id,r", po::value<std::string>()->required(), "route to rename")
                ("new-route-id,n", po::value<std::string>()->required(), "its new name");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eag", "rename-route", "--route-id <id> --new-route-id <id>",
                                   "Gives a route another name. Its path, backend, authentication, state and namespace "
                                   "stay as they are, and so does what the gateway serves - the rename is a single "
                                   "change, so the gateway never sees the route twice or not at all. Its ERN changes with "
                                   "the name, so a grant naming the old ERN no longer matches it. "
                                   "\n\n"
                                   "A route that an application's euclid/ folder declares is refused: rename it in the "
                                   "declaration and apply the application, or the next apply would create the old one "
                                   "again. To move a route to another namespace, use copy-route and then delete-route.",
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

        const boost::json::object request{{"routeId", vm["route-id"].as<std::string>()},
                                          {"newRouteId", vm["new-route-id"].as<std::string>()}};
        return Send(_endpoint, _authentication, _caCertPath, _pretty, "rename-route", request);
    }

    int EagCli::listRoutes(const std::vector<std::string> &args) const {
        po::options_description desc("list routes", kHelpLineLength);
        desc.add_options()
                ("prefix,p", po::value<std::string>(), "only routes whose route ID starts with this");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eag", "list-routes", "[--prefix <route-id>]",
                                   "Lists the configured routes with their paths, applications, authentication and "
                                   "whether they are in service. "
                                   "Inactive routes are listed too - they are configuration that exists but is not "
                                   "being served, and leaving them out would make a route somebody deactivated look "
                                   "deleted.",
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

        boost::json::object request;
        if (vm.contains("prefix")) request["prefix"] = vm["prefix"].as<std::string>();

        return Send(_endpoint, _authentication, _caCertPath, _pretty, "list-routes", request);
    }

    int EagCli::listListeners(const std::vector<std::string> &args) const {
        const po::options_description desc("list listeners", kHelpLineLength);

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eag", "list-listeners", "",
                                   "Lists the ports the gateway answers on: the namespace each serves, whether it "
                                   "speaks HTTP or HTTPS, and for an HTTPS one the certificate it terminates TLS "
                                   "with, down to its subject, fingerprint and expiry date. "
                                   "Read-only, because a listener is configuration ("
                                   "euclid.modules.eag.listeners) and a restart, not something to be re-bound "
                                   "remotely. "
                                   "\"serving\" says whether the ports are actually bound: a listener whose port was "
                                   "taken, or whose certificate could not be loaded, is still listed - the module "
                                   "keeps running so the route table can be managed - but nothing it names is being "
                                   "answered.",
                                   desc);
        }

        return Send(_endpoint, _authentication, _caCertPath, _pretty, "list-listeners", boost::json::object{});
    }

    int EagCli::getRoute(const std::vector<std::string> &args) const {
        po::options_description desc("get a route", kHelpLineLength);
        desc.add_options()
                ("route-id,r", po::value<std::string>()->required(), "route to show");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eag", "get-route", "--route-id <id>",
                                   "Shows one route's definition: the path it publishes, the application behind it, "
                                   "what it requires of a caller, and whether it is currently in service.",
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

        return Send(_endpoint, _authentication, _caCertPath, _pretty, "get-route",
                    boost::json::object{{"routeId", vm["route-id"].as<std::string>()}});
    }

    int EagCli::getRouteCount(const std::vector<std::string> &args) const {
        po::options_description desc("count routes", kHelpLineLength);
        desc.add_options()
                ("prefix,p", po::value<std::string>(), "only count routes whose route ID starts with this")
                ("regex", po::value<std::string>(), "only count routes whose route ID matches this regular expression (MongoDB/PCRE syntax), "
                                                    "anywhere in the ID unless anchored with ^ or $; not together with --prefix");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eag", "get-route-count", "[--prefix <route-id> | --regex <pattern>]",
                                   "Counts the routes of the session's account and namespace, optionally only those whose route ID "
                                   "starts with a prefix or matches a regular expression. Inactive routes are counted too, as "
                                   "list-routes lists them. Prints {count}, with the filter echoed back as prefix and matchType, "
                                   "because a bare number does not say what it counted.",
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

        boost::json::object request;
        if (vm.contains("prefix")) request["prefix"] = vm["prefix"].as<std::string>();
        if (vm.contains("regex")) {
            request["prefix"] = vm["regex"].as<std::string>();
            request["matchType"] = "regex";
        }

        return Send(_endpoint, _authentication, _caCertPath, _pretty, "get-route-count", request);
    }

    int EagCli::listAllowedSources(const std::vector<std::string> &args) const {
        po::options_description desc("list a route's allowed sources", kHelpLineLength);
        desc.add_options()
                ("route-id,r", po::value<std::string>()->required(), "route whose allowed sources to list");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eag", "list-allowed-sources", "--route-id <id>",
                                   "Lists the client addresses and CIDR ranges a route accepts requests from, in the canonical "
                                   "form they are stored in (a single address as /32 or /128). Prints {routeId, allowedSources, "
                                   "count, restricted}. An empty list means the route is open to every address, and restricted "
                                   "says so as false. Change it with add-allowed-source and remove-allowed-source, or replace it with update-route --allowed-sources.",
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

        return Send(_endpoint, _authentication, _caCertPath, _pretty, "list-allowed-sources",
                    boost::json::object{{"routeId", vm["route-id"].as<std::string>()}});
    }

    int EagCli::addAllowedSource(const std::vector<std::string> &args) const {
        po::options_description desc("allow more addresses to call a route", kHelpLineLength);
        desc.add_options()
                ("route-id,r", po::value<std::string>()->required(), "route to change")
                ("source,s", po::value<std::string>()->required(), "comma-separated client addresses or CIDR ranges to allow, e.g. 192.168.178.0/24,fd00::/8");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eag", "add-allowed-source", "--route-id <id> --source <list>",
                                   "Adds client addresses or CIDR ranges to the ones a route accepts requests from, keeping those "
                                   "already listed; an entry that is listed already is left as it is. "
                                   "Careful with a route that has no list yet: it is open to every address, and after this it "
                                   "accepts only the entries added - the answer's restricted turns true. "
                                   "Prints the route's list as list-allowed-sources does, with the entries that were new as added.",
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

        auto sources = SplitSources(vm["source"].as<std::string>());
        if (sources.empty()) {
            std::cerr << "error: add-allowed-source failed: --source names no address" << std::endl;
            return 1;
        }
        return Send(_endpoint, _authentication, _caCertPath, _pretty, "add-allowed-source",
                    boost::json::object{{"routeId", vm["route-id"].as<std::string>()}, {"sources", std::move(sources)}});
    }

    int EagCli::removeAllowedSource(const std::vector<std::string> &args) const {
        po::options_description desc("stop allowing addresses to call a route", kHelpLineLength);
        desc.add_options()
                ("route-id,r", po::value<std::string>()->required(), "route to change")
                ("source,s", po::value<std::string>()->required(), "comma-separated client addresses or CIDR ranges to remove, as listed or in any equivalent form")
                ("open", po::bool_switch(), "allow removing the last entry, which opens the route to every address");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eag", "remove-allowed-source", "--route-id <id> --source <list> [--open]",
                                   "Removes client addresses or CIDR ranges from the ones a route accepts requests from. "
                                   "Each has to be listed - 192.168.1.7 removes 192.168.1.7/32 - and if one is not, nothing is "
                                   "removed and the error names it. A range is removed as listed, never split: removing "
                                   "10.0.0.5 from a route that allows 10.0.0.0/8 is an error, not a hole in the range. "
                                   "Removing the last entry would open the route to every address, so it is refused unless "
                                   "--open is given.",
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

        auto sources = SplitSources(vm["source"].as<std::string>());
        if (sources.empty()) {
            std::cerr << "error: remove-allowed-source failed: --source names no address" << std::endl;
            return 1;
        }
        boost::json::object request{{"routeId", vm["route-id"].as<std::string>()}, {"sources", std::move(sources)}};
        if (vm["open"].as<bool>()) request["open"] = true;
        return Send(_endpoint, _authentication, _caCertPath, _pretty, "remove-allowed-source", request);
    }

    int EagCli::deleteRoute(const std::vector<std::string> &args) const {
        po::options_description desc("delete a route", kHelpLineLength);
        desc.add_options()
                ("route-id,r", po::value<std::string>()->required(), "route to delete");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eag", "delete-route", "--route-id <id>",
                                   "Deletes a route. Its path stops being served within a few seconds and callers get "
                                   "404 from then on. Nothing else is touched - the application behind it keeps "
                                   "running, and any other route pointing at it keeps working. "
                                   "To take a path out of service without losing how it was configured, use "
                                   "\"update-route --active false\" instead.",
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

        Send(_endpoint, _authentication, _caCertPath, _pretty, "delete-route",
             boost::json::object{{"routeId", vm["route-id"].as<std::string>()}});
        return 0;
    }

}// namespace Euclid::CLI