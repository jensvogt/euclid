// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//
// Created by vogje01 on 9/5/26.
//

// C++ includes
#include <algorithm>
#include <cctype>
#include <optional>
#include <set>
#include <string>
#include <variant>
#include <vector>

// Euclid includes
#include <EagServer.h>
#include <ListenerCertificate.h>
#include <euclid/core/Configuration.h>
#include <euclid/core/DateTimeUtils.h>
#include <euclid/core/ErnUtils.h>
#include <euclid/core/monitoring/MonitoringTimer.h>
#include <euclid/database/entity/eag/SourceRange.h>
#include <euclid/database/entity/eam/User.h>
#include <euclid/database/entity/ekm/Certificate.h>

namespace Euclid::EAG {

    using Database::Entity::EAG::Route;
    using Database::Entity::EAG::RouteAuthentication;
    using Database::Entity::EAG::RouteAuthenticationFromString;
    using Database::Entity::EAG::RouteAuthenticationToString;
    using Database::Entity::EAG::RouteType;
    using Database::Entity::EAG::RouteTypeFromString;
    using Database::Entity::EAG::RouteTypeToString;

    namespace {

        constexpr auto kServiceTimer = "eag-service-time";
        constexpr auto kServiceCounter = "eag-service-count";

        struct AuthResult {
            std::optional<Database::Entity::EAM::User> user;
            bool tokenExpired{false};
            std::string denialReason;
        };

        std::string stringField(const boost::json::object &obj, const std::string &key, const std::string &fallback = "") {
            const auto *value = obj.if_contains(key);
            return value && value->is_string() ? std::string(value->as_string()) : fallback;
        }

        // The same, for the fields that are sizes in bytes. Separate because "long" is 32 bits on
        // Windows, and an upload route exists to carry deliveries measured in gigabytes - read
        // through the one above, a 12GB limit arrived as whatever its low 32 bits said.
        std::int64_t int64Field(const boost::json::object &obj, const std::string &key, const std::int64_t fallback = 0) {
            const auto *value = obj.if_contains(key);
            return value && value->is_int64() ? value->as_int64() : fallback;
        }

        // Bytes per part an upload route streams to ESM, and the size under which a body is stored
        // with one put-object instead. The same 5 MB the CLI's upload-file uses by default, for the
        // same reason: small enough that a failed part is cheap to lose, large enough that a big
        // object is not thousands of round trips.
        constexpr std::int64_t kDefaultPartSize = 5LL * 1024 * 1024;

        // The longest a route may give its backend, in seconds. A request held open longer than an
        // hour is a job, not a request: it ties up a connection to the caller and one to the
        // instance for all of it, and is better started asynchronously and polled for.
        constexpr std::int64_t kMaxRouteTimeout = 3600;

        // A route's "timeout": nothing when it is not named, or an error when it is named as
        // something other than a whole number of seconds within range. Refused rather than
        // clamped: "timeout": "300" ignored, or 7200 quietly made 3600, would be a route cut off
        // sooner than its author was told.
        std::optional<long> timeoutField(const boost::json::object &obj, std::string &error) {
            const auto *value = obj.if_contains("timeout");
            if (!value) return std::nullopt;
            if (!value->is_int64() || value->as_int64() < 0 || value->as_int64() > kMaxRouteTimeout) {
                error = "timeout must be a whole number of seconds from 0 to " + std::to_string(kMaxRouteTimeout)
                        + ", 0 being the gateway's default";
                return std::nullopt;
            }
            return static_cast<long>(value->as_int64());
        }

        // The euclid modules a route may name. Kept as a list so a typo is refused at configuration
        // time: a route naming "emm " or "eeam" would otherwise be accepted, published, and answer
        // 404 from the gateway forever with nothing saying why.
        const std::set<std::string> kModuleTargets{"eam", "esm", "eqs", "ens", "emm", "emo", "ekm", "ess", "ets", "eap", "ees", "eag"};

        // The methods a route may name. A typo here is a route that quietly answers for nothing,
        // or - worse, on an update - one that stops answering for what it used to.
        const std::set<std::string> kKnownMethods{"GET", "HEAD", "POST", "PUT", "PATCH", "DELETE", "OPTIONS"};

        // Reads and normalises the method list. Upper-cased because HTTP methods are
        // case-sensitive on the wire and always upper case there, while "get" is what somebody
        // types. Returns nothing if a name is not a method, so a typo is refused rather than
        // stored.
        std::optional<std::vector<std::string> > readMethods(const boost::json::object &obj, std::string &unknown) {

            std::vector<std::string> methods;
            const auto *value = obj.if_contains("methods");
            if (!value || !value->is_array()) return methods;

            for (const auto &entry: value->as_array()) {
                if (!entry.is_string()) {
                    unknown = boost::json::serialize(entry);
                    return std::nullopt;
                }
                auto method = std::string(entry.as_string());
                std::ranges::transform(method, method.begin(), [](const unsigned char c) { return static_cast<char>(std::toupper(c)); });

                if (!kKnownMethods.contains(method)) {
                    unknown = method;
                    return std::nullopt;
                }
                if (std::ranges::find(methods, method) == methods.end()) methods.push_back(method);
            }
            return methods;
        }

        // A route's "allowedSources": nothing when it is not named, the list checked and in
        // canonical form when it is, or an error. An entry that is not a network is refused rather
        // than dropped - an allow-list that quietly lost the one entry its author cared about
        // would lock them out, or, if it was the only entry, open the route to everybody.
        std::optional<std::vector<std::string> > sourcesField(const boost::json::object &obj, std::string &error,
                                                              const std::string &key = "allowedSources") {
            const auto *value = obj.if_contains(key);
            if (!value) return std::nullopt;
            if (!value->is_array()) {
                error = key + " must be a list of IP addresses or CIDR networks";
                return std::nullopt;
            }
            std::vector<std::string> given;
            for (const auto &entry: value->as_array()) {
                if (!entry.is_string()) {
                    error = key + ": not an IP address or network: " + boost::json::serialize(entry);
                    return std::nullopt;
                }
                given.emplace_back(entry.as_string());
            }
            std::string invalid;
            auto canonical = Database::Entity::EAG::NormaliseSourceRanges(given, invalid);
            if (!canonical.has_value()) {
                error = key + ": " + invalid;
                return std::nullopt;
            }
            return canonical;
        }

