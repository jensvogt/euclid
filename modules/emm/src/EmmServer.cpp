// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// C++ includes
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <ranges>
#include <set>
#include <sstream>
#include <thread>
#include <unordered_set>

// Boost includes
#include <boost/log/trivial.hpp>

// Mongo includes
#include <bsoncxx/builder/basic/array.hpp>
#include <bsoncxx/builder/basic/document.hpp>
#include <bsoncxx/builder/basic/kvp.hpp>
#include <mongocxx/options/find.hpp>

// Euclid includes
#include <euclid/core/Scheduler.h>
#include <euclid/core/ZipUtils.h>
#include <euclid/core/CryptoUtils.h>
#include <euclid/core/DateTimeUtils.h>
#include <euclid/core/JsonUtils.h>
#include <euclid/core/Version.h>
#include <euclid/core/Configuration.h>
#include <euclid/core/UnixSocketServer.h>
#include <euclid/database/Database.h>
#include <EmmServer.h>
#include <Backup.h>
#include <ExportImport.h>

namespace Euclid::EMM {

    namespace beast = boost::beast;
    namespace http = beast::http;

    // ── Helpers ──────────────────────────────────────────────────────────────

    namespace {
        // Looks up the caller identity resolved by EmmServer::Authenticate(), by user ID, and
        // confirms administrator-group membership - every emm action is administrator-only, since
        // it exposes/mutates every module's live process pool (pids, sockets, restart history)
        // and raw database collections.
        struct AuthResult {
            std::optional<Database::Entity::EAM::User> user;
            bool tokenExpired{false};
            std::string denialReason;
            bool forbidden{false};
        };

        constexpr auto kServiceTimer = "emm-service-time";
        constexpr auto kServiceCounter = "emm-service-count";

        // Which of a module's own MongoDB collections "export" dumps. topLevel is what --full-less
        // export includes - the same resources euclid-cli's own list-* actions show (queues, topics,
        // buckets, users, ...). fullOnly is the bulk child data each of those resources owns
        // (EQS/ENS messages, ESM objects) - opt-in via --full, since it can dwarf the container
        // records around it and usually isn't what an operator wants for a quick inspection/backup.
        //
        // history is what a module observed rather than what anybody told it - emo's metric rows
        // and alert history. "export" writes it as it always wrote emo_data, without --full; a
        // backup never does, full or not: it is millions of rows, it is rebuilt by simply running,
        // and restoring one installation's observations into another would show somebody else's
        // past as its own.
        struct ModuleExportSpec {
            std::vector<std::string> topLevel;
            std::vector<std::string> fullOnly;
            std::vector<std::string> history;
        };

        const std::unordered_map<std::string, ModuleExportSpec> &moduleExportSpecs() {
            static const std::unordered_map<std::string, ModuleExportSpec> specs{
                    {"eqs", {.topLevel = {"eqs_queue"}, .fullOnly = {"eqs_message"}}},
                    {"ens", {.topLevel = {"ens_topic", "ens_subscription"}, .fullOnly = {"ens_message"}}},
                    {"esm", {.topLevel = {"esm_bucket", "esm_subscription"}, .fullOnly = {"esm_object", "esm_object_version"}}},
                    // Roles and grants belong here for the same reason users do, and more urgently:
                    // an export that restored the users but not what they may do would bring back
                    // an installation nobody can work in.
                    //
                    // "eam_authorization_gap" deliberately does not: it is what shadow mode observed
                    // on *this* installation, not configuration. Restoring one euclid's observations
                    // into another would put somebody else's traffic in front of an operator about
                    // to decide what to grant.
                    {"eam", {.topLevel = {"eam_user", "eam_usergroup", "eam_account", "eam_namespace", "eam_role", "eam_grant"}, .fullOnly = {}}},
                    {"emm", {.topLevel = {"emm_module"}, .fullOnly = {}}},
                    // The alert rules and saved dashboards are configuration - written by a person,
                    // and nobody's to recreate. The current alert states are neither configuration
                    // nor worth keeping: they are rebuilt within one period, and a stale one
                    // restored would claim a series is in a state it left long ago - or, its last
                    // row being old, put every series straight into NO_DATA.
                    {"emo", {.topLevel = {"emo_alert_rule", "emo_dashboard"}, .fullOnly = {}, .history = {"emo_data", "emo_alert_history"}}},
                    {"eap", {.topLevel = {"eap_application"}, .fullOnly = {}}},
                    {"ets", {.topLevel = {"ets_server"}, .fullOnly = {}}},
                    // Note what an ekm export carries: Database::Entity::EKM::Key stores its
                    // material base64-encoded but not encrypted, on the understanding that it
                    // never leaves the server. Here it does - a backup of a key store that omits
                    // the keys restores nothing - so the file is as sensitive as the database it
                    // came from and wants the same handling.
                    {"ekm", {.topLevel = {"ekm_key"}, .fullOnly = {}}},
                    // A secret's value is stored encrypted under an EKM key, so an ess export on
                    // its own is ciphertext and worth nothing without the key that sealed it. Taken
                    // together with ekm it is the lock and the key in one file - which needs no
                    // rule of its own, because asking for ekm already requires a passphrase and
                    // that is exactly the file this would be part of.
                    {"ess", {.topLevel = {"ess_secret"}, .fullOnly = {}}},
                    // Zones and their records are what an operator wrote; the service names are made
                    // from what runs and are not stored at all, so there is nothing else to keep.
                    {"eds", {.topLevel = {"eds_zone", "eds_record"}, .fullOnly = {}}},
            };
            return specs;
        }


        // ── Passphrase-protected archives ────────────────────────────────────
        //
        // An export is a file of everything the modules hold - access-key secrets among it, and
        // key material if ekm was asked for - which then lives wherever the operator put it. So it
        // can be sealed: the passphrase is turned into an AES key here and the payload comes back
        // encrypted, leaving nothing on disk that is worth anything without the passphrase.
        //
        // Note what this is not. It protects the file, not the action: anyone who may call
        // "export" may call it again without a passphrase. And the passphrase reaches this process
        // to be used, so it wants the same care as a password on the way in - which is why nothing
        // here logs a request body.

        constexpr int kKdfIterations = 600000;
        constexpr std::size_t kSaltLength = 16;
        constexpr std::size_t kKeyLength = 32;
        constexpr auto kKdfName = "pbkdf2-sha256";
        constexpr auto kCipherName = "aes-256-gcm";

        // Base64 of the salt this archive's key was derived with, and the derived key itself. The
        // caller may hand back a salt from an earlier response - the export of a multi-module
        // archive is one request per module, and every frame in one file has to share a key.
        std::pair<std::string, std::string> archiveKey(const std::string &passphrase, const std::string &saltBase64) {
            const auto salt = saltBase64.empty()
                                  ? Core::CryptoUtils::GenerateSalt(kSaltLength)
                                  : Core::CryptoUtils::Base64Decode(saltBase64);
            if (salt.size() < kSaltLength) {
                throw std::runtime_error("salt is too short");
            }
            return {Core::CryptoUtils::Base64Encode(salt),
                    Core::CryptoUtils::DeriveKeyPbkdf2(passphrase, salt, kKdfIterations, kKeyLength)};
        }

        // The document an export answers with, built away from the request that asked for it so
        // that the nightly backup produces byte-for-byte the same thing a caller would get - a
        // backup written by a second implementation is a backup nobody has tested the import of.
        //
        // Validation stays with the handler: this trusts that the module names exist and that a
        // passphrase is present if one is required, because the backup checks both differently
        // (it has no client to answer with a 400).
        //
        // Written to a stream rather than built as one document: an export is the size of the data,
        // and holding it as a boost::json tree - then again as the string serialize() makes of it -
        // is what had the nightly backup killed at 27 GB. The output is the text serializing that
        // tree would have produced, key order included.
        //
        // An encrypted export is the exception: AES-GCM here seals one buffer, so the payload is
        // gathered in memory before it is sealed. That is why the backup refuses full + passphrase.
        //
        // ── Backup scopes ────────────────────────────────────────────────────
        //
        // Which documents of a collection belong to one BackupScope. Every document lands in exactly
        // one scope: by its accountId and namespace where it has them, and with no account at all
        // (emm_module) in the top one. An empty namespace is the account's root namespace, so it
        // goes with the account's own records rather than into a directory of its own.

        // {field: {$exists: false}} or {field: ""}.
        bsoncxx::document::value blankOrMissing(const std::string &field) {
            using bsoncxx::builder::basic::kvp;
            using bsoncxx::builder::basic::make_array;
            using bsoncxx::builder::basic::make_document;
            return make_document(kvp("$or", make_array(make_document(kvp(field, make_document(kvp("$exists", false)))),
                                                       make_document(kvp(field, "")))));
        }

        bsoncxx::document::value scopeFilter(const BackupScope &scope) {
            using bsoncxx::builder::basic::kvp;
            using bsoncxx::builder::basic::make_array;
            using bsoncxx::builder::basic::make_document;
            if (scope.accountId.empty()) return blankOrMissing("accountId");
            if (scope.namespaceName.empty()) {
                return make_document(kvp("$and", make_array(make_document(kvp("accountId", scope.accountId)),
                                                            blankOrMissing("namespace"))));
            }
            return make_document(kvp("accountId", scope.accountId), kvp("namespace", scope.namespaceName));
        }

        // The bulk collections whose documents carry no account or namespace, only the ERN of what
        // they belong to - a message knows its queue and nothing else. They follow their parent:
        // the messages of the queues in a scope are that scope's. A message whose queue is gone is
        // in no scope, which loses nothing a restore could have used - it had nowhere to go.
        struct ParentLink {
            std::string parentCollection;
            std::string field;
        };

        const std::unordered_map<std::string, ParentLink> &parentLinks() {
            static const std::unordered_map<std::string, ParentLink> links{
                    {"eqs_message", {.parentCollection = "eqs_queue", .field = "queueErn"}},
                    {"ens_message", {.parentCollection = "ens_topic", .field = "topicErn"}},
            };
            return links;
        }

        bsoncxx::document::value collectionScopeFilter(const std::string &collectionName, const BackupScope &scope) {
            using bsoncxx::builder::basic::kvp;
            using bsoncxx::builder::basic::make_document;

            const auto link = parentLinks().find(collectionName);
            if (link == parentLinks().end()) return scopeFilter(scope);

            bsoncxx::builder::basic::array erns;
            mongocxx::options::find options;
            options.projection(make_document(kvp("ern", 1)));
            for (auto cursor = Database::Database::instance().collection(link->second.parentCollection).find(scopeFilter(scope), options);
                 const auto &doc: cursor) {
                if (const auto ern = doc["ern"]; ern && ern.type() == bsoncxx::type::k_string) {
                    erns.append(std::string(ern.get_string().value));
                }
            }
            return make_document(kvp(link->second.field, make_document(kvp("$in", erns))));
        }

        // Every scope the backed-up modules hold anything in, read off their top-level collections:
        // the top one always (it holds emm's modules), each account seen, and each namespace in it.
        // From the data rather than from eam's list of namespaces, because a scope with resources
        // that eam no longer lists is still something to back up.
        std::set<BackupScope> backupScopes(const std::vector<std::string> &modules) {
            using bsoncxx::builder::basic::kvp;
            using bsoncxx::builder::basic::make_document;

            const auto text = [](const bsoncxx::document::view &doc, const char *field) {
                const auto element = doc[field];
                return element && element.type() == bsoncxx::type::k_string ? std::string(element.get_string().value) : std::string();
            };

            std::set<BackupScope> scopes{BackupScope{}};
            mongocxx::options::find options;
            options.projection(make_document(kvp("accountId", 1), kvp("namespace", 1)));
            for (const auto &module: modules) {
                for (const auto &collectionName: moduleExportSpecs().at(module).topLevel) {
                    for (auto cursor = Database::Database::instance().collection(collectionName).find({}, options);
                         const auto &doc: cursor) {
                        const auto accountId = text(doc, "accountId");
                        if (accountId.empty()) continue;
                        scopes.insert(BackupScope{.accountId = accountId});
                        if (const auto namespaceName = text(doc, "namespace"); !namespaceName.empty()) {
                            scopes.insert(BackupScope{.accountId = accountId, .namespaceName = namespaceName});
                        }
                    }
                }
            }
            return scopes;
        }

        // @param scope when given, only the documents of that scope are written (see BackupScope),
        //              and the file says which one it is. "export" passes none and writes everything.
        // @throws std::runtime_error if a key cannot be derived from the passphrase and salt.
        void writeExport(std::ostream &out, const std::vector<std::string> &modules, const bool full,
                         const std::string &passphrase, const std::string &salt, const BackupScope *scope = nullptr) {

            const auto &specs = moduleExportSpecs();

            // Derived first, so a bad salt fails before anything has been read or written.
            std::optional<std::pair<std::string, std::string>> archive;
            if (!passphrase.empty()) archive = archiveKey(passphrase, salt);

            // {"name":[...],...} - the value of "collections".
            const auto writeCollections = [&](std::ostream &to) {
                to << '{';
                bool first = true;
                const auto one = [&](const std::string &collectionName) {
                    if (!first) to << ',';
                    first = false;
                    to << boost::json::serialize(boost::json::value(collectionName)) << ':';
                    const auto collection = Database::Database::instance().collection(collectionName);
                    if (scope) WriteCollection(collection, to, collectionScopeFilter(collectionName, *scope));
                    else WriteCollection(collection, to);
                };
                for (const auto &module: modules) {
                    const auto &spec = specs.at(module);
                    for (const auto &collectionName: spec.topLevel) one(collectionName);
                    if (full) {
                        for (const auto &collectionName: spec.fullOnly) one(collectionName);
                    }
                    // A scope is only ever a backup's - see ModuleExportSpec::history.
                    if (!scope) {
                        for (const auto &collectionName: spec.history) one(collectionName);
                    }
                }
                to << '}';
            };

            boost::json::array modulesJson(modules.begin(), modules.end());
            const auto exportedAt = Core::DateTimeUtils::ToISO8601(std::chrono::system_clock::now());

            if (archive) {
                auto &[saltBase64, key] = *archive;

                // What is sealed is the same object an unencrypted export answers with, so opening
                // a frame yields a file the plain import path already understands.
                std::ostringstream payload;
                payload << R"({"collections":)";
                writeCollections(payload);
                payload << '}';
                const auto sealed = Core::CryptoUtils::AesGcmEncrypt(key, payload.str());

                // The envelope around it stays readable: which modules, when, and how to derive the
                // key. Enough to tell what a file is, and to ask for the right passphrase, without
                // giving away a byte of what it holds.
                boost::json::object envelope{
                        {"encrypted", true},
                        {"modules", std::move(modulesJson)},
                        {"full", full},
                        {"exportedAt", exportedAt},
                };
                if (scope) {
                    envelope["accountId"] = scope->accountId;
                    envelope["namespace"] = scope->namespaceName;
                }
                envelope["kdf"] = kKdfName;
                envelope["iterations"] = kKdfIterations;
                envelope["salt"] = saltBase64;
                envelope["cipher"] = kCipherName;
                envelope["data"] = Core::CryptoUtils::Base64Encode(sealed);
                out << boost::json::serialize(envelope);
                return;
            }

            out << R"({"modules":)" << boost::json::serialize(modulesJson)
                << R"(,"full":)" << (full ? "true" : "false")
                << R"(,"exportedAt":)" << boost::json::serialize(boost::json::value(exportedAt));
            // Which scope a backup file holds, so it still says once it has been moved out of the
            // directory that said it. Import reads neither.
            if (scope) {
                out << R"(,"accountId":)" << boost::json::serialize(boost::json::value(scope->accountId))
                    << R"(,"namespace":)" << boost::json::serialize(boost::json::value(scope->namespaceName));
            }
            out << R"(,"collections":)";
            writeCollections(out);
            out << '}';
        }

        // Collection name -> owning module, derived from moduleExportSpecs() (the single source of
        // truth for which collections belong to a module). "import" uses this to reject any collection
        // name it doesn't recognize instead of blindly writing wherever an import file happens to name
        // - the file is client-supplied input crossing a trust boundary, not something the server
        // generated itself the way an export file normally would be.
        const std::unordered_map<std::string, std::string> &collectionModules() {
            static const std::unordered_map<std::string, std::string> result = [] {
                std::unordered_map<std::string, std::string> m;
                for (const auto &[module, spec]: moduleExportSpecs()) {
                    for (const auto &c: spec.topLevel) m[c] = module;
                    for (const auto &c: spec.fullOnly) m[c] = module;
                    for (const auto &c: spec.history) m[c] = module;
                }
                return m;
            }();
            return result;
        }

    }// namespace

    static AuthResult authenticate(const request<string_body> &req) {
        const auto auth = EmmServer::Authenticate(req);
        if (!auth.subject.has_value()) {
            return {.user = std::nullopt, .tokenExpired = auth.tokenExpired, .denialReason = auth.denialReason};
        }
        const auto repo = Database::RepositoryFactory::instance().eamRepository();
        const auto user = repo->findUserByUserId(*auth.subject);
        if (!user.has_value() || !Database::IsEamAdmin(*repo, user->userId)) {
            return {.user = std::nullopt, .forbidden = true};
        }
        return {.user = user};
    }