        // Whether another route already answers for this path *and* one of these methods.
        //
        // Two routes may share a path as long as their methods do not overlap - that is what lets
        // reads and writes of one resource go to different applications. What cannot be allowed is
        // an overlap, where the winner would be decided by whichever the sort happened to put
        // first: the caller would reach one application today and possibly the other tomorrow.
        // An empty method list means every method, so it overlaps with everything.
        std::optional<std::string> pathTaken(const std::string &path, const std::vector<std::string> &methods,
                                             const std::string &nameSpace, const std::string &routeId) {
            // Every route in the installation, not just the caller's: a routeId belongs to an
            // account and a namespace, but a *path* is claimed from whoever asks for it next. A
            // listener is bound to a namespace and knows nothing about accounts, so two accounts
            // publishing the same path in one namespace would leave the gateway picking between
            // them by sort order - which is exactly what this refuses.
            for (const auto &route: Database::RepositoryFactory::instance().eagRepository()->listAllRoutes(path)) {
                if (route.path != path || route.routeId == routeId) continue;

                // Scoped to the namespace, because a listener only ever sees its own: development
                // and integration can both publish "/api/produktmeldungen" on their own ports
                // without either being ambiguous. Only routes naming no namespace clash with
                // everything, since a listener carries those too whatever it is bound to.
                if (!nameSpace.empty() && !route.nameSpace.empty() && route.nameSpace != nameSpace) continue;
                if (route.methods.empty() || methods.empty()) return route.routeId;

                for (const auto &method: methods) {
                    if (std::ranges::find(route.methods, method) != route.methods.end()) return route.routeId;
                }
            }
            return std::nullopt;
        }

        // A listener's string-valued property: empty when it is absent, and nothing at all when it
        // is present but is not a string. The two have to be told apart - "protocol" left out is a
        // listener that speaks HTTP, while "protocol": 443 is a mistake, and treating the mistake
        // as the default would publish in clear text a port whose author was clearly thinking
        // about TLS.
        std::optional<std::string> stringProperty(const std::map<std::string, Core::ConfigValue> &properties, const std::string &key) {
            const auto it = properties.find(key);
            if (it == properties.end()) return std::string{};
            if (const auto *value = std::get_if<std::string>(&it->second)) return *value;
            return std::nullopt;
        }

        // A listener's number-valued property, or nothing when it is absent or is not a number.
        std::optional<long> numberProperty(const std::map<std::string, Core::ConfigValue> &properties, const std::string &key) {
            const auto it = properties.find(key);
            if (it == properties.end()) return std::nullopt;
            if (const auto *value = std::get_if<long>(&it->second)) return *value;
            return std::nullopt;
        }

        boost::json::object toJson(const Route &route) {
            return {
                    {"routeId", route.routeId},
                    {"ern", route.ern},
                    {"accountId", route.accountId},
                    {"region", route.region},
                    {"namespace", route.nameSpace},
                    {"path", route.path},
                    {"type", RouteTypeToString(route.type)},
                    {"upload", boost::json::object{
                                       {"bucket", route.upload.bucket},
                                       {"keyPrefix", route.upload.keyPrefix},
                                       {"maxBytes", route.upload.maxBytes},
                                       {"partSize", route.upload.partSize},
                                       {"contentTypes", boost::json::array(route.upload.contentTypes.begin(),
                                                                          route.upload.contentTypes.end())}}},
                    {"applicationId", route.applicationId},
                    {"moduleTarget", route.moduleTarget},
                    {"moduleAction", route.moduleAction},
                    {"methods", boost::json::array(route.methods.begin(), route.methods.end())},
                    {"allowedSources", boost::json::array(route.allowedSources.begin(), route.allowedSources.end())},
                    {"authentication", RouteAuthenticationToString(route.authentication)},
                    {"timeout", route.timeout},
                    {"active", route.active},
                    {"created", Core::DateTimeUtils::ToISO8601(route.created)},
                    {"modified", Core::DateTimeUtils::ToISO8601(route.modified)}};
        }

    }// namespace

    static AuthResult authenticate(const request<string_body> &req) {
        const auto auth = EagServer::Authenticate(req);
        if (!auth.subject.has_value()) {
            return {.user = std::nullopt, .tokenExpired = auth.tokenExpired, .denialReason = auth.denialReason};
        }
        return {.user = Database::InWorkingAccount(Database::RepositoryFactory::instance().eamRepository()->findUserByUserId(*auth.subject), req)};
    }

    static response<string_body> unauthorized(const request<string_body> &req, const AuthResult &auth) {
        return EagServer::Unauthorized(req, {.subject = std::nullopt, .tokenExpired = auth.tokenExpired, .denialReason = auth.denialReason});
    }