    static response<string_body> unauthorized(const request<string_body> &req, const AuthResult &auth) {
        if (auth.forbidden) {
            return EmmServer::ErrorResponse(req, status::forbidden, "administrator privileges required");
        }
        return EmmServer::Unauthorized(req, {.subject = std::nullopt, .tokenExpired = auth.tokenExpired, .denialReason = auth.denialReason});
    }

    // ── Action handlers ──────────────────────────────────────────────────────

    static response<string_body> handleGetServerVersion(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "get-server-version");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        // The version of the euclid-mgr that started this process, which it hands every module in
        // EUCLID_MANAGER_VERSION. This module's own build number is the fallback for a process
        // something else started - a test, or a module run by hand - and is the same package's
        // version in every installation where nothing has been upgraded underneath the manager.
        const char *manager = std::getenv("EUCLID_MANAGER_VERSION");
        const std::string version = manager != nullptr && *manager != '\0' ? manager : APP_VERSION;

        return EmmServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{{"version", version}}));
    }

    static response<string_body> handleListModules(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "list-modules");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::array modules;
        // The installation's, read once per answer: it decides whether EMD is meant to run at all.
        const auto databaseBackend = Core::Configuration::instance().getOr<std::string>("euclid.database.backend", "mongodb");
        for (const auto &m: Database::RepositoryFactory::instance().emmRepository()->findAll()) {
            boost::json::array instances;
            for (const auto &i: m.instances) {
                instances.push_back(boost::json::object{
                        {"instanceId", i.instanceId},
                        {"pid", i.pid},
                        // Which machine that pid is on. Empty on a record written before the
                        // field existed, and on a single-host installation - where it says
                        // nothing anybody did not already know.
                        {"host", i.host},
                        {"state", Database::Entity::ModuleStateToString(i.state)},
                        {"socketPath", i.socketPath},
                        // The port this instance was given for its own HTTP listener, 0 for a
                        // module that has none. Reported because it is the only record of which
                        // instance is reachable where - for an application pool it is the answer
                        // to "where is this one actually serving", and nothing else exposes it.
                        {"httpPort", i.httpPort},
                        {"restartCount", i.restartCount},
                        // The three an instance writes about itself, which the manager never
                        // writes and cannot observe: how loaded it says it is, how much work is
                        // waiting, and when it last said so. Reported because they are the whole
                        // of what the autoscaler acts on for an application - without them here,
                        // "why is the pool not growing" has no answer short of reading the
                        // collection by hand.
                        //
                        // -1 for an instance that has never reported, which is a different thing
                        // from one reporting no load: the first is a module that does not report,
                        // an SDK too old to know how, or a call being refused.
                        {"utilisation", i.utilisation},
                        {"backlog", i.backlog},
                        {"loadReportedAt", i.loadReportedAt.time_since_epoch().count() == 0
                                               ? std::string()
                                               : Core::DateTimeUtils::ToISO8601(i.loadReportedAt)},
                        // Work the instance is doing that no request is waiting on - an --async
                        // purge, say. Scale-down passes over an instance reporting any.
                        {"backgroundTasks", i.backgroundTasks},
                        // When the running process started, which is what uptime is counted from;
                        // empty when nothing is running or the start is not known. Not created,
                        // which is the slot's and outlives every process in it.
                        {"started", i.started.time_since_epoch().count() == 0
                                            ? std::string()
                                            : Core::DateTimeUtils::ToISO8601(i.started)},
                        {"created", Core::DateTimeUtils::ToISO8601(i.created)},
                        {"modified", Core::DateTimeUtils::ToISO8601(i.modified)},
                });
            }
            const auto desired = Database::Entity::DesiredStateOf(m, databaseBackend);
            modules.push_back(boost::json::object{
                    {"name", m.name},
                    {"executable", m.executable},
                    {"socketPath", m.socketPath},
                    {"active", m.active},
                    // What the control actions on this module will and will not accept: only a
                    // core module can be started and stopped here (an application's or a transfer
                    // server's desired state belongs to EAP and ETS), and restart-module refuses a
                    // module that is stopped. Reported so a caller can say so before asking rather
                    // than by being refused.
                    {"core", m.core},
                    {"desiredStopped", m.desiredStopped},
                    // What the module is meant to be doing, which is what its instances are to be
                    // judged against - see Entity::DesiredStateOf. Without it a client had only
                    // "active" to go on, and read EMD on a MongoDB installation as a module that
                    // should be up and is not.
                    {"desiredState", Database::Entity::ModuleStateToString(desired.state)},
                    {"desiredStateReason", desired.reason},
                    {"autoRestart", m.autoRestart},
                    {"maxRestarts", m.maxRestarts},
                    {"minInstances", m.minInstances},
                    {"maxInstances", m.maxInstances},
                    // The limits set through set-instances/set-threads but not yet reconciled into
                    // the three above; -1 for "nothing pending". Without them a caller adjusting a
                    // limit twice in quick succession would compute the second change from the
                    // value the first one has already replaced.
                    {"desiredMinInstances", m.desiredMinInstances},
                    {"desiredMaxInstances", m.desiredMaxInstances},
                    {"desiredThreads", m.desiredThreads},
                    {"logLevel", m.logLevel},
                    {"created", Core::DateTimeUtils::ToISO8601(m.created)},
                    {"modified", Core::DateTimeUtils::ToISO8601(m.modified)},
                    {"lastStartTime", m.lastStartTime.time_since_epoch().count() == 0 ? boost::json::value(nullptr) : boost::json::value(Core::DateTimeUtils::ToISO8601(m.lastStartTime))},
                    {"instances", std::move(instances)},
            });
        }
        const auto total = static_cast<long>(modules.size());
        return EmmServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                               {"modules", std::move(modules)},
                                               {"total", total},
                                       }));
    }

    static response<string_body> handleExport(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "export");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv = boost::json::object{};
        if (!req.body().empty()) {
            try {
                jv = boost::json::parse(req.body());
            } catch (const std::exception &) {
                return EmmServer::ErrorResponse(req, status::bad_request, "invalid JSON body");
            }
        }
        const auto all = Core::GetBoolValue(jv, "all");
        const auto requestedModules = Core::GetStringArrayValue(jv, "modules");
        const auto full = Core::GetBoolValue(jv, "full");
        const auto passphrase = Core::GetStringValue(jv, "passphrase");
        const auto salt = Core::GetStringValue(jv, "salt");

        if (all == !requestedModules.empty()) {
            return EmmServer::ErrorResponse(req, status::bad_request, R"(exactly one of "all" or "modules" is required)");
        }

        // ekm is the one module whose export is worth as much as the database it came from:
        // Database::Entity::EKM::Key holds its material base64-encoded, not encrypted. It may
        // leave here, because a key store restored without its keys restores nothing - but only
        // inside a file that is worthless without a passphrase this process does not keep.
        const auto wantsEkm = all || std::ranges::find(requestedModules, "ekm") != requestedModules.end();
        if (wantsEkm && passphrase.empty()) {
            return EmmServer::ErrorResponse(req, status::bad_request,
                                            "exporting ekm requires a \"passphrase\": it carries the key material itself");
        }

        const auto &specs = moduleExportSpecs();
        std::vector<std::string> modules;
        if (all) {
            for (const auto &name: specs | std::views::keys) modules.push_back(name);
            std::ranges::sort(modules);
        } else {
            for (const auto &module: requestedModules) {
                if (!specs.contains(module)) {
                    // Listed from the specs rather than spelled out, so the message cannot fall
                    // behind the map the way a hand-written list already had.
                    std::vector<std::string> known;
                    for (const auto &name: specs | std::views::keys) known.push_back(name);
                    std::ranges::sort(known);
                    std::string expected;
                    for (const auto &name: known) expected += (expected.empty() ? "" : ", ") + name;
                    return EmmServer::ErrorResponse(req, status::bad_request, "unknown module '" + module + "' (expected one of: " + expected + ")");
                }
                modules.push_back(module);
            }
        }

        try {
            std::ostringstream body;
            writeExport(body, modules, full, passphrase, salt);
            return EmmServer::JsonResponse(req, status::ok, body.str());
        } catch (const std::exception &e) {
            return EmmServer::ErrorResponse(req, status::bad_request, std::string("cannot derive a key: ") + e.what());
        }
    }

    static response<string_body> handleImport(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "import");

        if (const auto auth = authenticate(req); !auth.user.has_value()) return unauthorized(req, auth);

        if (req.body().empty()) {
            return EmmServer::ErrorResponse(req, status::bad_request, "missing JSON body");
        }
        boost::json::value jv;
        try {
            jv = boost::json::parse(req.body());
        } catch (const std::exception &) {
            return EmmServer::ErrorResponse(req, status::bad_request, "invalid JSON body");
        }
        if (!jv.is_object()) {
            return EmmServer::ErrorResponse(req, status::bad_request, "expected a JSON object");
        }

        // A sealed archive arrives as the frames "export" handed out, one per module, plus the
        // passphrase to open them with. Each frame carries a whole export payload, so unsealing
        // them and merging the collections leaves exactly what the plain path below reads - the
        // rest of this handler cannot tell the difference, and neither can the caller.
        boost::json::object unsealed;
        if (Core::AttributeExists(jv, "frames")) {
            if (!jv.at("frames").is_array()) {
                return EmmServer::ErrorResponse(req, status::bad_request, "\"frames\" must be an array");
            }
            const auto passphrase = Core::GetStringValue(jv, "passphrase");
            if (passphrase.empty()) {
                return EmmServer::ErrorResponse(req, status::bad_request, "this export is encrypted: a \"passphrase\" is required");
            }
            std::string key;
            try {
                std::tie(std::ignore, key) = archiveKey(passphrase, Core::GetStringValue(jv, "salt"));
            } catch (const std::exception &e) {
                return EmmServer::ErrorResponse(req, status::bad_request, std::string("cannot derive a key: ") + e.what());
            }

            for (const auto &frame: jv.at("frames").as_array()) {
                try {
                    // GCM authenticates as it decrypts, so a wrong passphrase and a tampered file
                    // fail here in the same way - which is the point, and also why neither can be
                    // told apart in the message.
                    const auto plaintext = Core::CryptoUtils::AesGcmDecrypt(key, Core::CryptoUtils::Base64Decode(std::string(frame.as_string())));
                    const auto payload = boost::json::parse(plaintext);
                    for (const auto &[name, docs]: payload.at("collections").as_object()) {
                        unsealed[name] = docs;
                    }
                } catch (const std::exception &) {
                    return EmmServer::ErrorResponse(req, status::bad_request,
                                                    "cannot open this export: wrong passphrase, or the file has been altered");
                }
            }
            jv.as_object()["collections"] = std::move(unsealed);
        }

        if (!Core::AttributeExists(jv, "collections") || !jv.at("collections").is_object()) {
            return EmmServer::ErrorResponse(req, status::bad_request, "missing \"collections\" object");
        }

        // Optional filter, e.g. re-importing only "esm" out of a multi-module export file; an
        // empty filter (the common case - re-importing everything the file contains) means no
        // restriction.
        const auto moduleFilter = Core::GetStringArrayValue(jv, "modules");
        const std::unordered_set<std::string> allowedModules(moduleFilter.begin(), moduleFilter.end());

        const auto &collModules = collectionModules();

        boost::json::object imported;
        boost::json::array skipped;
        for (const auto &[collectionName, docsValue]: jv.at("collections").as_object()) {
            const std::string name(collectionName);
            const auto owner = collModules.find(name);
            if (owner == collModules.end()) {
                skipped.push_back(boost::json::object{{"collection", name}, {"reason", "unknown collection"}});
                continue;
            }
            if (!allowedModules.empty() && !allowedModules.contains(owner->second)) {
                skipped.push_back(boost::json::object{{"collection", name}, {"reason", "excluded by \"modules\" filter"}});
                continue;
            }
            if (!docsValue.is_array()) {
                skipped.push_back(boost::json::object{{"collection", name}, {"reason", "not a JSON array"}});
                continue;
            }

            const auto [count, failed] = ImportCollection(Database::Database::instance().collection(name), name, docsValue.as_array());
            boost::json::object result{{"imported", count}};
            if (failed > 0) result["failed"] = failed;
            imported[name] = std::move(result);
        }

        return EmmServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                               {"imported", std::move(imported)},
                                               {"skipped", std::move(skipped)},
                                       }));
    }

    // Sets the instance limits the autoscaler works within, for a module already known to the
    // manager.
    //
    // Recorded rather than applied: EMM runs in its own process and the limits live in the
    // manager's memory, so this writes what was asked for and the manager picks it up on its next
    // reconcile - within a second or so. The request is written to fields nothing else touches
    // (see Entity::Module::desiredMinInstances), because the module document's own
    // minInstances/maxInstances are rewritten from the manager's configuration every time an
    // instance changes state, and a limit stored there would last only until the next restart.
    //
    // It also outlives the manager: the request stays on the document, and start-up applies it
    // over euclid.json, so a limit set here is still set after a restart.
    static response<string_body> handleSetInstances(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "set-instances");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EmmServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EmmServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");
        const auto &obj = jv.as_object();

        const auto name = obj.contains("name") && obj.at("name").is_string() ? std::string(obj.at("name").as_string()) : std::string();
        if (name.empty()) return EmmServer::ErrorResponse(req, status::bad_request, "name is required");

        // Absent means "leave that one as it is", which is what lets a caller raise a ceiling
        // without having to restate the floor.
        auto limit = [&obj](const char *field) -> int {
            if (!obj.contains(field) || !obj.at(field).is_int64()) return -1;
            return static_cast<int>(obj.at(field).as_int64());
        };
        const auto minInstances = limit("minInstances");
        const auto maxInstances = limit("maxInstances");

        if (minInstances < 0 && maxInstances < 0) {
            return EmmServer::ErrorResponse(req, status::bad_request, "at least one of minInstances or maxInstances is required");
        }
        // A floor of zero is meaningful - it lets a module scale away entirely when idle - so only
        // negatives are refused, and those only when the field was actually given.
        if (obj.contains("minInstances") && minInstances < 0) {
            return EmmServer::ErrorResponse(req, status::bad_request, "minInstances must be 0 or more");
        }
        if (obj.contains("maxInstances") && maxInstances < 1) {
            return EmmServer::ErrorResponse(req, status::bad_request, "maxInstances must be 1 or more");
        }

        const auto repo = Database::RepositoryFactory::instance().emmRepository();
        const auto module = repo->findByName(name);
        if (!module.has_value()) {
            return EmmServer::ErrorResponse(req, status::not_found, "Module not found, name: " + name);
        }

        // Checked against whatever the other limit will end up being - the one being set now, or
        // the one already standing - so the pair can never be left crossed.
        const auto effectiveMin = minInstances >= 0
                                      ? minInstances
                                      : module->desiredMinInstances >= 0
                                      ? module->desiredMinInstances
                                      : module->minInstances;
        const auto effectiveMax = maxInstances >= 0
                                      ? maxInstances
                                      : module->desiredMaxInstances >= 0
                                      ? module->desiredMaxInstances
                                      : module->maxInstances;
        if (effectiveMin > effectiveMax) {
            return EmmServer::ErrorResponse(req, status::bad_request,
                                            "minInstances (" + std::to_string(effectiveMin) + ") cannot exceed maxInstances (" + std::to_string(effectiveMax) + ")");
        }

        if (!repo->setDesiredInstances(name, minInstances, maxInstances)) {
            return EmmServer::ErrorResponse(req, status::internal_server_error, "Could not set instance limits, name: " + name);
        }

        log_info << "EMM set-instances, module: " << name << ", minInstances: " << effectiveMin << ", maxInstances: " << effectiveMax;

        return EmmServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                               {"name", name},
                                               {"minInstances", effectiveMin},
                                               {"maxInstances", effectiveMax},
                                               // What the pool looks like right now; the manager moves it
                                               // toward the limits above on its next reconcile.
                                               {"runningInstances", static_cast<long>(module->instances.size())},
                                       }));
    }

    // The limits set-instances works on, read the way it reads them: a limit asked for at runtime
    // where there is one, otherwise the one the manager has from its configuration. Which of the
    // two each limit is comes back with it, because the floor can be set and the ceiling not.
    static response<string_body> handleGetInstances(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "get-instances");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EmmServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EmmServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");
        const auto &obj = jv.as_object();

        const auto name = obj.contains("name") && obj.at("name").is_string() ? std::string(obj.at("name").as_string()) : std::string();
        if (name.empty()) return EmmServer::ErrorResponse(req, status::bad_request, "name is required");

        // Exactly as given, then in lower case - see set-log-level.
        const auto repo = Database::RepositoryFactory::instance().emmRepository();
        auto module = repo->findByName(name);
        if (!module.has_value()) {
            auto lowered = name;
            std::ranges::transform(lowered, lowered.begin(), [](const unsigned char c) { return static_cast<char>(std::tolower(c)); });
            module = repo->findByName(lowered);
            if (!module.has_value()) {
                return EmmServer::ErrorResponse(req, status::not_found, "Module not found, name: " + name);
            }
        }

        const auto minSet = module->desiredMinInstances >= 0;
        const auto maxSet = module->desiredMaxInstances >= 0;
        // The same limits EMO records as module-min-instances/module-max-instances.
        const auto load = Database::Entity::SummarisePool(*module);

        return EmmServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                               {"name", module->name},
                                               {"minInstances", load.minInstances},
                                               {"maxInstances", load.maxInstances},
                                               {"minInstancesSource", minSet ? "set-instances" : "configuration"},
                                               {"maxInstancesSource", maxSet ? "set-instances" : "configuration"},
                                               // How many there are now, which the manager keeps within
                                               // the limits above.
                                               {"runningInstances", static_cast<long>(module->instances.size())},
                                       }));
    }

    // The worker threads a module's processes run, decided the way the module decides it as it
    // starts - see Core::HttpActionServer::ConfiguredWorkerThreads(): set-threads first, then
    // euclid.modules.<name>.threads, clamped alike. One number rather than a range: a module runs a
    // fixed pool, and nothing scales it between limits the way instances are.
    static response<string_body> handleGetThreads(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "get-threads");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EmmServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EmmServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");
        const auto &obj = jv.as_object();

        const auto name = obj.contains("name") && obj.at("name").is_string() ? std::string(obj.at("name").as_string()) : std::string();
        if (name.empty()) return EmmServer::ErrorResponse(req, status::bad_request, "name is required");

        // Exactly as given, then in lower case - see set-log-level.
        const auto repo = Database::RepositoryFactory::instance().emmRepository();
        auto module = repo->findByName(name);
        if (!module.has_value()) {
            auto lowered = name;
            std::ranges::transform(lowered, lowered.begin(), [](const unsigned char c) { return static_cast<char>(std::tolower(c)); });
            module = repo->findByName(lowered);
            if (!module.has_value()) {
                return EmmServer::ErrorResponse(req, status::not_found, "Module not found, name: " + name);
            }
        }

        boost::json::object result{{"name", module->name}};
        const auto key = "euclid.modules." + module->name + ".threads";
        if (module->desiredThreads > 0) {
            result["threads"] = Core::UnixSocketServer::ClampWorkerThreads(module->desiredThreads);
            result["source"] = "set-threads";
        } else if (Core::Configuration::instance().has(key)) {
            result["threads"] = Core::UnixSocketServer::ClampWorkerThreads(Core::Configuration::instance().getOr<long>(key, 1));
            result["source"] = "configuration";
        } else {
            // Neither says anything, so the module uses the default its own main() passes - 8 for
            // some, 2 for most - which is compiled into that module and not knowable from here.
            // Null rather than a guess that would be wrong for a third of them.
            result["threads"] = nullptr;
            result["source"] = "module default";
        }
        // A thread count is fixed when a process starts, so instances started before the last
        // set-threads still run the old one until the manager has cycled them.
        result["runningInstances"] = static_cast<long>(module->instances.size());

        return EmmServer::JsonResponse(req, status::ok, boost::json::serialize(result));
    }

    static response<string_body> handleSetThreads(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "set-threads");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EmmServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EmmServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");
        const auto &obj = jv.as_object();

        const auto name = obj.contains("name") && obj.at("name").is_string() ? std::string(obj.at("name").as_string()) : std::string();
        if (name.empty()) return EmmServer::ErrorResponse(req, status::bad_request, "name is required");

        if (!obj.contains("threads") || !obj.at("threads").is_int64()) {
            return EmmServer::ErrorResponse(req, status::bad_request, "threads is required");
        }
        const auto threads = static_cast<int>(obj.at("threads").as_int64());

        // The same range Core::HttpActionServer::ConfiguredWorkerThreads() clamps to, refused here
        // rather than silently corrected: a number stored that the module will not honour is worse
        // than an error, because nothing afterwards would ever say so.
        constexpr int kMaxWorkerThreads = 256;
        if (threads < 1 || threads > kMaxWorkerThreads) {
            return EmmServer::ErrorResponse(req, status::bad_request, "threads must be between 1 and " + std::to_string(kMaxWorkerThreads));
        }

        const auto repo = Database::RepositoryFactory::instance().emmRepository();
        const auto module = repo->findByName(name);
        if (!module.has_value()) {
            return EmmServer::ErrorResponse(req, status::not_found, "Module not found, name: " + name);
        }

        if (!repo->setDesiredThreads(name, threads)) {
            return EmmServer::ErrorResponse(req, status::internal_server_error, "Could not set worker threads, name: " + name);
        }

        log_info << "EMM set-threads, module: " << name << ", threads: " << threads;

        return EmmServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                               {"name", name},
                                               {"threads", threads},
                                               // A thread count is fixed when a process starts, so this
                                               // is how many instances the manager still has to cycle
                                               // through before every one of them is running with it.
                                               {"runningInstances", static_cast<long>(module->instances.size())},
                                       }));
    }

    // Records the level a module's own output is logged at by the manager, which reads it on its
    // next reconcile tick and applies it to that module's log channel. Nothing restarts and
    // nothing is interrupted - unlike set-threads, which can only be applied by cycling the
    // instances, because a thread count is fixed when a process starts and a log level is not.
    static response<string_body> handleSetLogLevel(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "set-log-level");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EmmServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EmmServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");
        const auto &obj = jv.as_object();

        auto name = obj.contains("name") && obj.at("name").is_string() ? std::string(obj.at("name").as_string()) : std::string();
        if (name.empty()) return EmmServer::ErrorResponse(req, status::bad_request, "name is required");

        // An empty level puts the module back under whatever euclid.logging.channels says, which
        // is how a level set here is taken back rather than merely changed.
        const auto level = obj.contains("level") && obj.at("level").is_string() ? std::string(obj.at("level").as_string()) : std::string();
        std::string canonical;
        if (!level.empty()) {
            const auto parsed = Core::LogStream::CanonicalLevel(level);
            if (!parsed.has_value()) {
                return EmmServer::ErrorResponse(req, status::bad_request,
                                                R"(level must be "trace", "debug", "info", "warning", "error", "fatal" or "off": )" + level);
            }
            canonical = *parsed;
        }

        const auto repo = Database::RepositoryFactory::instance().emmRepository();
        if (!repo->exists(name)) {

            // Module names are lower case everywhere they are written down - they are the keys of
            // euclid.modules - so "ESM" is a spelling of "esm" rather than a mistake. Tried second
            // rather than first, so an installation that did name a module in mixed case still
            // reaches exactly the one it asked for.
            auto lowered = name;
            std::ranges::transform(lowered, lowered.begin(), [](const unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (!repo->exists(lowered)) {
                return EmmServer::ErrorResponse(req, status::not_found, "Module not found, name: " + name);
            }
            name = lowered;
        }

        if (!repo->setLogLevel(name, canonical)) {
            return EmmServer::ErrorResponse(req, status::internal_server_error, "Could not set the log level, name: " + name);
        }
        log_info << "EMM set-log-level, module: " << name << ", level: " << (canonical.empty() ? "(configured default)" : canonical);

        return EmmServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                               {"name", name},
                                               {"logLevel", canonical},
                                               {"channel", std::string(Core::LogStream::kModuleChannel) + "." + name},
                                       }));
    }

    // The other half of set-log-level: what is recorded for a module, and the level its output is
    // passed on at because of it. Both, because the recorded level is empty for a module nobody
    // has set one for, and "empty" does not tell anybody what the module is logged at.
    static response<string_body> handleGetLogLevel(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "get-log-level");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EmmServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EmmServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");
        const auto &obj = jv.as_object();

        auto name = obj.contains("name") && obj.at("name").is_string() ? std::string(obj.at("name").as_string()) : std::string();
        if (name.empty()) return EmmServer::ErrorResponse(req, status::bad_request, "name is required");

        // Looked up the way set-log-level does: exactly as given, then in lower case.
        const auto repo = Database::RepositoryFactory::instance().emmRepository();
        auto module = repo->findByName(name);
        if (!module.has_value()) {
            auto lowered = name;
            std::ranges::transform(lowered, lowered.begin(), [](const unsigned char c) { return static_cast<char>(std::tolower(c)); });
            module = repo->findByName(lowered);
            if (!module.has_value()) {
                return EmmServer::ErrorResponse(req, status::not_found, "Module not found, name: " + name);
            }
        }

        // Without a recorded level the manager leaves the module's channel to the configuration,
        // which this process has read too. It resolves the same way in both: "module.<name>" if
        // the configuration names it, else "module", which LogStream always seeds - so never the
        // process-wide level, which is the one thing that can differ between this process and the
        // manager. And nothing here overrides a module channel the way the manager does.
        const auto channel = std::string(Core::LogStream::kModuleChannel) + "." + module->name;
        std::string effective = module->logLevel;
        if (effective.empty()) {
            const auto configured = Core::LogStream::SeverityFor(channel);
            effective = configured.has_value() ? boost::log::trivial::to_string(*configured) : "off";
        }

        return EmmServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                               {"name", module->name},
                                               // What set-log-level recorded; empty when nothing is.
                                               {"logLevel", module->logLevel},
                                               {"effectiveLevel", effective},
                                               {"source", module->logLevel.empty() ? "configuration" : "set-log-level"},
                                               {"channel", channel},
                                       }));
    }

    // Shared by stop-module and start-module, which differ only in the state they record and in
    // what they refuse: the same body, the same lookup, the same answer.
    static response<string_body> handleSetStopped(const request<string_body> &req, const bool stopped) {

        const auto action = stopped ? "stop-module" : "start-module";
        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", action);

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EmmServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EmmServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");
        const auto &obj = jv.as_object();

        const auto name = obj.contains("name") && obj.at("name").is_string() ? std::string(obj.at("name").as_string()) : std::string();
        if (name.empty()) return EmmServer::ErrorResponse(req, status::bad_request, "name is required");

        // Stopping EMM would take away the only way to start it again - every other module can be
        // brought back with the command this is, and this one cannot. Refused rather than
        // left as a door that locks behind you.
        if (stopped && name == "emm") {
            return EmmServer::ErrorResponse(req, status::bad_request, "emm cannot stop itself - there would be nothing left to start it again");
        }

        const auto repo = Database::RepositoryFactory::instance().emmRepository();
        const auto module = repo->findByName(name);
        if (!module.has_value()) {
            return EmmServer::ErrorResponse(req, status::not_found, "Module not found, name: " + name);
        }

        // Transfer servers and application pools are modules to the manager, but their desired
        // state belongs to ETS and EAP and is reconciled from there - anything recorded here would
        // be undone within seconds. Refused, with a pointer at the command that does work.
        if (!module->core) {
            return EmmServer::ErrorResponse(req, status::bad_request,
                                            name + R"( is not a euclid module - use "eap stop-application" or "ets stop-server" for its own kind)");
        }

        if (module->desiredStopped == stopped) {
            log_debug << "EMM " << action << ", module: " << name << ", already in that state";
        } else if (!repo->setDesiredStopped(name, stopped)) {
            return EmmServer::ErrorResponse(req, status::internal_server_error, std::string("Could not ") + action + ", name: " + name);
        } else {
            log_info << "EMM " << action << ", module: " << name;
        }

        return EmmServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                               {"name", name},
                                               {"stopped", stopped},
                                               // What the pool still looks like: the manager stops or
                                               // starts the instances on its next reconcile, so this is
                                               // the count before it has acted, not after.
                                               {"runningInstances", static_cast<long>(module->instances.size())},
                                       }));
    }

    static response<string_body> handleStopModule(const request<string_body> &req) {
        return handleSetStopped(req, true);
    }

    static response<string_body> handleStartModule(const request<string_body> &req) {
        return handleSetStopped(req, false);
    }

    static response<string_body> handleRestartModule(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "restart-module");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EmmServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EmmServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");
        const auto &obj = jv.as_object();

        const auto name = obj.contains("name") && obj.at("name").is_string() ? std::string(obj.at("name").as_string()) : std::string();
        if (name.empty()) return EmmServer::ErrorResponse(req, status::bad_request, "name is required");

        const auto repo = Database::RepositoryFactory::instance().emmRepository();
        const auto module = repo->findByName(name);
        if (!module.has_value()) {
            return EmmServer::ErrorResponse(req, status::not_found, "Module not found, name: " + name);
        }

        // Nothing runs for a stopped module, so there is nothing to restart - and the manager would
        // have to start it to honour this, undoing what stop-module asked for. Refused here, where
        // it can be said plainly, rather than silently ignored a tick later.
        if (module->desiredStopped) {
            return EmmServer::ErrorResponse(req, status::bad_request, name + " is stopped - use \"emm start-module\" to bring it back");
        }

        // Unlike stop-module, this is allowed for applications and transfer servers too: it changes
        // no desired state, so there is nothing for EAP's or ETS's own reconcile to disagree with -
        // the same instances come straight back.
        if (!repo->requestRestart(name)) {
            return EmmServer::ErrorResponse(req, status::internal_server_error, "Could not request a restart, name: " + name);
        }

        log_info << "EMM restart-module, module: " << name << ", instances: " << module->instances.size();

        return EmmServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                               {"name", name},
                                               // How many instances the manager will cycle through, one
                                               // per reconcile tick, starting on the next one.
                                               {"runningInstances", static_cast<long>(module->instances.size())},
                                       }));
    }

    // ── Request dispatcher ───────────────────────────────────────────────────

    namespace {
        // Commands the EMM service accepts via the "x-euclid-action" header.
        enum class Command {
            Unknown,
            ListModules,
            SetInstances,
            SetThreads,
            StopModule,
            StartModule,
            RestartModule,
            Export,
            Import,
            SetLogLevel,
            GetLogLevel,
            GetInstances,
            GetThreads,
            ListBackups,
            CreateBackup,
            GetServerVersion
        };
    }

    // Defined after the backup section, whose defaults it reports.
    static response<string_body> handleListBackups(const request<string_body> &req);
    static response<string_body> handleCreateBackup(const request<string_body> &req);

    static Command commandFromString(const std::string &action) {
        if (action == "list-modules") return Command::ListModules;
        if (action == "set-instances") return Command::SetInstances;
        if (action == "get-instances") return Command::GetInstances;
        if (action == "set-threads") return Command::SetThreads;
        if (action == "get-threads") return Command::GetThreads;
        if (action == "set-log-level") return Command::SetLogLevel;
        if (action == "get-log-level") return Command::GetLogLevel;
        if (action == "stop-module") return Command::StopModule;
        if (action == "start-module") return Command::StartModule;
        if (action == "restart-module") return Command::RestartModule;
        if (action == "export") return Command::Export;
        if (action == "import") return Command::Import;
        if (action == "list-backups") return Command::ListBackups;
        if (action == "create-backup") return Command::CreateBackup;
        if (action == "get-server-version") return Command::GetServerVersion;
        return Command::Unknown;
    }

    static response<string_body> dispatch(const request<string_body> &req) {

        const auto action = std::string(req["x-euclid-action"]);
        if (action.empty()) {
            return EmmServer::ErrorResponse(req, status::bad_request, "Missing x-euclid-action header");
        }
        log_debug << "EMM action=" << action;

        switch (commandFromString(action)) {

            case Command::ListModules:
                return handleListModules(req);

            case Command::SetInstances:
                return handleSetInstances(req);

            case Command::GetInstances:
                return handleGetInstances(req);

            case Command::SetThreads:
                return handleSetThreads(req);

            case Command::GetThreads:
                return handleGetThreads(req);

            case Command::SetLogLevel:
                return handleSetLogLevel(req);

            case Command::GetLogLevel:
                return handleGetLogLevel(req);

            case Command::StopModule:
                return handleStopModule(req);

            case Command::StartModule:
                return handleStartModule(req);

            case Command::RestartModule:
                return handleRestartModule(req);

            case Command::Export:
                return handleExport(req);

            case Command::Import:
                return handleImport(req);

            case Command::ListBackups:
                return handleListBackups(req);

            case Command::CreateBackup:
                return handleCreateBackup(req);

            case Command::GetServerVersion:
                return handleGetServerVersion(req);

            case Command::Unknown:
            default:
                log_warning << "Unknown action: " << action;
                return EmmServer::ErrorResponse(req, status::not_found, "unknown emm action '" + action + "'");
        }
    }

    // ── EmmServer ────────────────────────────────────────────────────────────

    namespace {

        // ── Nightly backup ───────────────────────────────────────────────────

        constexpr auto kBackupTaskName = "emm-backup";

        // 01:00 UTC, and the UTC matters: CronExpression computes in UTC (gmtime_r), not in the
        // host's timezone the way Unix cron does. On a machine in Europe/Berlin this fires at 03:00
        // in summer and 02:00 in winter, so an expression written to mean "one in the morning here"
        // will not mean that, and will move by an hour twice a year.
        //
        // Left in UTC rather than corrected here: every other scheduled task in euclid reads its
        // expression the same way, and one module quietly using a different basis is worse than a
        // documented one. Anybody wanting a particular local hour should set
        // euclid.modules.emm.backup.schedule accordingly, and remember it drifts with DST.
        constexpr auto kDefaultBackupSchedule = "0 1 * * *";
        // Only reached when the configuration file says nothing, which the shipped ones all do -
        // see "backup" under euclid.modules.emm. Kept per-platform anyway, because a default that
        // is only right on Linux is a Windows installation writing to a path that cannot exist.
#ifdef _WIN32
        constexpr auto kDefaultBackupDirectory = R"(C:\Program Files\euclid\data\backup)";
#else
        constexpr auto kDefaultBackupDirectory = "/usr/local/euclid/data/backup";
#endif
        constexpr long kDefaultBackupKeep = 7;

        // Whether a backup takes the bulk data too - queue and topic messages, object records -
        // or only the configuration around it. Off by default: that data is millions of documents
        // on a busy installation (7 M queue messages, 11 M object records on the dev one), mostly
        // in flight, and an object record restored without the file under data/esm it describes
        // restores nothing. The configuration is what nobody can recreate.
        constexpr bool kDefaultBackupFull = false;

        // Which modules a backup covers, and whether its key material comes with it.
        //
        // Everything, when a passphrase is configured. Without one, everything except ekm: an ekm
        // export carries key material base64-encoded rather than encrypted (see handleExport), so
        // writing one unencrypted every night would leave the installation's keys lying in a file
        // on the same host as the data they protect. Refusing to back ekm up is the lesser harm,
        // and it is said out loud rather than left to be discovered at restore time.
        //
        // emo with its configuration only - the alert rules and saved dashboards. Its metric rows
        // and alert history are left out by writeExport() for every backup (ModuleExportSpec::
        // history): 3 M samples that are rebuilt by simply running. "export" still takes them.
        std::vector<std::string> backupModules(const bool haveKey) {
            std::vector<std::string> modules;
            for (const auto &name: moduleExportSpecs() | std::views::keys) {
                if (!haveKey && name == "ekm") continue;
                modules.emplace_back(name);
            }
            std::ranges::sort(modules);
            return modules;
        }

        // Keeps the newest `keep` runs and removes the rest, in every scope's directory.
        //
        // A backup that runs every night and is never pruned fills the disk it is protecting, and
        // does it silently - which is the failure mode where the backup itself takes the
        // installation down. Named by timestamp, so lexicographic order is chronological.
        //
        // An account or namespace directory left empty goes too: it is one deleted since, whose
        // last backups have just aged out.
        void pruneBackups(const std::filesystem::path &directory, const long keep) {

            if (keep <= 0) return;

            std::error_code ec;
            const auto files = ListBackups(directory, ec);
            if (ec) return;

            std::set<std::filesystem::path> touched;
            for (const auto &path: BackupPathsToRemove(files, keep)) {
                std::error_code removeEc;
                std::filesystem::remove(path, removeEc);
                if (removeEc) {
                    log_warning << "EMM backup could not remove an old archive, path: " << path.string()
                                << ", error: " << removeEc.message();
                } else {
                    log_info << "EMM backup removed an old archive, path: " << path.string();
                    touched.insert(path.parent_path());
                }
            }

            // Deepest first, so a namespace directory going empty can take its account's with it.
            // remove() refuses a directory that is not empty, which is the whole check.
            for (auto dir: touched) {
                while (dir != directory && dir.parent_path() != dir) {
                    std::error_code removeEc;
                    if (!std::filesystem::is_empty(dir, removeEc) || removeEc) break;
                    if (!std::filesystem::remove(dir, removeEc) || removeEc) break;
                    dir = dir.parent_path();
                }
            }
        }

        // Whether a backup is being written right now - the nightly one or one asked for with
        // create-backup. One at a time: two would read the same collections twice over and write
        // the same directory, and a second one asked for while the first runs adds nothing to it.
        std::atomic_bool gBackupRunning{false};

        // Holds gBackupRunning for as long as it lives, if it was free.
        class BackupSlot {
        public:
            BackupSlot() : _held(!gBackupRunning.exchange(true)) {}
            ~BackupSlot() { if (_held) gBackupRunning = false; }
            BackupSlot(const BackupSlot &) = delete;
            BackupSlot &operator=(const BackupSlot &) = delete;
            [[nodiscard]] bool held() const { return _held; }
        private:
            bool _held;
        };

        // The UTC time a backup's files are named with, ':' made '-' so it is a valid file name.
        std::string backupStamp() {
            auto stamp = Core::DateTimeUtils::ToISO8601(std::chrono::system_clock::now()).substr(0, 19);
            std::ranges::replace(stamp, ':', '-');
            return stamp;
        }

        // One scope's file of one backup: export, write, zip. Returns the archive's size.
        //
        // @throws std::exception if it cannot be written; the half-written payload is removed.
        std::uintmax_t writeScopeBackup(const std::filesystem::path &root, const BackupScope &scope,
                                        const std::string &safeStamp, const std::vector<std::string> &modules,
                                        const bool full, const std::string &passphrase) {

            const auto directory = BackupScopeDirectory(root, scope);
            std::error_code ec;
            std::filesystem::create_directories(directory, ec);
            if (ec) throw std::runtime_error("cannot create " + directory.string() + ": " + ec.message());

            // Written next to the archive rather than in /tmp, so a backup never half-succeeds
            // because two filesystems disagree about space - and named .json so a reader can tell
            // an archive being built from one that is finished.
            const auto archive = directory / (kBackupPrefix + safeStamp + kBackupSuffix);
            const auto payload = directory / (kBackupPrefix + safeStamp + kBackupPayloadSuffix);

            {
                std::ofstream out(payload, std::ios::binary | std::ios::trunc);
                if (!out) throw std::runtime_error("cannot write " + payload.string());
                // Streamed straight into the file, so a backup costs a document's worth of memory
                // rather than the database's. Should it fail part-way, the half-written payload goes
                // with it - retention only ever removes finished archives.
                try {
                    writeExport(out, modules, full, passphrase, "", &scope);
                    out.flush();
                    if (!out) throw std::runtime_error("write failed (disk full?)");
                } catch (...) {
                    out.close();
                    std::filesystem::remove(payload, ec);
                    throw;
                }
            }

            Core::ZipUtils::Zip(payload.string(), archive.string());
            std::filesystem::remove(payload, ec);

            const auto size = std::filesystem::file_size(archive, ec);
            return ec ? 0 : size;
        }

        // One backup: export the configuration (and the bulk data, if backup.full) one file per
        // scope (see BackupScope), zip each, prune what they replaced. `safeStamp` names the files
        // (see backupStamp) - the same name in every directory, which is what makes them one run;
        // `fullOverride` replaces backup.full for this one run.
        //
        // Runs on the scheduler's own thread, or create-backup's, so nothing here may throw - an
        // exception escaping a scheduled task takes the thread and every other task with it. The
        // caller holds a BackupSlot.
        void runBackup(const std::string &safeStamp, const std::optional<bool> fullOverride) {

            try {
                const auto &configuration = Core::Configuration::instance();
                const auto directory = std::filesystem::path(
                        configuration.getOr<std::string>("euclid.modules.emm.backup.directory", kDefaultBackupDirectory));
                const auto passphrase = configuration.getOr<std::string>("euclid.modules.emm.backup.passphrase", "");
                const auto keep = configuration.getOr<long>("euclid.modules.emm.backup.keep", kDefaultBackupKeep);

                std::error_code ec;
                std::filesystem::create_directories(directory, ec);
                if (ec) {
                    log_error << "EMM backup could not create its directory, path: " << directory.string()
                              << ", error: " << ec.message();
                    return;
                }

                const auto modules = backupModules(!passphrase.empty());
                auto full = fullOverride.value_or(configuration.getOr<bool>("euclid.modules.emm.backup.full", kDefaultBackupFull));
                if (full && !passphrase.empty()) {
                    // An encrypted export is sealed in one piece, in memory (see writeExport), and
                    // the bulk data is what does not fit there. Configuration only, then - a
                    // smaller backup than asked for beats the one that takes EMM down at 03:00.
                    log_warning << "EMM backup: euclid.modules.emm.backup.full is ignored when a passphrase is set "
                                << "- an encrypted backup is built in memory; backing up configuration only";
                    full = false;
                }
                const auto started = std::chrono::steady_clock::now();
                const auto scopes = backupScopes(modules);

                // One scope failing costs that scope's file, not the others': a namespace whose
                // directory cannot be written is no reason to leave every other one without a backup.
                std::size_t written = 0;
                std::size_t failed = 0;
                std::uintmax_t bytes = 0;
                for (const auto &scope: scopes) {
                    try {
                        bytes += writeScopeBackup(directory, scope, safeStamp, modules, full, passphrase);
                        ++written;
                    } catch (const std::exception &e) {
                        ++failed;
                        log_error << "EMM backup could not write a scope, accountId: " << scope.accountId
                                  << ", namespace: " << scope.namespaceName << ", error: " << e.what();
                    }
                }

                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - started);
                log_info << "EMM backup written, directory: " << directory.string()
                         << ", name: " << kBackupPrefix << safeStamp << kBackupSuffix
                         << ", files: " << written
                         << ", failed: " << failed
                         << ", modules: " << modules.size()
                         << ", full: " << (full ? "yes" : "no")
                         << ", encrypted: " << (passphrase.empty() ? "no" : "yes")
                         << ", bytes: " << bytes
                         << ", duration: " << elapsed.count() << "ms";

                pruneBackups(directory, keep);

            } catch (const std::exception &e) {
                // Caught rather than allowed out: this runs on a scheduler thread shared with every
                // other periodic task in this process.
                log_error << "EMM backup failed, error: " << e.what();
            } catch (...) {
                log_error << "EMM backup failed with an unknown error";
            }
        }

        // The nightly run. Skipped, and said so, if a backup asked for with create-backup is still
        // being written - it is the same backup, only a little earlier.
        void runScheduledBackup() {
            const BackupSlot slot;
            if (!slot.held()) {
                log_warning << "EMM backup: the scheduled backup is skipped, another backup is still being written";
                return;
            }
            runBackup(backupStamp(), std::nullopt);
        }

    }// namespace

    // A backup now, rather than at the next scheduled time - before an upgrade, say, or to check
    // that the backup works at all.
    //
    // Answered at once, not when the backup is done: with backup.full it reads every message and
    // object record there is, which takes longer than any client should hold a request open. The
    // answer names the archives it will write - one name, in every scope's directory; list-backups
    // shows each incomplete while it is written, and complete once it is. 409 if a backup is already running.
    //
    // "full" (optional) replaces backup.full for this one backup, and is dropped the same way
    // when a passphrase is set. The rest - directory, passphrase, retention - is the configured
    // backup's, so what this writes is exactly what the nightly run would.
    static response<string_body> handleCreateBackup(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "create-backup");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        std::optional<bool> full;
        if (!req.body().empty()) {
            boost::system::error_code parseEc;
            const auto jv = boost::json::parse(req.body(), parseEc);
            if (parseEc || !jv.is_object()) {
                return EmmServer::ErrorResponse(req, status::bad_request, "request body must be a JSON object");
            }
            if (const auto *value = jv.as_object().if_contains("full")) {
                if (!value->is_bool()) {
                    return EmmServer::ErrorResponse(req, status::bad_request, R"("full" must be true or false)");
                }
                full = value->as_bool();
            }
        }

        auto slot = std::make_shared<BackupSlot>();
        if (!slot->held()) {
            return EmmServer::ErrorResponse(req, status::conflict, "a backup is already being written; see list-backups");
        }

        const auto &configuration = Core::Configuration::instance();
        const auto directory = std::filesystem::path(
                configuration.getOr<std::string>("euclid.modules.emm.backup.directory", kDefaultBackupDirectory));
        const auto passphrase = configuration.getOr<std::string>("euclid.modules.emm.backup.passphrase", "");
        const bool effectiveFull = passphrase.empty() &&
                                   full.value_or(configuration.getOr<bool>("euclid.modules.emm.backup.full", kDefaultBackupFull));
        const auto stamp = backupStamp();
        const auto name = kBackupPrefix + stamp + kBackupSuffix;

        log_info << "EMM backup requested, user: " << auth.user->userId << ", archive: " << name;

        // Detached: the slot travels with the thread and is let go when the backup ends, however
        // it ends. Nothing waits for it - a process shutting down mid-backup leaves the payload,
        // which list-backups then shows as incomplete.
        try {
            std::thread([slot, stamp, full] { runBackup(stamp, full); }).detach();
        } catch (const std::system_error &e) {
            return EmmServer::ErrorResponse(req, status::internal_server_error, std::string("cannot start the backup: ") + e.what());
        }

        return EmmServer::JsonResponse(req, status::accepted, boost::json::serialize(boost::json::object{
                                                                      // The same file name in the backup directory, in
                                                                      // each account's and in each namespace's.
                                                                      {"name", name},
                                                                      {"directory", directory.string()},
                                                                      {"startedAt", BackupStartedAt(name)},
                                                                      {"full", effectiveFull},
                                                                      {"encrypted", !passphrase.empty()},
                                                              }));
    }

    // What the nightly backup has written, and how it is set up to write the next one.
    //
    // Answered from the directory rather than from a record the backup keeps, because the
    // directory is what a restore will have to work with - and a backup killed part-way writes no
    // record, only the payload it never zipped, which is listed here as incomplete.
    //
    // Note that the directory is this EMM process's own: on an installation whose manager runs on
    // several hosts it lists the backups on the host EMM runs on.
    static response<string_body> handleListBackups(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "list-backups");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        const auto &configuration = Core::Configuration::instance();
        const auto directory = std::filesystem::path(
                configuration.getOr<std::string>("euclid.modules.emm.backup.directory", kDefaultBackupDirectory));
        const auto passphrase = configuration.getOr<std::string>("euclid.modules.emm.backup.passphrase", "");

        std::error_code ec;
        const auto files = ListBackups(directory, ec);
        if (ec) {
            return EmmServer::ErrorResponse(req, status::internal_server_error,
                                            "cannot read the backup directory " + directory.string() + ": " + ec.message());
        }

        boost::json::array backups;
        for (const auto &file: files) {
            backups.push_back(boost::json::object{
                    {"name", file.name},
                    {"path", file.path.string()},
                    // Which scope the file holds, from the directory it is in; both empty for the
                    // top one, the namespace empty for an account's own.
                    {"accountId", file.accountId},
                    {"namespace", file.namespaceName},
                    {"startedAt", file.startedAt},
                    {"modified", Core::DateTimeUtils::ToISO8601(file.modified)},
                    {"size", file.size},
                    {"complete", file.complete},
            });
        }

        return EmmServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                                                {"directory", directory.string()},
                                                                {"enabled", configuration.getOr<bool>("euclid.modules.emm.backup.enabled", true)},
                                                                {"schedule", configuration.getOr<std::string>("euclid.modules.emm.backup.schedule", kDefaultBackupSchedule)},
                                                                {"keep", configuration.getOr<long>("euclid.modules.emm.backup.keep", kDefaultBackupKeep)},
                                                                // What the next one will take: full is dropped when a
                                                                // passphrase is set (see runBackup).
                                                                {"full", passphrase.empty() && configuration.getOr<bool>("euclid.modules.emm.backup.full", kDefaultBackupFull)},
                                                                {"encrypted", !passphrase.empty()},
                                                                {"backups", std::move(backups)},
                                                        }));
    }

    EmmServer::EmmServer(std::string socketPath, const int threads) : HttpActionServer("EMM", std::move(socketPath), threads) {

        const auto &configuration = Core::Configuration::instance();
        if (!configuration.getOr<bool>("euclid.modules.emm.backup.enabled", true)) {
            log_info << "EMM backup is disabled";
            return;
        }

        const auto schedule = configuration.getOr<std::string>("euclid.modules.emm.backup.schedule", kDefaultBackupSchedule);
        if (configuration.getOr<std::string>("euclid.modules.emm.backup.passphrase", "").empty()) {
            // Said once at start-up rather than nightly, and said plainly: a restore from these
            // archives will not bring the key store back, and anything ESS encrypted under one of
            // its keys stays unreadable.
            log_warning << "EMM backup has no passphrase configured (euclid.modules.emm.backup.passphrase), "
                        << "so ekm is excluded: its export carries key material in the clear. "
                        << "A restore from these archives will not recover encryption keys.";
        }

        auto &scheduler = Core::Scheduler::instance();
        scheduler.Start();
        try {
            _backupTaskId = scheduler.ScheduleCron(kBackupTaskName, runScheduledBackup, schedule);
            log_info << "EMM backup scheduled, cron: '" << schedule << "' (UTC), directory: " << configuration.getOr<std::string>("euclid.modules.emm.backup.directory", kDefaultBackupDirectory) << ", keep: " << configuration.getOr<long>("euclid.modules.emm.backup.keep", kDefaultBackupKeep);
        } catch (const std::exception &e) {
            // A cron expression nobody can parse is a backup that silently never runs, which is
            // the one way a backup fails that you only find out about when you need it.
            log_error << "EMM backup not scheduled - cannot parse euclid.modules.emm.backup.schedule '"
                      << schedule << "': " << e.what();
        }
    }

    EmmServer::~EmmServer() {
        if (!_backupTaskId.empty()) std::ignore = Core::Scheduler::instance().Cancel(_backupTaskId);
    }

    response<string_body> EmmServer::DispatchAction(const request<string_body> &req) {
        return dispatch(req);
    }

}// namespace Euclid::EMM