    // Every action here decides what the gateway exposes to the outside world, and on what terms -
    // which path reaches which application, and whether a caller needs a credential at all. That
    // is administrator work.
    static std::optional<response<string_body> > requireAdmin(const request<string_body> &req, AuthResult &auth) {
        auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);
        if (!Database::IsEamAdmin(*Database::RepositoryFactory::instance().eamRepository(), auth.user->userId)) {
            return EagServer::ErrorResponse(req, status::forbidden, "Administrator privileges required");
        }
        return std::nullopt;
    }

    // ── Action handlers ──────────────────────────────────────────────────────

    static response<string_body> handleCreateRoute(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "create-route");

        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        boost::json::value jv;
        if (const auto err = EagServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EagServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");
        const auto &obj = jv.as_object();

        const auto routeId = stringField(obj, "routeId");
        const auto path = stringField(obj, "path");
        const auto applicationId = stringField(obj, "applicationId");
        const auto moduleTarget = stringField(obj, "moduleTarget");
        const auto moduleAction = stringField(obj, "moduleAction");
        if (routeId.empty()) return EagServer::ErrorResponse(req, status::bad_request, "routeId is required");

        const auto type = RouteTypeFromString(stringField(obj, "type", "PROXY"));
        if (!type.has_value()) {
            return EagServer::ErrorResponse(req, status::bad_request, R"(type must be "PROXY" or "UPLOAD")");
        }

        const auto bucket = stringField(obj, "bucket");
        if (*type == RouteType::UPLOAD) {
            // An upload route is the endpoint rather than a way to one, so naming a backend is not
            // a harmless extra - it says the author expected the request to be forwarded, and it
            // will not be.
            if (!applicationId.empty() || !moduleTarget.empty()) {
                return EagServer::ErrorResponse(req, status::bad_request,
                                                "An upload route names a bucket, not an application or a euclid module");
            }
            if (bucket.empty()) {
                return EagServer::ErrorResponse(req, status::bad_request, "bucket is required for an upload route");
            }
        } else {
            // One or the other, never both and never neither: a route goes to an application euclid
            // runs, or to euclid itself, and those are reached in entirely different ways.
            if (applicationId.empty() == moduleTarget.empty()) {
                return EagServer::ErrorResponse(req, status::bad_request,
                                                "Name either an application or a euclid module, not both and not neither");
            }
            if (!bucket.empty()) {
                return EagServer::ErrorResponse(req, status::bad_request, "bucket is only meaningful on an upload route");
            }
            if (!moduleTarget.empty()) {
                if (!kModuleTargets.contains(moduleTarget)) {
                    return EagServer::ErrorResponse(req, status::bad_request, "Not a euclid module: " + moduleTarget);
                }
                // Without an action the gateway has nothing to dispatch on and would answer 400 for
                // every request the route ever carries.
                if (moduleAction.empty()) {
                    return EagServer::ErrorResponse(req, status::bad_request, "moduleAction is required when a module is named");
                }
            }
        }

        // A path that does not start with "/" would never match anything, since what is compared
        // against it is a request target - refused here rather than becoming a route that is
        // configured, listed, and silently dead.
        if (path.empty() || !path.starts_with('/')) {
            return EagServer::ErrorResponse(req, status::bad_request, "path is required and must start with '/'");
        }

        std::string unknownMethod;
        const auto methods = readMethods(obj, unknownMethod);
        if (!methods.has_value()) {
            return EagServer::ErrorResponse(req, status::bad_request, "Not an HTTP method: " + unknownMethod);
        }

        // The namespace the route publishes in, which is not always the caller's own - a route may
        // be created for another namespace by naming it. Read before the existence check, because
        // it is part of what identifies the route.
        const auto nameSpace = stringField(obj, "namespace", std::string(req["x-euclid-namespace"]));

        const auto repository = Database::RepositoryFactory::instance().eagRepository();
        if (repository->routeExists(auth.user->accountId, nameSpace, routeId)) {
            return EagServer::ErrorResponse(req, status::conflict, "Route exists already, routeId: " + routeId);
        }
        if (const auto taken = pathTaken(path, *methods, nameSpace, routeId)) {
            return EagServer::ErrorResponse(req, status::conflict, "Path and method are already routed by routeId: " + *taken);
        }

        // The application has to exist. A route to nothing answers 503 for every request, which
        // looks like an application that is down rather than one that was never deployed.
        //
        // In the route's own account and namespace: that is where the gateway will look for the
        // application's instances, so an application of that name anywhere else is not the one
        // this route would reach.
        if (!applicationId.empty()
            && !Database::RepositoryFactory::instance().eapRepository()->findApplicationByApplicationId(auth.user->accountId, nameSpace, applicationId).has_value()) {
            return EagServer::ErrorResponse(req, status::not_found, "Application not found, applicationId: " + applicationId);
        }

        // Same argument as the application check above: a route to a bucket that is not there
        // accepts a whole upload before discovering it has nowhere to put it, and the caller has
        // by then spent however long it takes to send one.
        if (!bucket.empty()
            && !Database::RepositoryFactory::instance().esmRepository()->findBucketByErn(bucket).has_value()) {
            return EagServer::ErrorResponse(req, status::not_found, "Bucket not found, ern: " + bucket);
        }

        Route route;
        route.routeId = routeId;
        route.path = path;
        route.type = *type;
        route.applicationId = applicationId;
        route.moduleTarget = moduleTarget;
        route.moduleAction = moduleAction;
        route.methods = *methods;
        route.accountId = auth.user->accountId;

        if (*type == RouteType::UPLOAD) {
            route.upload.bucket = bucket;
            route.upload.keyPrefix = stringField(obj, "keyPrefix");
            route.upload.maxBytes = int64Field(obj, "maxBytes");
            route.upload.partSize = int64Field(obj, "partSize", kDefaultPartSize);
            if (const auto *contentTypes = obj.if_contains("contentTypes"); contentTypes && contentTypes->is_array()) {
                for (const auto &contentType: contentTypes->as_array()) {
                    if (contentType.is_string()) route.upload.contentTypes.emplace_back(contentType.as_string());
                }
            }
            if (route.upload.partSize <= 0) {
                return EagServer::ErrorResponse(req, status::bad_request, "partSize must be greater than zero");
            }
            if (route.upload.maxBytes < 0) {
                return EagServer::ErrorResponse(req, status::bad_request, "maxBytes cannot be negative");
            }
        }

        // The scope requests carried by this route act in, which the gateway puts on each one
        // before it goes anywhere. Defaulted to whoever is creating the route, because that is
        // almost always what is meant, and nameable because it is not always: a route published
        // for one namespace should not act in another just because an administrator of the first
        // happened to configure it.
        route.region = stringField(obj, "region", auth.user->region);
        route.nameSpace = nameSpace;
        route.ern = Core::createErn("eag", route.accountId, route.nameSpace, "route:" + routeId);
        const auto authentication = RouteAuthenticationFromString(stringField(obj, "authentication", "NONE"));
        if (!authentication.has_value()) {
            return EagServer::ErrorResponse(req, status::bad_request, R"(authentication must be "NONE" or "EUCLID")");
        }
        route.authentication = *authentication;

        // An upload route with no authentication is a public write endpoint into somebody's
        // bucket, which is not a thing to be able to configure by leaving a field out. Refused
        // rather than defaulted, so the author says which credential they meant.
        if (route.type == RouteType::UPLOAD && route.authentication == RouteAuthentication::NONE) {
            return EagServer::ErrorResponse(req, status::bad_request,
                                            R"(An upload route must set authentication to "EUCLID" or "BASIC")");
        }

        std::string timeoutError;
        const auto timeout = timeoutField(obj, timeoutError);
        if (!timeoutError.empty()) return EagServer::ErrorResponse(req, status::bad_request, timeoutError);
        route.timeout = timeout.value_or(0);

        std::string sourcesError;
        const auto sources = sourcesField(obj, sourcesError);
        if (!sourcesError.empty()) return EagServer::ErrorResponse(req, status::bad_request, sourcesError);
        route.allowedSources = sources.value_or(std::vector<std::string>{});

        if (const auto *active = obj.if_contains("active"); active && active->is_bool()) route.active = active->as_bool();

        // A route that was not stored must not come back looking as though it was - the caller
        // would go away believing the path is published, and only find out when nothing serves it.
        const auto saved = repository->upsertRoute(route);
        if (!saved.has_value()) {
            return EagServer::ErrorResponse(req, status::internal_server_error, "Route could not be stored, routeId: " + routeId);
        }
        log_info << "EAG route created, routeId: " << routeId << ", path: " << path << ", application: " << applicationId;

        return EagServer::JsonResponse(req, status::ok, boost::json::serialize(toJson(*saved)));
    }

    // Applies the fields a request names onto a route and checks the result as a whole. Shared by
    // update-route, which applies them to the stored route, and copy-route, which applies them to a
    // copy of one - so a copy is held to exactly the rules an update is, and the two cannot drift.
    //
    // routeId is the identity the result will be stored under, which the collision check leaves
    // out: the route's own path is not a collision with itself.
    static std::optional<response<string_body> > applyRouteChanges(const request<string_body> &req, const boost::json::object &obj,
                                                                    Route &route, const std::string &routeId) {

        // Only what was named: an absent field leaves the route as it is. The collision check
        // further down runs on the path and methods the route ends up with, since changing only
        // the methods can collide just as easily as changing the path.
        if (obj.contains("methods")) {
            std::string unknownMethod;
            const auto methods = readMethods(obj, unknownMethod);
            if (!methods.has_value()) {
                return EagServer::ErrorResponse(req, status::bad_request, "Not an HTTP method: " + unknownMethod);
            }
            route.methods = *methods;
        }
        if (obj.contains("path")) {
            const auto path = stringField(obj, "path");
            if (path.empty() || !path.starts_with('/')) {
                return EagServer::ErrorResponse(req, status::bad_request, "path must start with '/'");
            }
            route.path = path;
        }
        if (obj.contains("applicationId")) {
            const auto applicationId = stringField(obj, "applicationId");
            // Moving a route to an application means it is no longer a module route, and the
            // other way round - leaving both set would make which one wins depend on the proxy.
            route.applicationId = applicationId;
            route.moduleTarget.clear();
            route.moduleAction.clear();
        }
        if (obj.contains("moduleTarget")) {
            const auto moduleTarget = stringField(obj, "moduleTarget");
            if (!kModuleTargets.contains(moduleTarget)) {
                return EagServer::ErrorResponse(req, status::bad_request, "Not a euclid module: " + moduleTarget);
            }
            route.moduleTarget = moduleTarget;
            route.applicationId.clear();
        }
        if (obj.contains("moduleAction")) route.moduleAction = stringField(obj, "moduleAction");

        if (!route.moduleTarget.empty() && route.moduleAction.empty()) {
            return EagServer::ErrorResponse(req, status::bad_request, "moduleAction is required when a module is named");
        }
        if (obj.contains("region")) route.region = stringField(obj, "region");
        if (obj.contains("namespace")) route.nameSpace = stringField(obj, "namespace");

        // Both against the route as it now is. The collision check used to run before a namespace
        // change was applied, so a route moved into a namespace where its path was taken passed
        // it; and the application has to exist where the gateway will look for it, which a
        // namespace change moves just as surely as naming another application does.
        if (const auto taken = pathTaken(route.path, route.methods, route.nameSpace, routeId)) {
            return EagServer::ErrorResponse(req, status::conflict, "Path and method are already routed by routeId: " + *taken);
        }
        if ((obj.contains("applicationId") || obj.contains("namespace")) && !route.applicationId.empty()
            && !Database::RepositoryFactory::instance().eapRepository()->findApplicationByApplicationId(route.accountId, route.nameSpace, route.applicationId).has_value()) {
            return EagServer::ErrorResponse(req, status::not_found, "Application not found in namespace '" + route.nameSpace + "', applicationId: " + route.applicationId);
        }
        if (obj.contains("allowedSources")) {
            // The whole list, as with methods: an empty one opens the route to every address again.
            std::string sourcesError;
            const auto sources = sourcesField(obj, sourcesError);
            if (!sourcesError.empty()) return EagServer::ErrorResponse(req, status::bad_request, sourcesError);
            route.allowedSources = *sources;
        }
        if (obj.contains("authentication")) {
            // Refused rather than defaulted: somebody asking for EUCLID and silently getting NONE
            // would be handed a public route they believe is protected.
            const auto authentication = RouteAuthenticationFromString(stringField(obj, "authentication"));
            if (!authentication.has_value()) {
                return EagServer::ErrorResponse(req, status::bad_request, R"(authentication must be "NONE" or "EUCLID")");
            }
            route.authentication = *authentication;
        }
        if (obj.contains("type")) {
            const auto type = RouteTypeFromString(stringField(obj, "type"));
            if (!type.has_value()) {
                return EagServer::ErrorResponse(req, status::bad_request, R"(type must be "PROXY" or "UPLOAD")");
            }
            route.type = *type;
        }
        if (obj.contains("bucket")) {
            const auto bucket = stringField(obj, "bucket");
            if (!bucket.empty() && !Database::RepositoryFactory::instance().esmRepository()->findBucketByErn(bucket).has_value()) {
                return EagServer::ErrorResponse(req, status::not_found, "Bucket not found, ern: " + bucket);
            }
            route.upload.bucket = bucket;
        }
        if (obj.contains("keyPrefix")) route.upload.keyPrefix = stringField(obj, "keyPrefix");
        if (obj.contains("maxBytes")) route.upload.maxBytes = int64Field(obj, "maxBytes");
        if (obj.contains("partSize")) route.upload.partSize = int64Field(obj, "partSize", kDefaultPartSize);
        if (const auto *contentTypes = obj.if_contains("contentTypes"); contentTypes && contentTypes->is_array()) {
            route.upload.contentTypes.clear();
            for (const auto &contentType: contentTypes->as_array()) {
                if (contentType.is_string()) route.upload.contentTypes.emplace_back(contentType.as_string());
            }
        }

        // Checked after everything has been applied rather than beside each field, because what
        // makes a route coherent is the combination: naming a bucket and naming an application are
        // each fine on their own and contradictory together, and an update that changes one of
        // them has to be judged against the route it produces, not the one it started from.
        if (route.type == RouteType::UPLOAD) {
            if (!route.applicationId.empty() || !route.moduleTarget.empty()) {
                return EagServer::ErrorResponse(req, status::bad_request,
                                                "An upload route names a bucket, not an application or a euclid module");
            }
            if (route.upload.bucket.empty()) {
                return EagServer::ErrorResponse(req, status::bad_request, "bucket is required for an upload route");
            }
            if (route.authentication == RouteAuthentication::NONE) {
                return EagServer::ErrorResponse(req, status::bad_request,
                                                R"(An upload route must set authentication to "EUCLID" or "BASIC")");
            }
            if (route.upload.partSize <= 0) route.upload.partSize = kDefaultPartSize;
            if (route.upload.maxBytes < 0) {
                return EagServer::ErrorResponse(req, status::bad_request, "maxBytes cannot be negative");
            }
        } else if (route.applicationId.empty() && route.moduleTarget.empty()) {
            return EagServer::ErrorResponse(req, status::bad_request,
                                            "Name either an application or a euclid module, not both and not neither");
        }

        std::string timeoutError;
        if (const auto timeout = timeoutField(obj, timeoutError)) route.timeout = *timeout;
        if (!timeoutError.empty()) return EagServer::ErrorResponse(req, status::bad_request, timeoutError);

        if (const auto *active = obj.if_contains("active"); active && active->is_bool()) route.active = active->as_bool();

        return std::nullopt;
    }

    static response<string_body> handleUpdateRoute(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "update-route");

        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        boost::json::value jv;
        if (const auto err = EagServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EagServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");
        const auto &obj = jv.as_object();

        const auto routeId = stringField(obj, "routeId");
        if (routeId.empty()) return EagServer::ErrorResponse(req, status::bad_request, "routeId is required");

        const auto repository = Database::RepositoryFactory::instance().eagRepository();
        auto route = repository->findRouteByRouteId(auth.user->accountId, std::string(req["x-euclid-namespace"]), routeId);
        if (!route.has_value()) {
            return EagServer::ErrorResponse(req, status::not_found, "Route not found, routeId: " + routeId);
        }

        if (auto refused = applyRouteChanges(req, obj, *route, routeId)) return std::move(*refused);

        const auto saved = repository->upsertRoute(*route);
        if (!saved.has_value()) {
            return EagServer::ErrorResponse(req, status::internal_server_error, "Route could not be stored, routeId: " + routeId);
        }
        log_info << "EAG route updated, routeId: " << routeId;

        return EagServer::JsonResponse(req, status::ok, boost::json::serialize(toJson(*saved)));
    }

    // A new route made from an existing one: everything the source has, the fields the request
    // names changed exactly as update-route would change them, stored under its own routeId. For a
    // route that differs from another in one or two settings - the same path for another
    // namespace, another method on the same backend, a second application on a neighbouring path -
    // without restating the fifteen that are the same, and without the copy mistyping one of them.
    static response<string_body> handleCopyRoute(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "copy-route");

        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        boost::json::value jv;
        if (const auto err = EagServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EagServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");
        const auto &obj = jv.as_object();

        const auto sourceId = stringField(obj, "routeId");
        if (sourceId.empty()) return EagServer::ErrorResponse(req, status::bad_request, "routeId, the route to copy, is required");

        const auto repository = Database::RepositoryFactory::instance().eagRepository();
        const auto source = repository->findRouteByRouteId(auth.user->accountId, std::string(req["x-euclid-namespace"]), sourceId);
        if (!source.has_value()) {
            return EagServer::ErrorResponse(req, status::not_found, "Route not found, routeId: " + sourceId);
        }

        // The source's own name unless another is given: a route copied into another namespace
        // usually keeps it, and a routeId is only unique within a namespace.
        const auto newRouteId = stringField(obj, "newRouteId", sourceId);

        Route copy = *source;
        copy.oid.clear();
        copy.routeId = newRouteId;
        // Not the source's: upsertRoute stamps both when created is unset.
        copy.created = {};
        copy.modified = {};

        if (auto refused = applyRouteChanges(req, obj, copy, newRouteId)) return std::move(*refused);

        // After the changes, because a namespace given in them is part of the copy's identity.
        if (repository->routeExists(copy.accountId, copy.nameSpace, newRouteId)) {
            return EagServer::ErrorResponse(req, status::conflict,
                                            newRouteId == sourceId && copy.nameSpace == source->nameSpace
                                                    ? "A copy needs a newRouteId, or a namespace other than the source's"
                                                    : "Route exists already, routeId: " + newRouteId + ", namespace: " + copy.nameSpace);
        }
        copy.ern = Core::createErn("eag", copy.accountId, copy.nameSpace, "route:" + newRouteId);

        const auto saved = repository->upsertRoute(copy);
        if (!saved.has_value()) {
            return EagServer::ErrorResponse(req, status::internal_server_error, "Route could not be stored, routeId: " + newRouteId);
        }
        log_info << "EAG route copied, from: " << sourceId << ", to: " << newRouteId << ", namespace: " << copy.nameSpace << ", path: " << copy.path;

        return EagServer::JsonResponse(req, status::ok, boost::json::serialize(toJson(*saved)));
    }

    // Gives a route another name. Everything else about it - path, backend, authentication, state,
    // and the namespace it lives in - stays exactly as it is, and so does what the gateway serves:
    // the change is one write to one document, so its next refresh sees the route under the new name
    // and never sees it twice or not at all. The ERN moves with the name, since it is made from it.
    static response<string_body> handleRenameRoute(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "rename-route");

        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        boost::json::value jv;
        if (const auto err = EagServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EagServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");
        const auto &obj = jv.as_object();

        const auto routeId = stringField(obj, "routeId");
        const auto newRouteId = stringField(obj, "newRouteId");
        if (routeId.empty()) return EagServer::ErrorResponse(req, status::bad_request, "routeId, the route to rename, is required");
        if (newRouteId.empty()) return EagServer::ErrorResponse(req, status::bad_request, "newRouteId is required");
        if (newRouteId == routeId) return EagServer::ErrorResponse(req, status::bad_request, "newRouteId is the route's current name");

        const auto nameSpace = std::string(req["x-euclid-namespace"]);
        const auto repository = Database::RepositoryFactory::instance().eagRepository();
        const auto route = repository->findRouteByRouteId(auth.user->accountId, nameSpace, routeId);
        if (!route.has_value()) {
            return EagServer::ErrorResponse(req, status::not_found, "Route not found, routeId: " + routeId);
        }
        if (repository->routeExists(route->accountId, route->nameSpace, newRouteId)) {
            return EagServer::ErrorResponse(req, status::conflict, "Route exists already, routeId: " + newRouteId);
        }

        // A route an application's euclid/ folder declares is named there, and EAP finds it by that
        // name and remembers it by its ERN. Renamed here, the next apply would not find it and would
        // create the old one again beside it - refused for its path, at that - and the ERN EAP holds
        // would point at nothing. So it is renamed where it is declared, not here.
        for (const auto &application: Database::RepositoryFactory::instance().eapRepository()->listAllApplications("")) {
            if (std::ranges::find(application.infrastructure, route->ern) != application.infrastructure.end()) {
                return EagServer::ErrorResponse(req, status::conflict,
                                                "Route " + routeId + " is declared by application " + application.applicationId +
                                                        "'s euclid/ folder; rename it there and apply the application");
            }
        }

        const auto newErn = Core::createErn("eag", route->accountId, route->nameSpace, "route:" + newRouteId);
        std::optional<Route> renamed;
        try {
            renamed = repository->renameRoute(route->accountId, route->nameSpace, routeId, newRouteId, newErn);
        } catch (const std::exception &e) {
            // The unique index, when another rename or a create took the name in the meantime.
            log_warning << "EAG rename refused by the store, routeId: " << routeId << ", newRouteId: " << newRouteId << ", error: " << e.what();
            return EagServer::ErrorResponse(req, status::conflict, "Route exists already, routeId: " + newRouteId);
        }
        if (!renamed.has_value()) {
            // Deleted between the lookup and the write.
            return EagServer::ErrorResponse(req, status::not_found, "Route not found, routeId: " + routeId);
        }
        log_info << "EAG route renamed, from: " << routeId << ", to: " << newRouteId << ", namespace: " << renamed->nameSpace;

        return EagServer::JsonResponse(req, status::ok, boost::json::serialize(toJson(*renamed)));
    }

    static response<string_body> handleListRoutes(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "list-routes");

        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        boost::json::value jv;
        if (const auto err = EagServer::ParseJsonBody(req, jv)) return *err;

        std::string prefix, matchTypeName;
        if (jv.is_object()) {
            prefix = stringField(jv.as_object(), "prefix");
            matchTypeName = stringField(jv.as_object(), "matchType");
        }
        Database::MatchType matchType{};
        if (const auto error = Database::ParseMatch(prefix, matchTypeName, matchType)) {
            return EagServer::ErrorResponse(req, status::bad_request, *error);
        }

        // The caller's own namespace, not the installation: every other action here resolves a
        // routeId in the namespace the request was made in.
        boost::json::array routes;
        for (const auto &route: Database::RepositoryFactory::instance().eagRepository()->listRoutes(
                     auth.user->accountId, std::string(req["x-euclid-namespace"]), prefix, matchType)) {
            routes.push_back(toJson(route));
        }

        return EagServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{{"routes", routes}}));
    }

    static response<string_body> handleGetRouteCount(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "get-route-count");

        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        boost::json::value jv;
        if (const auto err = EagServer::ParseJsonBody(req, jv)) return *err;

        // The filter list-routes takes, read the same way, so a count and the list it stands for
        // agree. A count rather than list-routes' length because list-routes is not paged: counting
        // that way would send every route back to learn one number.
        std::string prefix, matchTypeName;
        if (jv.is_object()) {
            prefix = stringField(jv.as_object(), "prefix");
            matchTypeName = stringField(jv.as_object(), "matchType");
        }
        Database::MatchType matchType{};
        if (const auto error = Database::ParseMatch(prefix, matchTypeName, matchType)) {
            return EagServer::ErrorResponse(req, status::bad_request, *error);
        }

        const auto count = Database::RepositoryFactory::instance().eagRepository()->countRoutes(
                auth.user->accountId, std::string(req["x-euclid-namespace"]), prefix, matchType);
        if (count < 0) {
            return EagServer::ErrorResponse(req, status::internal_server_error, "Routes could not be counted");
        }

        // The filter echoed back, because a bare number does not say what it counted.
        boost::json::object result;
        if (!prefix.empty()) {
            result["prefix"] = prefix;
            result["matchType"] = matchTypeName.empty() ? "prefix" : matchTypeName;
        }
        result["count"] = count;
        return EagServer::JsonResponse(req, status::ok, boost::json::serialize(result));
    }

    static response<string_body> handleGetRoute(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "get-route");

        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        boost::json::value jv;
        if (const auto err = EagServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EagServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");

        const auto routeId = stringField(jv.as_object(), "routeId");
        if (routeId.empty()) return EagServer::ErrorResponse(req, status::bad_request, "routeId is required");

        const auto route = Database::RepositoryFactory::instance().eagRepository()->findRouteByRouteId(
                auth.user->accountId, std::string(req["x-euclid-namespace"]), routeId);
        if (!route.has_value()) {
            return EagServer::ErrorResponse(req, status::not_found, "Route not found, routeId: " + routeId);
        }

        return EagServer::JsonResponse(req, status::ok, boost::json::serialize(toJson(*route)));
    }

    // What list-, add- and remove-allowed-source answer with.
    static boost::json::object sourcesJson(const Database::Entity::EAG::Route &route) {
        boost::json::array sources;
        for (const auto &source: route.allowedSources) sources.emplace_back(source);
        return {
                {"routeId", route.routeId},
                {"allowedSources", std::move(sources)},
                {"count", route.allowedSources.size()},
                {"restricted", !route.allowedSources.empty()},
        };
    }

    // One route's allowed sources alone, as {routeId, allowedSources, count}. An empty list is a
    // route open to every address - said in the answer as well, so nobody reads [] as "nobody".
    static response<string_body> handleListAllowedSources(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "list-allowed-sources");

        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        boost::json::value jv;
        if (const auto err = EagServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EagServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");

        const auto routeId = stringField(jv.as_object(), "routeId");
        if (routeId.empty()) return EagServer::ErrorResponse(req, status::bad_request, "routeId is required");

        const auto route = Database::RepositoryFactory::instance().eagRepository()->findRouteByRouteId(
                auth.user->accountId, std::string(req["x-euclid-namespace"]), routeId);
        if (!route.has_value()) {
            return EagServer::ErrorResponse(req, status::not_found, "Route not found, routeId: " + routeId);
        }

        return EagServer::JsonResponse(req, status::ok, boost::json::serialize(sourcesJson(*route)));
    }

    // The entries named in "sources", canonical, for add- and remove-allowed-source; a 400 when
    // there are none or one does not parse, so nothing is half-applied.
    static std::variant<std::vector<std::string>, response<string_body> > namedSources(const request<string_body> &req, const boost::json::object &obj) {
        std::string error;
        auto sources = sourcesField(obj, error, "sources");
        if (!error.empty()) return EagServer::ErrorResponse(req, status::bad_request, error);
        if (!sources.has_value() || sources->empty()) {
            return EagServer::ErrorResponse(req, status::bad_request, "sources is required: one or more IP addresses or CIDR networks");
        }
        return std::move(*sources);
    }

    // Adds entries to a route's allowed sources, leaving the ones there. An entry already listed is
    // no error - adding is "make sure it is in". Adding to an empty list closes the route to every
    // other address, which is said in the log; the caller asked for exactly that.
    static response<string_body> handleAddAllowedSource(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "add-allowed-source");

        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        boost::json::value jv;
        if (const auto err = EagServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EagServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");
        const auto &obj = jv.as_object();

        const auto routeId = stringField(obj, "routeId");
        if (routeId.empty()) return EagServer::ErrorResponse(req, status::bad_request, "routeId is required");
        auto named = namedSources(req, obj);
        if (auto *refused = std::get_if<response<string_body> >(&named)) return std::move(*refused);
        const auto &sources = std::get<std::vector<std::string> >(named);

        const auto repository = Database::RepositoryFactory::instance().eagRepository();
        auto route = repository->findRouteByRouteId(auth.user->accountId, std::string(req["x-euclid-namespace"]), routeId);
        if (!route.has_value()) return EagServer::ErrorResponse(req, status::not_found, "Route not found, routeId: " + routeId);

        const bool wasOpen = route->allowedSources.empty();
        boost::json::array added;
        for (const auto &source: sources) {
            if (std::ranges::contains(route->allowedSources, source)) continue;
            route->allowedSources.push_back(source);
            added.emplace_back(source);
        }

        if (!added.empty()) {
            if (!repository->upsertRoute(*route).has_value()) {
                return EagServer::ErrorResponse(req, status::internal_server_error, "Route could not be stored, routeId: " + routeId);
            }
            log_info << "EAG route allowed sources added, routeId: " << routeId << ", added: " << boost::json::serialize(added)
                     << (wasOpen ? " - the route no longer accepts requests from other addresses" : "");
        }

        auto body = sourcesJson(*route);
        body["added"] = std::move(added);
        return EagServer::JsonResponse(req, status::ok, boost::json::serialize(body));
    }

    // Removes entries from a route's allowed sources. All or nothing: an entry that is not listed
    // is a 404 naming it, and nothing is removed - a typo in a removal should not pass as done.
    // Removing the last entry opens the route to every address, so it has to be asked for with
    // "open": true; update-route --allowed-sources '' does the same on purpose.
    static response<string_body> handleRemoveAllowedSource(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "remove-allowed-source");

        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        boost::json::value jv;
        if (const auto err = EagServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EagServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");
        const auto &obj = jv.as_object();

        const auto routeId = stringField(obj, "routeId");
        if (routeId.empty()) return EagServer::ErrorResponse(req, status::bad_request, "routeId is required");
        auto named = namedSources(req, obj);
        if (auto *refused = std::get_if<response<string_body> >(&named)) return std::move(*refused);
        const auto &sources = std::get<std::vector<std::string> >(named);
        const auto *open = obj.if_contains("open");
        const bool mayOpen = open != nullptr && open->is_bool() && open->as_bool();

        const auto repository = Database::RepositoryFactory::instance().eagRepository();
        auto route = repository->findRouteByRouteId(auth.user->accountId, std::string(req["x-euclid-namespace"]), routeId);
        if (!route.has_value()) return EagServer::ErrorResponse(req, status::not_found, "Route not found, routeId: " + routeId);

        std::string missing;
        for (const auto &source: sources) {
            if (!std::ranges::contains(route->allowedSources, source)) missing += (missing.empty() ? "" : ", ") + source;
        }
        if (!missing.empty()) {
            return EagServer::ErrorResponse(req, status::not_found, "Not an allowed source of route " + routeId + ": " + missing);
        }

        std::erase_if(route->allowedSources, [&](const std::string &listed) { return std::ranges::contains(sources, listed); });
        if (route->allowedSources.empty() && !mayOpen) {
            return EagServer::ErrorResponse(req, status::conflict,
                                            "Removing the last allowed source would open route " + routeId
                                                    + " to every address; ask for that with open (--open), or keep one");
        }

        if (!repository->upsertRoute(*route).has_value()) {
            return EagServer::ErrorResponse(req, status::internal_server_error, "Route could not be stored, routeId: " + routeId);
        }
        boost::json::array removed;
        for (const auto &source: sources) removed.emplace_back(source);
        log_info << "EAG route allowed sources removed, routeId: " << routeId << ", removed: " << boost::json::serialize(removed)
                 << (route->allowedSources.empty() ? " - the route now accepts requests from every address" : "");

        auto body = sourcesJson(*route);
        body["removed"] = std::move(removed);
        return EagServer::JsonResponse(req, status::ok, boost::json::serialize(body));
    }

    static response<string_body> handleDeleteRoute(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "delete-route");

        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        boost::json::value jv;
        if (const auto err = EagServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EagServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");

        const auto routeId = stringField(jv.as_object(), "routeId");
        if (routeId.empty()) return EagServer::ErrorResponse(req, status::bad_request, "routeId is required");

        Database::RepositoryFactory::instance().eagRepository()->deleteRoute(
                auth.user->accountId, std::string(req["x-euclid-namespace"]), routeId);
        log_info << "EAG route deleted, routeId: " << routeId;

        return EagServer::JsonResponse(req, status::ok);
    }

    // ── Request dispatcher ───────────────────────────────────────────────────

    static response<string_body> dispatch(const request<string_body> &req) {

        const auto action = std::string(req["x-euclid-action"]);
        if (action.empty()) {
            return EagServer::ErrorResponse(req, status::bad_request, "Missing x-euclid-action header");
        }
        log_debug << "EAG action=" << action;

        if (action == "create-route") return handleCreateRoute(req);
        if (action == "update-route") return handleUpdateRoute(req);
        if (action == "copy-route") return handleCopyRoute(req);
        if (action == "rename-route") return handleRenameRoute(req);
        if (action == "list-routes") return handleListRoutes(req);
        if (action == "get-route") return handleGetRoute(req);
        if (action == "get-route-count") return handleGetRouteCount(req);
        if (action == "list-allowed-sources") return handleListAllowedSources(req);
        if (action == "add-allowed-source") return handleAddAllowedSource(req);
        if (action == "remove-allowed-source") return handleRemoveAllowedSource(req);
        if (action == "delete-route") return handleDeleteRoute(req);
        if (action == "get-metrics") return EagServer::MetricsResponse(req);

        return EagServer::ErrorResponse(req, status::not_found, "Action not implemented: " + action);
    }

    // ── Listeners ────────────────────────────────────────────────────────────

    response<string_body> EagServer::handleListListeners(const request<string_body> &req) const {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "list-listeners");

        // Qualified: unqualified "AuthResult" in a member of EagServer finds the base class's own
        // one first, which is a different type from the one the handlers here use.
        Euclid::EAG::AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        // Whether the ports are bound, rather than whether they were configured. A listener whose
        // port was taken, or whose certificate could not be loaded, is still listed - it is the
        // one somebody is looking for - but nothing it says is being served.
        const auto serving = _proxy != nullptr && _proxy->serving();

        const auto accountId = ListenerAccountId();
        const auto repository = Database::RepositoryFactory::instance().ekmRepository();
        const auto now = std::chrono::system_clock::now();

        boost::json::array entries;
        for (const auto &listener: _listeners) {

            const auto https = listener.protocol == Protocol::HTTPS;

            // The certificate the listener actually serves, not the one it named: naming none
            // means the conventional one for its namespace, and an empty field here would send
            // somebody looking for a certificate that is there under a name nothing told them.
            const auto certificateName = https ? ListenerCertificateName(listener.certificate, listener.nameSpace) : std::string();

            boost::json::object entry{
                    {"namespace", listener.nameSpace},
                    {"port", static_cast<long>(listener.port)},
                    {"protocol", ProtocolToString(listener.protocol)},
                    {"serving", serving},
                    {"certificate", certificateName},
                    // What the configuration wrote, so that "this listener names its certificate"
                    // and "this listener takes the conventional one" can be told apart.
                    {"certificateConfigured", listener.certificate},
                    {"certificateFound", false}};

            // Only for an HTTPS listener: a port speaking plain HTTP has no certificate to be
            // missing, and reporting one as absent would read as a fault rather than a setting.
            // A missing one for an HTTPS listener is worth reporting, though - it is what a port
            // that never came up looks like, since the certificate is generated when it starts.
            if (https && !accountId.empty()) {
                if (const auto certificate = repository->findCertificateByName(accountId, listener.nameSpace, certificateName)) {
                    entry["certificateFound"] = true;
                    entry["certificateErn"] = certificate->ern;
                    entry["certificateSubject"] = certificate->subject;
                    entry["certificateIssuer"] = certificate->issuer;
                    entry["certificateSerialNumber"] = certificate->serialNumber;
                    entry["certificateFingerprint"] = certificate->fingerprint;
                    entry["certificateSubjectAltNames"] = boost::json::array(certificate->subjectAltNames.begin(), certificate->subjectAltNames.end());
                    // Whether euclid minted this itself because the listener needed something to
                    // start with. Callers reject a self-signed certificate until they are given
                    // it, so which of the two this is decides whether the port actually works for
                    // anybody who has not been told about it.
                    entry["certificateGenerated"] = certificate->generated;
                    entry["certificateNotBefore"] = Core::DateTimeUtils::ToISO8601(certificate->notBefore);
                    entry["certificateNotAfter"] = Core::DateTimeUtils::ToISO8601(certificate->notAfter);
                    entry["certificateExpired"] = certificate->notAfter != std::chrono::system_clock::time_point{}
                                                  && certificate->notAfter < now;
                }
            }
            entries.push_back(entry);
        }

        const boost::json::object response{
                {"listeners", entries},
                {"total", static_cast<long>(entries.size())},
                {"serving", serving}};

        return EagServer::JsonResponse(req, status::ok, boost::json::serialize(response));
    }

    EagServer::EagServer(std::string socketPath, const int threads) : HttpActionServer("EAG", std::move(socketPath), threads) {

        const auto &configuration = Core::Configuration::instance();
        // One port per namespace, or one unscoped port. Keyed by namespace rather than given as a
        // list, so the namespace is the name of the thing rather than a field inside it, and so
        // the same reader euclid.modules already uses can read it:
        //
        //   "listeners": { "development": { "port": 8080 }, "integration": { "port": 8081 } }
        //
        // A production installation is usually its own euclid with one namespace and wants none of
        // this, which is why the bare "port" still works and means a listener that serves every
        // route whatever namespace it names.
        // Each listener also says what it speaks - "protocol": "http" or "https" - and, when it
        // speaks HTTPS, which certificate it serves. Both are optional: a listener that says
        // nothing is the plain HTTP one it was before either existed.
        std::vector<ProxyServer::Listener> listeners;
        bool listenersConfigured = false;
        if (constexpr auto listenerPath = "euclid.modules.eag.listeners"; configuration.has(listenerPath)) {
            try {
                for (const auto &[nameSpace, properties]: configuration.getObjects(listenerPath)) {
                    listenersConfigured = true;

                    const auto port = numberProperty(properties, "port");
                    if (!port.has_value()) {
                        log_error << "API gateway listener has no port, or one that is not a number, and is ignored, namespace: " << nameSpace;
                        continue;
                    }

                    // Ignored rather than defaulted to HTTP when it cannot be read: a typo that
                    // quietly published in clear text a port somebody believed was encrypted is
                    // the one mistake here that nobody would notice until it mattered.
                    const auto protocolName = stringProperty(properties, "protocol");
                    const auto protocol = protocolName.has_value() ? ProtocolFromString(*protocolName) : std::nullopt;
                    if (!protocol.has_value()) {
                        log_error << "API gateway listener has an unusable protocol and is ignored, namespace: " << nameSpace
                                  << ", protocol: " << protocolName.value_or("(not a string)");
                        continue;
                    }

                    const auto certificate = stringProperty(properties, "certificate");
                    if (!certificate.has_value()) {
                        log_error << "API gateway listener names a certificate that is not a string and is ignored, namespace: " << nameSpace;
                        continue;
                    }
                    listeners.emplace_back(static_cast<unsigned short>(*port), nameSpace, *protocol, *certificate);
                }
            } catch (const std::exception &e) {
                log_error << "Could not read the API gateway listeners, error: " << e.what();
                listenersConfigured = true;
            }
        }

        // The single unscoped listener an installation that configures none gets. Only when none
        // were configured at all - falling back to it after a listener was refused would answer
        // in clear text on a port that had asked for HTTPS.
        if (listeners.empty() && !listenersConfigured) {
            const auto protocolName = configuration.getOr<std::string>("euclid.modules.eag.protocol", "http");
            if (const auto protocol = ProtocolFromString(protocolName); protocol.has_value()) {
                listeners.emplace_back(static_cast<unsigned short>(configuration.getOr<long>("euclid.modules.eag.port", 8080)),
                                       std::string(), *protocol,
                                       configuration.getOr<std::string>("euclid.modules.eag.certificate", ""));
            } else {
                log_error << "Unknown API gateway protocol, no listener started, protocol: " << protocolName;
            }
        }
        // Kept whatever happens next, so that "list-listeners" can report a port that was
        // configured but could not be bound - which is the one somebody is looking for.
        _listeners = listeners;

        if (listeners.empty()) {
            log_error << "The API gateway has no usable listener and will serve nothing; its routes can still be managed";
            return;
        }
        const auto proxyThreads = static_cast<int>(configuration.getOr<long>("euclid.modules.eag.proxy-threads", 8));
        const auto refreshSeconds = configuration.getOr<long>("euclid.modules.eag.refresh-seconds", 5);

        // How long a verified Basic credential stays verified. Zero hashes the password on every
        // request, which is correct and costs tens of milliseconds of CPU each time.
        const auto basicAuthCacheSeconds = configuration.getOr<long>("euclid.modules.eag.basic-auth-cache-seconds", 60);

        // Where a route naming a euclid module is sent. The same listener the CLI and every SDK
        // already talk to, so nothing new has to be exposed for this - the API gateway simply
        // becomes a second way in to it, on a path of the operator's choosing.
        const auto euclidGatewayPort = static_cast<unsigned short>(configuration.getOr<long>("euclid.gateway.http.port", 5566));

        // The gateway speaks TLS by default, so a module route has to as well - plain HTTP to it
        // is answered with a dropped connection and nothing that says why. Its own certificate is
        // the trust anchor, since a fresh installation's is self-signed.
        const auto euclidGatewayTls = configuration.getOr<bool>("euclid.gateway.tls.enabled", false);
        const auto euclidGatewayCert = configuration.getOr<std::string>("euclid.gateway.tls.cert-file", "");

        try {
            _proxy = std::make_unique<ProxyServer>(listeners, proxyThreads, refreshSeconds, basicAuthCacheSeconds,
                                                   euclidGatewayPort, euclidGatewayTls, euclidGatewayCert);
            _proxy->start();
        } catch (const std::exception &e) {
            // The module still runs: its socket answers, the route table can be managed, and the
            // reason the port is not there is in the log. Throwing would leave the manager
            // restarting a process that says nothing about why it keeps dying.
            std::string ports;
            for (const auto &listener: listeners) {
                if (!ports.empty()) ports += ", ";
                ports += std::to_string(listener.port);
            }
            log_error << "API gateway could not listen on " << ports << ", error: " << e.what();
        }
    }

    EagServer::~EagServer() {
        if (_proxy) _proxy->stop();
    }

    response<string_body> EagServer::DispatchAction(const request<string_body> &req) {
        // Taken before the free dispatcher, because this is the one action that answers out of
        // this instance's own configuration rather than out of the route table.
        if (std::string(req["x-euclid-action"]) == "list-listeners") return handleListListeners(req);
        return dispatch(req);
    }

}// namespace Euclid::EAG
