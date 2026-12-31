// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// C++ includes
#include <chrono>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <thread>
#include <vector>

// C++ includes
#include <mutex>
#include <set>

// Euclid includes
#include <EapServer.h>
#include <EgressPermits.h>
#include <EgressStore.h>
#include <PlatformStore.h>
#include <euclid/core/UuidUtils.h>
#include <euclid/database/Database.h>
#include <bsoncxx/builder/basic/array.hpp>
#include <bsoncxx/builder/basic/document.hpp>
#include <bsoncxx/builder/basic/kvp.hpp>
#include <mongocxx/options/index.hpp>
#include <euclid/core/ApplicationLaunch.h>
#include <euclid/core/Configuration.h>
#include <euclid/core/CronExpression.h>
#include <euclid/core/CryptoUtils.h>
#include <euclid/core/DateTimeUtils.h>
#include <euclid/core/JwtUtils.h>
#include <euclid/core/DirUtils.h>
#include <euclid/core/ErnUtils.h>
#include <euclid/core/SystemUtils.h>
#include <euclid/core/monitoring/MetricEventBus.h>
#include <euclid/core/monitoring/MonitoringTimer.h>
#include <euclid/database/entity/RuntimeName.h>
#include <euclid/database/entity/eam/User.h>
#include <euclid/database/entity/eap/ApplicationIdentity.h>
#include <euclid/database/EventBus.h>
#include <euclid/database/entity/eag/Route.h>
#include <euclid/database/entity/ekv/Table.h>
#include <euclid/database/entity/eap/Infrastructure.h>
#include <euclid/database/entity/eap/InfrastructureApply.h>
#include <euclid/database/entity/eqs/Queue.h>
#include <euclid/database/entity/ens/Topic.h>
#include <euclid/database/entity/eam/Role.h>
#include <fstream>
#include <sstream>
#include <euclid/database/entity/esm/Bucket.h>
#include <euclid/database/entity/esm/Object.h>

namespace Euclid::EAP {

    namespace {
        constexpr auto kServiceTimer = "eap-service-time";
        constexpr auto kServiceCounter = "eap-service-count";

        // The bucket artifacts are deployed from. "apps" because that is the name the documented
        // workflow has always created by hand (examples/applications/README.md): an installation
        // that already made one finds it here rather than being given a second bucket under another
        // name, and every command in that documentation goes on working unchanged.
        constexpr auto kDefaultApplicationBucket = "apps";
    }// namespace

    using Database::Entity::EAP::Application;
    using Database::Entity::EAP::ApplicationState;
    using Database::Entity::EAP::ApplicationStateToString;
    using Database::Entity::EAP::Runtime;
    using Database::Entity::EAP::RuntimeFromString;
    using Database::Entity::EAP::RuntimeToString;
    using Database::Entity::EAP::RedeployRefusal;
    using Database::Entity::EAP::VersionFromArtifactName;

    // ── Helpers ──────────────────────────────────────────────────────────────

    namespace {

        struct AuthResult {
            std::optional<Database::Entity::EAM::User> user;
            bool tokenExpired{false};
            std::string denialReason;
            // The subject verified but names nobody this installation knows - distinct from a
            // credential that did not verify, which is what unauthorized() would otherwise report.
            bool unknownSubject{false};
        };

        std::string stringField(const boost::json::object &obj, const std::string &key, const std::string &fallback = "") {
            if (const auto *v = obj.if_contains(key); v && v->is_string()) return v->as_string().c_str();
            return fallback;
        }

        long longField(const boost::json::object &obj, const std::string &key, const long fallback = 0) {
            if (const auto *v = obj.if_contains(key); v && v->is_number()) return v->to_number<long>();
            return fallback;
        }

        double doubleField(const boost::json::object &obj, const std::string &key, const double fallback = 0.0) {
            if (const auto *v = obj.if_contains(key); v && v->is_number()) return v->to_number<double>();
            return fallback;
        }

        bool boolField(const boost::json::object &obj, const std::string &key, const bool fallback = false) {
            if (const auto *v = obj.if_contains(key); v && v->is_bool()) return v->as_bool();
            return fallback;
        }

        // Puts a cron expression on an application, or returns why it cannot go there.
        //
        // @par
        // An expression that does not parse is refused here, at the moment somebody typed it, and
        // not at the moment it was due - which would be hours later, in the manager's log, on a job
        // whose owner had long since gone home believing it was scheduled.
        //
        // @par
        // On success the next occurrence is computed and kept with it. That is what decides a
        // schedule set at noon is next due tonight rather than overdue since midnight, and it means
        // the only thing the manager ever has to ask is whether that instant has passed.
        std::optional<std::string> applySchedule(Application &application, const std::string &requested) {
            if (requested.empty()) {
                application.schedule.clear();
                application.nextRunAt = {};
                return std::nullopt;
            }
            try {
                const Core::CronExpression cron(requested);
                application.nextRunAt = cron.Next(std::chrono::system_clock::now());
            } catch (const std::exception &e) {
                return "schedule '" + requested + "' is not a valid cron expression: " + e.what();
            }
            application.schedule = requested;
            return std::nullopt;
        }

        // What an artifact lookup found: the object once ESM has finished with it, or the fact
        // that it is still being processed - two different answers that used to be indistinguish-
        // able, and the second one told a lie.
        struct ArtifactLookup {
            std::optional<Database::Entity::ESM::Object> object;
            bool pending{false};
        };

        // Reads an artifact out of a bucket, waiting out the window in which ESM has accepted an
        // upload but has not finished with it.
        //
        // A multipart "complete-upload" marks the object UPLOADED and returns immediately, leaving
        // the *previous* build's md5Sum and internal file on the row until a background pass
        // assembles the parts, hashes them and advances it to COMPLETED (modules/esm/src/
        // EsmServer.cpp:1189-1306). A redeploy that arrives inside that window therefore compared
        // the new build against its own predecessor's checksum, concluded that nothing would
        // change, and refused - which is exactly why a first redeploy failed and an identical
        // second one, a moment later, went through.
        //
        // Waiting rather than skipping the comparison: the assembled file is also what euclid-mgr
        // copies when it restarts the pool, so going ahead before COMPLETED could put the previous
        // build on disk under the new version's name. An artifact that is not there at all is not
        // waited for - create-upload seeds the row before the first part arrives, so a missing row
        // means a key nobody is uploading to, and a typo should be answered now rather than in
        // half a minute.
        //
        // The bound stays well inside the clients' own request timeouts (the RUI aborts at 15 s),
        // so a wait that does expire produces this module's explanation rather than their generic
        // network error. A JAR settles in well under a second; only something very large runs out,
        // and for that "try again shortly" is the honest answer.
        ArtifactLookup findSettledArtifact(const std::string &bucketErn, const std::string &key) {
            using Database::Entity::ESM::ObjectStatus;
            constexpr auto kSettleWait = std::chrono::seconds(10);
            constexpr auto kPollInterval = std::chrono::milliseconds(100);

            const auto esmRepository = Database::RepositoryFactory::instance().esmRepository();
            const auto deadline = std::chrono::steady_clock::now() + kSettleWait;

            ArtifactLookup result;
            for (;;) {
                auto object = esmRepository->findObjectByBucketAndKey(bucketErn, key);
                if (!object.has_value()) return result;

                // Only the three states of an upload in flight are waited for. Anything else is
                // taken as it stands, including the UNKNOWN of a row written before objects
                // carried a status - refusing those would strand every application deployed from
                // one of them.
                const auto status = object->status;
                if (status != ObjectStatus::CREATED && status != ObjectStatus::UPLOADING && status != ObjectStatus::UPLOADED) {
                    result.object = std::move(object);
                    result.pending = false;
                    return result;
                }

                result.pending = true;
                if (std::chrono::steady_clock::now() >= deadline) return result;
                std::this_thread::sleep_for(kPollInterval);
            }
        }

        // Whether the bytes an artifact's recorded checksum was taken over are still on disk.
        //
        // An ESM object is two things: a row in the database and a file under the storage
        // directory. The row outlives the file whenever the file is removed from under it - tidied
        // by hand, lost with a volume restored from a backup taken at another moment, left behind
        // by a data directory that moved - and it goes on reporting the checksum of bytes that are
        // no longer anywhere.
        //
        // Read from ESM's own directory, the same key and the same lookup the manager uses when it
        // materialises an artifact for a pool: the modules of an installation run beside each other
        // on the host that holds its storage, so this is the same disk ESM wrote to.
        bool artifactBytesOnDisk(const Database::Entity::ESM::Object &object) {

            // Nothing recorded to look for, which is the same answer as a file that is not there:
            // there are no bytes this checksum can be said to describe.
            if (object.internalName.empty()) return false;

#ifdef _WIN32
            constexpr auto kDefaultStorageDir = R"(C:\Program Files\euclid\data\esm)";
#else
            constexpr auto kDefaultStorageDir = "/usr/local/euclid/data/esm";
#endif
            const auto storageDir = Core::Configuration::instance().getOr<std::string>("euclid.modules.esm.data-dir", kDefaultStorageDir);

            // Wherever ESM put it: objects written since the storage was fanned out live a couple
            // of directories down, older ones are still flat - see Core::DirUtils.
            std::error_code ec;
            // Under the storage directory ESM recorded on the object, when it spread it over several
            // (euclid.modules.esm.storage-dirs); empty is the data directory.
            const std::filesystem::path root = object.internalDir.empty() ? std::filesystem::path(storageDir) : std::filesystem::path(object.internalDir);
            return std::filesystem::exists(Core::DirUtils::FindFilePath(root, object.internalName), ec);
        }

        // The message for an artifact whose upload has not settled, kept in one place so all three
        // handlers say the same thing.
        std::string artifactPendingMessage(const std::string &artifactKey) {
            return "The artifact '" + artifactKey + "' is still being assembled by ESM. Its checksum is not known yet, "
                   "so deploying it now could put the previous build on disk. Try again in a moment.";
        }

        std::vector<std::string> stringArray(const boost::json::object &obj, const std::string &key) {
            std::vector<std::string> result;
            if (const auto *v = obj.if_contains(key); v && v->is_array()) {
                for (const auto &element: v->as_array()) {
                    if (element.is_string()) result.emplace_back(element.as_string().c_str());
                }
            }
            return result;
        }

        std::map<std::string, std::string> stringMap(const boost::json::object &obj, const std::string &key) {
            std::map<std::string, std::string> result;
            if (const auto *v = obj.if_contains(key); v && v->is_object()) {
                for (const auto &[name, value]: v->as_object()) {
                    if (value.is_string()) result[std::string(name)] = value.as_string().c_str();
                }
            }
            return result;
        }

        // An application's placement labels, checked rather than read the way stringMap() reads
        // environment: a label silently dropped is a constraint silently dropped, and an empty set
        // of them is what turns a node application back into one the manager runs itself.
        //
        // @return an explanation, if the field is present and not a flat object of non-empty strings.
        std::optional<std::string> nodeLabelsField(const boost::json::object &obj, std::map<std::string, std::string> &labels) {
            const auto *v = obj.if_contains("nodeLabels");
            if (v == nullptr || v->is_null()) return std::nullopt;
            if (!v->is_object()) return "nodeLabels must be an object of key/value strings";
            std::map<std::string, std::string> result;
            for (const auto &[key, value]: v->as_object()) {
                if (key.empty()) return "nodeLabels: a label needs a key";
                if (!value.is_string() || value.as_string().empty()) {
                    return "nodeLabels: label '" + std::string(key) + "' needs a non-empty string value";
                }
                result[std::string(key)] = value.as_string().c_str();
            }
            labels = std::move(result);
            return std::nullopt;
        }

        // The manager publishes each module's live instances, so an application's *observed* state
        // is read from there rather than stored - the definition only ever carries what it should
        // be, which is why nothing here is written back into eap_application.
        //
        // Each instance is reported with the HTTP port the manager gave it, because that is the
        // only way anything outside can reach an application's own web interface: the ports are
        // handed out at spawn time and change as the pool scales, so they cannot be configured
        // anywhere. An API gateway in front of an application - euclid's own (see the eag module)
        // or an external one - discovers its backends from exactly this.
        // By the name the application runs under, not the one it is defined under: the module rows
        // are the manager's, and it registers each pool under Entity::EAP::RuntimeName().
        // The pool behind one application, read in a single pass: the endpoints its running
        // instances serve, and what the pool as a whole is doing.
        struct ApplicationPool {
            boost::json::array endpoints;
            std::string state;
        };

        // `state` is deliberately not "does it have an endpoint". That question has two answers and
        // folds the six module states that are not RUNNING into "STOPPED" - so an application
        // crashing on startup reads exactly like one somebody stopped on purpose, in the listing
        // where it is looked for. The states are EMM's own (Entity::ModuleState), so an instance row
        // on the details page and the application's state above it finally say the same word.
        //
        // Ranked rather than counted: a pool with one instance serving and one dead is RUNNING,
        // because what a caller asks this for is whether the application answers. CRASHED comes
        // next, being the state that does not resolve itself, and the ones on their way up or down
        // after it, because they do.
        ApplicationPool applicationPool(const std::string &runtimeName) {

            using State = Database::Entity::ModuleState;

            ApplicationPool pool;
            bool crashed = false;
            bool oomKilled = false;
            bool starting = false;
            bool stopping = false;

            for (const auto &module: Database::RepositoryFactory::instance().emmRepository()->findAll()) {
                if (module.name != runtimeName) continue;
                for (const auto &instance: module.instances) {
                    if (instance.state == State::RUNNING) {
                        pool.endpoints.push_back(boost::json::object{
                                {"instanceId", instance.instanceId},
                                {"pid", instance.pid},
                                {"host", instance.host},
                                {"httpPort", instance.httpPort}});
                    } else if (instance.state == State::CRASHED) {
                        crashed = true;
                    } else if (instance.state == State::OOM_KILLED) {
                        oomKilled = true;
                    } else if (instance.state == State::STARTING || instance.state == State::RESTARTING
                               || instance.state == State::PENDING_RESTART) {
                        starting = true;
                    } else if (instance.state == State::STOPPING) {
                        stopping = true;
                    }
                    // STOPPED and UNKNOWN are a slot the manager is holding and nothing more. An
                    // application whose every slot is one of those is stopped, which is what the
                    // fallback below says.
                }
            }

            // OOM_KILLED before CRASHED: of the two it is the one with a known remedy - a higher
            // memoryLimitMb, or a host with room - and the one restarting will not fix.
            pool.state = !pool.endpoints.empty() ? "RUNNING"
                         : oomKilled             ? "OOM_KILLED"
                         : crashed               ? "CRASHED"
                         : starting              ? "STARTING"
                         : stopping              ? "STOPPING"
                                                 : "STOPPED";
            return pool;
        }

        boost::json::array applicationEndpoints(const std::string &runtimeName) {
            return applicationPool(runtimeName).endpoints;
        }

        // The identity an application runs as, when the caller did not name one of their own.
        //
        // A technical principal rather than a person: no password, no login (see
        // Entity::EAM::User::loginEnabled), one access key. That key is the whole of what the
        // application can do - it signs the calls it makes, and euclid attributes them to this
        // principal instead of to whoever happened to deploy it. Nobody has to hand an application
        // a human's credentials, and nothing an application leaks is a person's.
        //
        // Built from the runtime name rather than the bare id, because an EAM userId is unique
        // across the installation: two namespaces each deploying a "billing" would otherwise be
        // handed the same principal, and the second deployment would rewrite the first's grants.
        std::string technicalUserId(const std::string &runtimeName) {
            return "app-" + runtimeName;
        }

        // Turns the bucket and queue names a caller deployed the application with into the ERNs the
        // storage and queueing modules check against. Names are what an operator has in hand;
        // ERNs are what a grant has to be written in, since a name is only unique within an
        // account and namespace.
        //
        // Returns std::nullopt on the first name that does not resolve, so a typo is reported at
        // deployment rather than becoming an application that is quietly denied at run time.
        //
        // Resolved in the account and namespace the application is being deployed into - the same
        // one its technical user is granted and runs in - so a name means the deployer's own
        // resource rather than whoever else in the installation has a bucket or queue called that.
        std::optional<std::vector<std::string> > resolveResources(const std::string &accountId, const std::string &nameSpace,
                                                                  const std::vector<std::string> &buckets, const std::vector<std::string> &queues,
                                                                  const std::vector<std::string> &topics, const std::vector<std::string> &secrets,
                                                                  std::string &unresolved) {

            std::vector<std::string> resources;

            for (const auto &name: buckets) {
                const auto bucket = Database::RepositoryFactory::instance().esmRepository()->findBucketByName(accountId, nameSpace, name);
                if (!bucket.has_value()) {
                    unresolved = "bucket '" + name + "'";
                    return std::nullopt;
                }
                resources.push_back(bucket->ern);
            }

            for (const auto &name: queues) {
                const auto queue = Database::RepositoryFactory::instance().eqsRepository()->findQueueByName(accountId, nameSpace, name);
                if (!queue.has_value()) {
                    unresolved = "queue '" + name + "'";
                    return std::nullopt;
                }
                resources.push_back(queue->ern);
            }

            // Topics belong here for the same reason queues do: an application that publishes to
            // one needs it named, or its grant falls back to every resource in the account. They
            // were missing only because nothing asked for them until a manifest did.
            for (const auto &name: topics) {
                const auto topic = Database::RepositoryFactory::instance().ensRepository()->findTopicByName(accountId, nameSpace, name);
                if (!topic.has_value()) {
                    unresolved = "topic '" + name + "'";
                    return std::nullopt;
                }
                resources.push_back(topic->ern);
            }

            // Secrets, for the same reason and with one difference: an application reads a secret
            // by name, but ess:get-secret is resource-checked against the ERN the name resolves
            // to, so the grant has to carry ERNs like every other kind here. Resolved at deploy
            // rather than first read, which is what turns "the database credentials are not there"
            // from a crash in some application's startup into a deployment that was refused and
            // said which secret it could not find.
            for (const auto &name: secrets) {
                const auto secret = Database::RepositoryFactory::instance().essRepository()->findSecretByName(accountId, nameSpace, name);
                if (!secret.has_value()) {
                    unresolved = "secret '" + name + "'";
                    return std::nullopt;
                }
                resources.push_back(secret->ern);
            }
            return resources;
        }

        // ── Infrastructure, from the sidecar beside the artifact ─────────────
        //
        // An application declares what it needs in a `euclid/` folder of its own repository; the
        // files are merged and stored beside the artifact as `<application-id>.euclid.json`. This is
        // the side that reads it and makes the installation match - see
        // Database::Entity::EAP::Infrastructure for the schema and the access table.

        // What applying a declaration did, so the caller is told rather than left to diff it.
        // What applying a declaration did - or, on a dry run, would do.
        struct InfrastructurePlan {
            std::vector<std::string> created;
            // Existed untagged and is now recorded as this application's.
            std::vector<std::string> adopted;
            // Existed and had a declared setting changed: the ERN, and one line per change.
            std::vector<std::pair<std::string, std::vector<std::string> > > updated;
            std::vector<std::string> deleted;
            // No longer declared and not removed: the ERN, and why not.
            std::vector<std::pair<std::string, std::string> > kept;
            std::vector<std::string> granted;
            std::vector<std::string> revoked;
            // What the application owns afterwards, for the next reconcile to diff against.
            std::vector<std::string> owned;
            std::string error;
        };

        // How a declaration is applied.
        struct ApplyOptions {
            // Work out the plan and change nothing.
            bool dryRun = false;
            // Remove owned objects that are no longer declared, when they are empty.
            bool prune = true;
        };

        // Reads the sidecar, if there is one.
        //
        // Absent is not an error: an application that declares nothing is every application deployed
        // before this existed, and refusing those would make the feature a migration.
        std::optional<Database::Entity::EAP::Infrastructure::Declaration>
        readInfrastructure(const std::string &bucketErn, const std::string &applicationId, std::string &error) {

            const auto key = Database::Entity::EAP::Infrastructure::ObjectKey(applicationId);
            const auto object = Database::RepositoryFactory::instance().esmRepository()->findObjectByBucketAndKey(bucketErn, key);
            if (!object.has_value()) return std::nullopt;

            if (!artifactBytesOnDisk(*object)) {
                error = "declaration " + key + " has a row but no bytes on disk";
                return std::nullopt;
            }

#ifdef _WIN32
            constexpr auto kDefaultStorageDir = R"(C:\Program Files\euclid\data\esm)";
#else
            constexpr auto kDefaultStorageDir = "/usr/local/euclid/data/esm";
#endif
            const auto storageDir = Core::Configuration::instance().getOr<std::string>("euclid.modules.esm.data-dir", kDefaultStorageDir);
            const std::filesystem::path root = object->internalDir.empty() ? std::filesystem::path(storageDir) : std::filesystem::path(object->internalDir);
            const auto path = Core::DirUtils::FindFilePath(root, object->internalName);

            std::ifstream in(path, std::ios::binary);
            if (!in) {
                error = "declaration " + key + " could not be read";
                return std::nullopt;
            }
            std::ostringstream buffer;
            buffer << in.rdbuf();

            boost::json::value parsed;
            try {
                parsed = boost::json::parse(buffer.str());
            } catch (const std::exception &ex) {
                error = "declaration " + key + " is not JSON: " + ex.what();
                return std::nullopt;
            }

            auto read = Database::Entity::EAP::Infrastructure::Read(parsed);
            if (!read.error.empty()) {
                error = "declaration " + key + ": " + read.error;
                return std::nullopt;
            }

            // Refused rather than applied to whoever asked. A declaration that names another
            // application would have its resources recorded against this one, and this one's next
            // reconcile would delete them because they are recorded and not declared.
            if (const auto mismatch = Database::Entity::EAP::Infrastructure::Belongs(read.declaration, applicationId);
                !mismatch.empty()) {
                error = mismatch;
                return std::nullopt;
            }
            return read.declaration;
        }

        // The role one access level is granted through.
        //
        // A grant names a role, not a list of permissions, so each level in the access table needs
        // one. Created in the caller's own account the first time it is used and then reused, with
        // the permissions rewritten every time: the table is the definition, and a role left holding
        // yesterday's permissions would be a grant that quietly means something else.
        std::string accessRole(const std::string &accountId, const std::string &region,
                               const std::string &kind, const std::string &access) {

            // "queues" -> "queue", so the role reads as the thing rather than the section.
            auto singular = kind;
            if (singular.ends_with("s")) singular.pop_back();
            const auto name = "access-" + singular + "-" + access;

            const auto repository = Database::RepositoryFactory::instance().eamRepository();
            auto existing = repository->findRoleByName(accountId, name);

            Database::Entity::EAM::Role role = existing.value_or(Database::Entity::EAM::Role{});
            role.name = name;
            role.accountId = accountId;
            role.region = region;
            role.description = (access == Database::Entity::EAP::Infrastructure::kOwnAccess
                                        ? "Everything on a " + singular + " the application owns"
                                        : "Reach a " + singular + " somebody else owns, to " + access + " it")
                               + " - written by eap from an application's declaration";
            role.permissions = Database::Entity::EAP::Infrastructure::PermissionsFor(kind, access);

            const auto stored = repository->upsertRole(role);
            return stored.name;
        }

        // Whose a declaration is: an application, or a platform - the shared objects of a namespace
        // that no application owns. See PlatformStore.h.
        struct InfrastructureOwner {
            // What the owner tag says: an application's id, or "platform:<name>".
            std::string id;
            std::string accountId;
            std::string nameSpace;
            std::string region;
            // What it owned after the last apply, for this one to diff against.
            std::vector<std::string> recorded;
            bool isPlatform = false;

            static InfrastructureOwner Of(const Database::Entity::EAP::Application &application) {
                return {application.applicationId, application.accountId, application.nameSpace, application.region,
                        application.infrastructure, false};
            }
        };

        // Makes, adopts or updates one resource the application owns. Answers with its ERN, or empty
        // with plan.error set.
        //
        // The settings are applied to an existing object too, but only the ones the entry names -
        // see ApplyQueueSettings(). Without that, an existing queue never got the visibility its
        // file asked for, which is every queue declared before settings were read at all.
        std::string ensureOwnedResource(const Database::Entity::EAP::Infrastructure::Resource &resource,
                                        const InfrastructureOwner &owner,
                                        const Database::Entity::EAP::Infrastructure::Declaration &declaration,
                                        const ApplyOptions &options, InfrastructurePlan &plan) {

            namespace Infra = Database::Entity::EAP::Infrastructure;
            const auto &factory = Database::RepositoryFactory::instance();
            const auto &accountId = owner.accountId;
            const auto &nameSpace = owner.nameSpace;
            const auto &applicationId = owner.id;

            // The decision every kind shares: make it, keep it, adopt it, or refuse.
            const auto decide = [&](const bool exists, const std::map<std::string, std::string> &tags,
                                    const std::string &ern, const std::vector<std::string> &changes) -> std::optional<Infra::Claim> {
                const auto claim = Infra::ClaimOn(exists, tags, applicationId);
                if (claim == Infra::Claim::Clash) {
                    plan.error = resource.kind.substr(0, resource.kind.size() - 1) + " '" + resource.name + "' is owned by '"
                                 + tags.at(Infra::kOwnerTag) + "'; an application owns an object or uses it, and this one is somebody else's";
                    return std::nullopt;
                }
                if (claim == Infra::Claim::Create) plan.created.push_back(ern);
                if (claim == Infra::Claim::Adopt) plan.adopted.push_back(ern);
                if (exists && !changes.empty()) plan.updated.emplace_back(ern, changes);
                return claim;
            };

            if (resource.kind == "queues") {
                // Resolved first: the ERN of a dead letter queue named in this same declaration is
                // known before it exists, and one named from elsewhere has to be there already.
                std::string deadLetterQueueErn;
                if (const auto *dlq = resource.settings.if_contains("deadLetterQueue"); dlq != nullptr && dlq->is_string()) {
                    const auto dlqName = std::string(dlq->as_string());
                    const auto declared = std::ranges::any_of(declaration.creates, [&](const auto &other) {
                        return other.kind == "queues" && other.name == dlqName;
                    });
                    if (declared) {
                        deadLetterQueueErn = Core::createEqsQueueErn(accountId, nameSpace, dlqName);
                    } else if (const auto found = factory.eqsRepository()->findQueueByName(accountId, nameSpace, dlqName)) {
                        deadLetterQueueErn = found->ern;
                    } else {
                        plan.error = "queue '" + resource.name + "' names a dead letter queue '" + dlqName
                                     + "' that is neither declared here nor exists";
                        return {};
                    }
                }

                const auto found = factory.eqsRepository()->findQueueByName(accountId, nameSpace, resource.name);
                Database::Entity::EQS::Queue queue = found.value_or(Database::Entity::EQS::Queue{});
                if (!found.has_value()) {
                    queue.name = resource.name;
                    queue.ern = Core::createEqsQueueErn(accountId, nameSpace, resource.name);
                    queue.region = owner.region;
                    queue.accountId = accountId;
                    queue.nameSpace = nameSpace;
                    queue.owner = "eap";
                    queue.created = std::chrono::system_clock::now();
                }
                const auto changes = Infra::ApplyQueueSettings(queue, resource.settings, deadLetterQueueErn);
                const auto claim = decide(found.has_value(), queue.tags, queue.ern, changes);
                if (!claim.has_value()) return {};

                if (!options.dryRun && (*claim != Infra::Claim::Mine || !changes.empty())) {
                    queue.tags[Infra::kOwnerTag] = applicationId;
                    queue.modified = std::chrono::system_clock::now();
                    std::ignore = factory.eqsRepository()->upsertQueue(queue);
                }
                return queue.ern;
            }

            if (resource.kind == "topics") {
                const auto found = factory.ensRepository()->findTopicByName(accountId, nameSpace, resource.name);
                Database::Entity::ENS::Topic topic = found.value_or(Database::Entity::ENS::Topic{});
                if (!found.has_value()) {
                    topic.name = resource.name;
                    topic.ern = Core::createEnsTopicErn(accountId, nameSpace, resource.name);
                    topic.region = owner.region;
                    topic.accountId = accountId;
                    topic.nameSpace = nameSpace;
                    topic.owner = "eap";
                    topic.created = std::chrono::system_clock::now();
                }
                const auto changes = Infra::ApplyTopicSettings(topic, resource.settings);
                const auto claim = decide(found.has_value(), topic.tags, topic.ern, changes);
                if (!claim.has_value()) return {};

                if (!options.dryRun && (*claim != Infra::Claim::Mine || !changes.empty())) {
                    topic.tags[Infra::kOwnerTag] = applicationId;
                    topic.modified = std::chrono::system_clock::now();
                    std::ignore = factory.ensRepository()->upsertTopic(topic);
                }
                return topic.ern;
            }

            if (resource.kind == "buckets") {
                const auto found = factory.esmRepository()->findBucketByName(accountId, nameSpace, resource.name);
                Database::Entity::ESM::Bucket bucket = found.value_or(Database::Entity::ESM::Bucket{});
                if (!found.has_value()) {
                    bucket.name = resource.name;
                    bucket.ern = Core::createEsmBucketErn(accountId, nameSpace, resource.name);
                    bucket.region = owner.region;
                    bucket.accountId = accountId;
                    bucket.nameSpace = nameSpace;
                    bucket.owner = "eap";
                    bucket.created = std::chrono::system_clock::now();
                }
                const auto claim = decide(found.has_value(), bucket.tags, bucket.ern, {});
                if (!claim.has_value()) return {};

                if (!options.dryRun && *claim != Infra::Claim::Mine) {
                    bucket.tags[Infra::kOwnerTag] = applicationId;
                    bucket.modified = std::chrono::system_clock::now();
                    std::ignore = factory.esmRepository()->upsertBucket(bucket);
                }
                return bucket.ern;
            }

            if (resource.kind == "tables") {
                using Database::Entity::EKV::KeySchema;
                const auto keyOf = [&](const char *name, const char *type) -> std::optional<KeySchema> {
                    const auto *attribute = resource.settings.if_contains(name);
                    if (attribute == nullptr) return std::nullopt;
                    const auto *typeName = resource.settings.if_contains(type);
                    const auto parsed = Database::Entity::EKV::KeyTypeFromString(typeName != nullptr ? std::string(typeName->as_string()) : "string");
                    return KeySchema{.name = std::string(attribute->as_string()), .type = parsed.value_or(Database::Entity::EKV::KeyType::String)};
                };
                const auto partitionKey = keyOf("partitionKey", "partitionKeyType");
                const auto sortKey = keyOf("sortKey", "sortKeyType");
                const auto describeKey = [](const std::optional<KeySchema> &key) {
                    return key.has_value() ? key->name + " (" + Database::Entity::EKV::ToString(key->type) + ")" : std::string("none");
                };

                const auto repository = factory.ekvRepository();
                const auto found = repository->findTable(accountId, nameSpace, resource.name);
                const auto ern = Core::createEkvTableErn(accountId, nameSpace, resource.name);

                // A key cannot change once items are keyed on it, so a file that disagrees with the
                // table is wrong about the table, and saying so is the only honest thing to do.
                if (found.has_value()) {
                    const auto same = [](const std::optional<KeySchema> &a, const std::optional<KeySchema> &b) {
                        return a.has_value() == b.has_value() && (!a.has_value() || (a->name == b->name && a->type == b->type));
                    };
                    if (!same(found->partitionKey, partitionKey) || !same(found->sortKey, sortKey)) {
                        plan.error = "table '" + resource.name + "' is keyed on " + describeKey(found->partitionKey) + ", sort key "
                                     + describeKey(found->sortKey) + "; the file says " + describeKey(partitionKey) + ", sort key "
                                     + describeKey(sortKey) + ", and a table's key cannot change";
                        return {};
                    }
                }

                const auto claim = decide(found.has_value(), found.has_value() ? found->tags : std::map<std::string, std::string>{}, ern, {});
                if (!claim.has_value()) return {};
                if (options.dryRun) return ern;

                if (*claim == Infra::Claim::Create) {
                    Database::Entity::EKV::Table table;
                    table.name = resource.name;
                    table.accountId = accountId;
                    table.region = owner.region;
                    table.nameSpace = nameSpace;
                    table.ern = ern;
                    table.partitionKey = *partitionKey;
                    table.sortKey = sortKey;
                    table.tags[Infra::kOwnerTag] = applicationId;
                    table.created = table.modified = std::chrono::system_clock::now();
                    std::ignore = repository->createTable(table);
                } else if (*claim == Infra::Claim::Adopt) {
                    std::ignore = repository->setTableTag(accountId, nameSpace, resource.name, Infra::kOwnerTag, applicationId);
                }
                return ern;
            }

            if (resource.kind == "routes") {
                if (owner.isPlatform) {
                    plan.error = "route '" + resource.name + "': a route sends to the application that declares it, and a platform is not one";
                    return {};
                }
                // A route carries no tags: whose it is, is which application it sends to. One that
                // sends here is this application's; one that sends anywhere else - another
                // application, a euclid module, a bucket - is somebody else's, and is refused.
                const auto repository = factory.eagRepository();
                const auto found = repository->findRouteByRouteId(accountId, nameSpace, resource.name);
                const auto ern = Core::createErn("eag", accountId, nameSpace, "route:" + resource.name);

                std::map<std::string, std::string> tags;
                if (found.has_value()) {
                    const auto target = found->type == Database::Entity::EAG::RouteType::UPLOAD ? "an upload into " + found->upload.bucket
                                        : !found->moduleTarget.empty()                              ? "euclid module " + found->moduleTarget
                                                                                                    : found->applicationId;
                    tags[Infra::kOwnerTag] = target;
                }

                Database::Entity::EAG::Route route = found.value_or(Database::Entity::EAG::Route{});
                if (!found.has_value()) {
                    route.routeId = resource.name;
                    route.ern = ern;
                    route.accountId = accountId;
                    route.region = owner.region;
                    route.nameSpace = nameSpace;
                    route.applicationId = applicationId;
                    route.type = Database::Entity::EAG::RouteType::PROXY;
                    route.created = std::chrono::system_clock::now();
                }

                // The settings, as for a queue: only what the entry names changes.
                std::vector<std::string> changes;
                if (const auto *path = resource.settings.if_contains("path"); path != nullptr && route.path != path->as_string()) {
                    changes.push_back("path " + (route.path.empty() ? std::string("none") : route.path) + " -> " + std::string(path->as_string()));
                    route.path = std::string(path->as_string());
                }
                if (const auto *methods = resource.settings.if_contains("methods")) {
                    std::vector<std::string> wanted;
                    for (const auto &method: methods->as_array()) {
                        auto upper = std::string(method.as_string());
                        std::ranges::transform(upper, upper.begin(), [](const unsigned char c) { return static_cast<char>(std::toupper(c)); });
                        if (!std::ranges::contains(wanted, upper)) wanted.push_back(upper);
                    }
                    std::ranges::sort(wanted);
                    auto current = route.methods;
                    std::ranges::sort(current);
                    if (current != wanted) {
                        const auto join = [](const std::vector<std::string> &v) {
                            std::string all;
                            for (const auto &m: v) all += (all.empty() ? "" : ",") + m;
                            return all.empty() ? std::string("all") : all;
                        };
                        changes.push_back("methods " + join(current) + " -> " + join(wanted));
                        route.methods = wanted;
                    }
                }
                if (const auto *authentication = resource.settings.if_contains("authentication")) {
                    const auto wanted = Database::Entity::EAG::RouteAuthenticationFromString(std::string(authentication->as_string()));
                    if (wanted.has_value() && *wanted != route.authentication) {
                        changes.push_back("authentication " + Database::Entity::EAG::RouteAuthenticationToString(route.authentication) + " -> "
                                          + Database::Entity::EAG::RouteAuthenticationToString(*wanted));
                        route.authentication = *wanted;
                    }
                }
                if (const auto *timeout = resource.settings.if_contains("timeout"); timeout != nullptr && route.timeout != timeout->as_int64()) {
                    changes.push_back("timeout " + std::to_string(route.timeout) + " -> " + std::to_string(timeout->as_int64()));
                    route.timeout = static_cast<long>(timeout->as_int64());
                }
                // Checked by SettingsProblem before the plan is made, so a failure here is not expected;
                // canonical form, so "10.0.0.1/32" in the file and "10.0.0.1" stored are no change.
                if (const auto *sources = resource.settings.if_contains("allowedSources")) {
                    std::vector<std::string> given;
                    for (const auto &source: sources->as_array()) given.emplace_back(source.as_string());
                    std::string error;
                    if (const auto wanted = Database::Entity::EAG::NormaliseSourceRanges(given, error); wanted.has_value() && *wanted != route.allowedSources) {
                        const auto join = [](const std::vector<std::string> &v) {
                            std::string all;
                            for (const auto &s: v) all += (all.empty() ? "" : ",") + s;
                            return all.empty() ? std::string("anywhere") : all;
                        };
                        changes.push_back("allowedSources " + join(route.allowedSources) + " -> " + join(*wanted));
                        route.allowedSources = *wanted;
                    }
                }

                const auto claim = decide(found.has_value(), tags, ern, found.has_value() ? changes : std::vector<std::string>{});
                if (!claim.has_value()) return {};

                // The same rule EAG holds create-route to: one path, one route per method. Two routes
                // answering the same request would be decided by whichever the gateway saw first.
                for (const auto &other: repository->listRoutes(accountId, nameSpace, "")) {
                    if (other.routeId == route.routeId || other.path != route.path) continue;
                    const auto overlaps = other.methods.empty() || route.methods.empty()
                                          || std::ranges::any_of(route.methods, [&](const auto &m) { return std::ranges::contains(other.methods, m); });
                    if (overlaps) {
                        plan.error = "route '" + resource.name + "': path " + route.path + " is already routed by '" + other.routeId + "' for the same methods";
                        return {};
                    }
                }

                if (!options.dryRun && (*claim == Infra::Claim::Create || !changes.empty())) {
                    route.modified = std::chrono::system_clock::now();
                    std::ignore = repository->upsertRoute(route);
                }
                return ern;
            }

            plan.error = "cannot create a resource of kind '" + resource.kind + "'";
            return {};
        }

        // "ern:ekv:eu-central-1:000000000000:development:table:x" -> "development".
        std::string namespaceOfErn(const std::string &ern) {
            std::size_t from = 0;
            for (int i = 0; i < 4; ++i) {
                from = ern.find(':', from);
                if (from == std::string::npos) return {};
                ++from;
            }
            const auto end = ern.find(':', from);
            return end == std::string::npos ? std::string{} : ern.substr(from, end - from);
        }

        // An owned object that is no longer declared: its tags, and whether it still holds
        // something. Nothing when it is gone already.
        struct Remnant {
            std::map<std::string, std::string> tags;
            // Empty when it holds nothing; otherwise what it holds, to say so.
            std::string holds;
        };

        std::optional<Remnant> inspectRemnant(const std::string &ern) {

            const auto &factory = Database::RepositoryFactory::instance();
            const auto service = Core::serviceFromErn(ern);

            if (service == "eqs") {
                const auto queue = factory.eqsRepository()->findQueueByErn(ern);
                if (!queue.has_value()) return std::nullopt;
                Remnant remnant{queue->tags, {}};
                // Undelivered events are as much "in use" as messages: they are about to become
                // messages, and a negative count is "could not tell", which keeps it too.
                if (const auto messages = factory.eqsRepository()->countMessages(ern); messages != 0) {
                    remnant.holds = messages < 0 ? "its messages could not be counted" : "it still holds " + std::to_string(messages) + " message(s)";
                } else if (const auto pending = Database::EventBus::instance().PendingDeliveries(ern); pending != 0) {
                    remnant.holds = pending < 0 ? "its pending deliveries could not be counted" : std::to_string(pending) + " delivery(ies) are on their way to it";
                }
                return remnant;
            }
            if (service == "ens") {
                const auto topic = factory.ensRepository()->findTopicByErn(ern);
                if (!topic.has_value()) return std::nullopt;
                Remnant remnant{topic->tags, {}};
                if (const auto subscriptions = factory.ensRepository()->listSubscriptionsBySourceErn(ern); !subscriptions.empty()) {
                    remnant.holds = "it still has " + std::to_string(subscriptions.size()) + " subscription(s)";
                }
                return remnant;
            }
            if (service == "ekv") {
                const auto name = ern.substr(ern.rfind(":table:") + 7);
                const auto namespaceOf = namespaceOfErn(ern);
                const auto table = factory.ekvRepository()->findTable(Core::accountIdFromErn(ern), namespaceOf, name);
                if (!table.has_value()) return std::nullopt;
                Remnant remnant{table->tags, {}};
                if (const auto items = factory.ekvRepository()->countItems(table->accountId, namespaceOf, name); items != 0) {
                    remnant.holds = items < 0 ? "its items could not be counted" : "it still holds " + std::to_string(items) + " item(s)";
                }
                return remnant;
            }
            if (service == "eag") {
                const auto route = factory.eagRepository()->findRouteByErn(ern);
                if (!route.has_value()) return std::nullopt;
                // Whose a route is, is where it sends - see ensureOwnedResource(). It holds nothing,
                // so it is always free to go once its owner stops declaring it.
                Remnant remnant;
                if (route->type == Database::Entity::EAG::RouteType::PROXY && route->moduleTarget.empty()) {
                    remnant.tags[Database::Entity::EAP::Infrastructure::kOwnerTag] = route->applicationId;
                }
                return remnant;
            }
            if (service == "esm") {
                const auto bucket = factory.esmRepository()->findBucketByErn(ern);
                if (!bucket.has_value()) return std::nullopt;
                Remnant remnant{bucket->tags, {}};
                if (const auto objects = factory.esmRepository()->countObjects(ern, "", true); objects != 0) {
                    remnant.holds = objects < 0 ? "its objects could not be counted" : "it still holds " + std::to_string(objects) + " object(s)";
                }
                return remnant;
            }
            return std::nullopt;
        }

        // Deletes one owned object this application no longer declares.
        bool deleteOwnedResource(const std::string &ern) {

            const auto &factory = Database::RepositoryFactory::instance();
            const auto service = Core::serviceFromErn(ern);
            try {
                if (service == "eqs") {
                    factory.eqsRepository()->deleteQueueByErn(ern);
                    return true;
                }
                if (service == "ens") {
                    factory.ensRepository()->deleteTopicByErn(ern);
                    return true;
                }
                if (service == "esm") {
                    factory.esmRepository()->deleteBucketByErn(ern);
                    return true;
                }
                if (service == "ekv") {
                    std::ignore = factory.ekvRepository()->deleteTable(Core::accountIdFromErn(ern), namespaceOfErn(ern),
                                                                       ern.substr(ern.rfind(":table:") + 7));
                    return true;
                }
                if (service == "eag") {
                    if (const auto route = factory.eagRepository()->findRouteByErn(ern)) {
                        factory.eagRepository()->deleteRoute(route->accountId, route->nameSpace, route->routeId);
                    }
                    return true;
                }
            } catch (const std::exception &ex) {
                log_error << "EAP could not remove a resource it no longer declares, ern: " << ern << ", error: " << ex.what();
            }
            return false;
        }

        // Every object in the application's namespace tagged as its own. What a prune considers
        // besides the application's record: an object `eap apply` made carries the tag and was
        // never recorded.
        std::vector<std::string> taggedAsOwned(const InfrastructureOwner &owner) {

            namespace Infra = Database::Entity::EAP::Infrastructure;
            const auto &factory = Database::RepositoryFactory::instance();
            const auto mine = [&](const std::map<std::string, std::string> &tags) {
                const auto tag = tags.find(Infra::kOwnerTag);
                return tag != tags.end() && tag->second == owner.id;
            };

            std::vector<std::string> erns;
            for (const auto &queue: factory.eqsRepository()->listQueues(owner.accountId, owner.nameSpace, "", -1, -1, "", "asc", true)) {
                if (mine(queue.tags)) erns.push_back(queue.ern);
            }
            for (const auto &topic: factory.ensRepository()->listTopics(owner.accountId, owner.nameSpace, "", -1, -1, "", "asc")) {
                if (mine(topic.tags)) erns.push_back(topic.ern);
            }
            for (const auto &bucket: factory.esmRepository()->listBuckets(owner.accountId, owner.nameSpace, "", -1, -1, "", "asc", true)) {
                if (mine(bucket.tags)) erns.push_back(bucket.ern);
            }
            for (const auto &table: factory.ekvRepository()->listTables(owner.accountId, owner.nameSpace, "", -1, -1, "", "asc")) {
                if (mine(table.tags)) erns.push_back(table.ern);
            }
            return erns;
        }

        // Makes the installation match a declaration.
        //
        // @par What it does
        // Makes what the application owns and does not have, with the settings its file names, and
        // brings the declared settings of what it already has into line. Removes what it owned and
        // no longer declares - only when that is empty, never anything another application owns.
        // Makes its access grants exactly the ones the file asks for. Called on create, update and
        // redeploy, and by `eap apply`, so the file is the statement of record every time.
        //
        // @par One engine
        // `eap apply` used to do all of this on its own, from the CLI, and the two disagreed: it
        // applied settings and refused to take over another application's queue, the deploy did
        // neither, and only the deploy granted access. This is now the only place it happens.
        InfrastructurePlan applyInfrastructure(const InfrastructureOwner &owner,
                                               const Database::Entity::EAP::Infrastructure::Declaration &declaration,
                                               const std::string &principalErn, const ApplyOptions &options) {

            namespace Infra = Database::Entity::EAP::Infrastructure;
            InfrastructurePlan plan;
            const auto &accountId = owner.accountId;
            const auto &nameSpace = owner.nameSpace;
            const auto &region = owner.region;

            // ── what it owns ────────────────────────────────────────────────
            std::vector<std::pair<std::string, std::string> > declaredOwned;
            for (const auto &resource: declaration.creates) {
                const auto ern = ensureOwnedResource(resource, owner, declaration, options, plan);
                if (ern.empty()) return plan;
                plan.owned.push_back(ern);
                declaredOwned.emplace_back(resource.kind, ern);
            }

            // ── what it owned and no longer declares ────────────────────────
            //
            // From the record and from the tag: the deploy path recorded what it made, `eap apply`
            // tagged it, and either is a claim this application made earlier.
            std::set<std::string> candidates(owner.recorded.begin(), owner.recorded.end());
            for (const auto &ern: taggedAsOwned(owner)) candidates.insert(ern);

            for (const auto &ern: candidates) {
                if (std::ranges::contains(plan.owned, ern)) continue;
                const auto remnant = inspectRemnant(ern);
                if (!remnant.has_value()) continue;

                const auto recorded = std::ranges::contains(owner.recorded, ern);
                if (!Infra::MayRemove(remnant->tags, owner.id, recorded)) {
                    // Somebody else's now. Dropped from this application's record, never touched.
                    continue;
                }
                if (!options.prune) {
                    plan.kept.emplace_back(ern, "no longer declared, and pruning is off");
                    plan.owned.push_back(ern);
                    continue;
                }
                // Only when empty, which is the rule `eap apply` always had: a line removed from a
                // file is not a decision to destroy what is in the queue or the bucket. What is
                // kept stays owned, so the next apply offers it again.
                if (!remnant->holds.empty()) {
                    plan.kept.emplace_back(ern, "no longer declared, but " + remnant->holds);
                    plan.owned.push_back(ern);
                    continue;
                }
                if (options.dryRun || deleteOwnedResource(ern)) {
                    plan.deleted.push_back(ern);
                } else {
                    plan.kept.emplace_back(ern, "no longer declared, and could not be removed");
                    plan.owned.push_back(ern);
                }
            }

            // ── what it reaches ─────────────────────────────────────────────
            //
            // Made to match rather than replaced wholesale: what the file asks for and is already
            // granted is left alone, so applying the same file twice changes nothing and a dry run
            // lists only real changes. Only the roles this writes are touched, so a grant an
            // operator made by hand survives.
            if (principalErn.empty()) return plan;

            struct Wanted {
                std::string kind;
                std::string access;
                std::string ern;
            };
            std::vector<Wanted> wanted;
            for (const auto &resource: declaration.uses) {

                // Resolved, not created: a service that could conjure another team's queue by naming
                // it would make ownership meaningless, so a `uses` entry for something absent is the
                // deployment being wrong about its own dependencies.
                if (resource.kind == "tables") {
                    const auto table = Database::RepositoryFactory::instance().ekvRepository()->findTable(accountId, nameSpace, resource.name);
                    if (!table.has_value()) {
                        plan.error = "uses a table '" + resource.name + "' that does not exist";
                        return plan;
                    }
                    for (const auto &access: resource.access) wanted.push_back({resource.kind, access, table->ern});
                    continue;
                }

                std::string unresolved;
                const std::vector<std::string> named{resource.name};
                const auto resolved = resource.kind == "buckets"
                                              ? resolveResources(accountId, nameSpace, named, {}, {}, {}, unresolved)
                                              : resource.kind == "queues"
                                              ? resolveResources(accountId, nameSpace, {}, named, {}, {}, unresolved)
                                              : resource.kind == "topics"
                                              ? resolveResources(accountId, nameSpace, {}, {}, named, {}, unresolved)
                                              : resource.kind == "secrets"
                                              ? resolveResources(accountId, nameSpace, {}, {}, {}, named, unresolved)
                                              : std::optional<std::vector<std::string> >{};

                if (!resolved.has_value() || resolved->empty()) {
                    plan.error = unresolved.empty()
                                         ? "uses a kind of resource this server does not know: '" + resource.kind + "'"
                                         : "uses a " + unresolved + " that does not exist";
                    return plan;
                }
                for (const auto &access: resource.access) wanted.push_back({resource.kind, access, resolved->front()});
            }

            // And everything on what it owns. Owning it is the access - granted here on the object
            // itself, rather than left to an `application` grant on "*", which never covered
            // deleting, moving or renaming in an application's own bucket at all.
            // Not a route: it is reached over HTTP, not through a euclid permission.
            for (const auto &[kind, ern]: declaredOwned) {
                if (!Infra::PermissionsFor(kind, Infra::kOwnAccess).empty()) wanted.push_back({kind, Infra::kOwnAccess, ern});
            }

            const auto roleName = [](const std::string &kind, const std::string &access) {
                auto singular = kind;
                if (singular.ends_with("s")) singular.pop_back();
                return "access-" + singular + "-" + access;
            };

            const auto eamRepository = Database::RepositoryFactory::instance().eamRepository();
            const auto existing = eamRepository->findGrantsByPrincipals({principalErn});

            for (const auto &grant: existing) {
                if (!grant.role.starts_with("access-")) continue;
                const auto stillWanted = std::ranges::any_of(wanted, [&](const Wanted &w) {
                    return roleName(w.kind, w.access) == grant.role && grant.resources == std::vector{w.ern};
                });
                if (stillWanted) continue;
                if (!options.dryRun) eamRepository->deleteGrant(grant.oid);
                plan.revoked.push_back(grant.role + (grant.resources.empty() ? "" : " on " + grant.resources.front()));
            }

            for (const auto &w: wanted) {
                const auto role = roleName(w.kind, w.access);
                const auto already = std::ranges::any_of(existing, [&](const auto &grant) {
                    return grant.role == role && grant.resources == std::vector{w.ern};
                });
                if (already) continue;
                plan.granted.push_back(role + " on " + w.ern);
                if (options.dryRun) continue;

                Database::Entity::EAM::Grant grant;
                grant.role = accessRole(accountId, region, w.kind, w.access);
                grant.principal = principalErn;
                grant.accountId = accountId;
                grant.namespaces = nameSpace.empty() ? std::vector<std::string>{"*"} : std::vector{nameSpace};
                // The one resource, and only it. An access level granted on "*" would be the
                // opposite of what naming a resource is for.
                grant.resources = {w.ern};
                grant.granted = std::chrono::system_clock::now();
                grant.grantedBy = "eap";
                std::ignore = eamRepository->addGrant(grant);
            }

            return plan;
        }

        // What an apply did, or would do, in the shape `eap apply` prints from.
        boost::json::object planToJson(const InfrastructurePlan &plan, const bool dryRun) {
            const auto asArray = [](const std::vector<std::string> &values) {
                boost::json::array out;
                for (const auto &value: values) out.push_back(boost::json::value(value));
                return out;
            };
            boost::json::array updated;
            for (const auto &[ern, changes]: plan.updated) updated.push_back(boost::json::object{{"ern", ern}, {"changes", asArray(changes)}});
            boost::json::array kept;
            for (const auto &[ern, reason]: plan.kept) kept.push_back(boost::json::object{{"ern", ern}, {"reason", reason}});
            return {{"declared", true},
                    {"dryRun", dryRun},
                    {"created", asArray(plan.created)},
                    {"adopted", asArray(plan.adopted)},
                    {"updated", updated},
                    {"deleted", asArray(plan.deleted)},
                    {"kept", kept},
                    {"granted", asArray(plan.granted)},
                    {"revoked", asArray(plan.revoked)}};
        }

        // Applies an application's declaration and says what it did.
        //
        // The stored one beside the artifact, unless `inline` hands one over - only ever for a dry
        // run, so `eap apply --dry-run` can show what a folder would do before it is stored.
        //
        // Never fatal to a deployment. A declaration that cannot be applied leaves the application
        // as it is and says why in the answer - refusing the deploy would mean a typo in a JSON file
        // stopping a release whose artifact is fine.
        boost::json::object provisionInfrastructure(Database::Entity::EAP::Application &application,
                                                   const std::string &principalErn,
                                                   const ApplyOptions &options = {},
                                                   const std::optional<Database::Entity::EAP::Infrastructure::Declaration> &inlineDeclaration = std::nullopt) {

            std::string error;
            const auto declaration = inlineDeclaration.has_value()
                                             ? inlineDeclaration
                                             : readInfrastructure(application.bucketErn, application.applicationId, error);
            if (!error.empty()) {
                log_warning << "EAP could not read an application's declaration, applicationId: "
                            << application.applicationId << ", error: " << error;
                return {{"declared", false}, {"error", error}};
            }
            if (!declaration.has_value()) return {{"declared", false}};

            const auto plan = applyInfrastructure(InfrastructureOwner::Of(application), *declaration, principalErn, options);
            if (!plan.error.empty()) {
                log_warning << "EAP could not apply an application's declaration, applicationId: "
                            << application.applicationId << ", error: " << plan.error;
                return {{"declared", true}, {"dryRun", options.dryRun}, {"error", plan.error}};
            }

            // What it now owns, for the next reconcile to diff against. Written onto the application
            // by the caller, which is the one that stores it - and left alone on a dry run.
            if (!options.dryRun) application.infrastructure = plan.owned;


            if (!options.dryRun) {
                log_info << "EAP applied an application's declaration, applicationId: " << application.applicationId
                         << ", created: " << plan.created.size() << ", adopted: " << plan.adopted.size()
                         << ", updated: " << plan.updated.size() << ", deleted: " << plan.deleted.size()
                         << ", kept: " << plan.kept.size() << ", granted: " << plan.granted.size()
                         << ", revoked: " << plan.revoked.size();
            }

            return planToJson(plan, options.dryRun);
        }

        Database::Entity::EAM::User createTechnicalUser(const std::string &runtimeName, const std::string &accountId,
                                                        const std::string &region, const std::string &nameSpace,
                                                        const std::vector<std::string> &resources) {

            const auto now = Core::DateTimeUtils::ToISO8601(Core::DateTimeUtils::UtcDateTimeNow());

            Database::Entity::EAM::AccessKey key;
            key.accessKeyId = Core::CryptoUtils::GenerateAccessKeyId();
            key.secretAccessKey = Core::CryptoUtils::GenerateSecretAccessKey();
            key.active = true;
            key.created = now;

            Database::Entity::EAM::User user;
            user.userId = technicalUserId(runtimeName);
            user.accountId = accountId;
            user.region = region;
            user.ern = Core::createEamUserErn(accountId, user.userId);
            // Stamped here, like every other creator of a user does it. Left unset, these were
            // written as the epoch, so every application's principal was listed as having been
            // created on the 1st of January 1970 - which is not only wrong to read: it is what
            // anything asking "which principals are new since..." sorts and filters on.
            user.created = user.modified = std::chrono::system_clock::now();
            // Not a hash of anything: PasswordUtils::Verify() cannot match an empty stored
            // password, so there is no password to guess even before loginEnabled is consulted.
            user.password = "";
            // A principal has no mailbox, but it cannot have an empty address either: eam_user
            // carries a unique index on email, and while that index is sparse it only skips
            // documents with no email field at all - "" is a value, and the second principal to
            // use it collides with the first. The domain is deliberately under .invalid, which
            // RFC 2606 reserves so that it can never resolve to anything real.
            user.email = user.userId + "@euclid.invalid";
            user.loginEnabled = false;
            user.accessKeys.push_back(key);

            const auto repository = Database::RepositoryFactory::instance().eamRepository();
            const auto stored = repository->upsertUser(user);

            // Without a grant the principal authenticates and can do nothing - which is the right
            // default now, and was not before: it used to be able to reach everything in its
            // account unless the deployment named resources. The `application` role is what an
            // application is for: publish, consume, and read and write objects. Nothing else.
            Database::Entity::EAM::Grant grant;
            grant.role = std::string(Core::BuiltinRoles::Application);
            grant.principal = stored.ern;
            grant.accountId = accountId;
            grant.namespaces = nameSpace.empty() ? std::vector<std::string>{"*"} : std::vector{nameSpace};
            // Named resources narrow it to exactly them. Naming none leaves it able to reach the
            // account's resources through that role, which is what a deployment that said nothing
            // about what it needs has always got.
            grant.resources = resources.empty() ? std::vector<std::string>{"*"} : resources;
            grant.granted = std::chrono::system_clock::now();
            grant.grantedBy = "eap";
            std::ignore = repository->addGrant(grant);

            log_info << "EAP created technical user, userId: " << user.userId << ", accessKeyId: " << key.accessKeyId
                     << ", role: " << grant.role << ", resources: " << grant.resources.size();
            return stored;
        }

        // Whether this principal is one EAP made for this application, and may therefore be
        // removed with it. A user the caller named themselves is theirs, and is left alone.
        // Whether this principal is one EAP made for this application, and may therefore be
        // removed with it. A user the caller named themselves is theirs, and is left alone.
        //
        // A name comparison is enough because the name it is compared against never changes: the
        // runtime name is issued once and then held, whatever else about the application is
        // edited afterwards.
        bool isOwnedTechnicalUser(const Application &application) {
            if (application.userId != technicalUserId(Database::Entity::EAP::RuntimeName(application))) return false;
            const auto user = Database::RepositoryFactory::instance().eamRepository()->findUserByUserId(application.userId);
            return user.has_value() && !user->loginEnabled;
        }

        // A name no application is running under. The suffix is random, so this is all but always
        // the first candidate - it is checked because "all but always" is not a guarantee, and a
        // second application quietly sharing a directory and a socket with a first is not a
        // failure anybody would enjoy diagnosing.
        std::string issueRuntimeName(const std::string &applicationId) {
            const auto repository = Database::RepositoryFactory::instance().eapRepository();
            return Database::Entity::IssueRuntimeName(applicationId, [&repository](const std::string &candidate) {
                return repository->findApplicationByRuntimeName(candidate).has_value();
            });
        }

        boost::json::object toJson(const Application &application) {

            boost::json::array arguments;
            for (const auto &argument: application.arguments) arguments.push_back(boost::json::string(argument));

            boost::json::object environment;
            for (const auto &[name, value]: application.environment) environment[name] = value;

            boost::json::array resources;
            for (const auto &resource: application.resources) resources.push_back(boost::json::string(resource));

            boost::json::object nodeLabels;
            for (const auto &[key, value]: application.nodeLabels) nodeLabels[key] = value;

            const auto pool = applicationPool(Database::Entity::EAP::RuntimeName(application));
            const auto count = static_cast<long>(pool.endpoints.size());

            return boost::json::object{
                    {"applicationId", application.applicationId},
                    // What an operator needs to find anything belonging to this application on a
                    // host: its directory under the data dir, its row in the module list, its
                    // socket, its log channel and the principal named after it are all called this
                    // and not what the application is defined as. Reported for an application from
                    // before the field existed too, where it is the bare applicationId.
                    {"runtimeName", Database::Entity::EAP::RuntimeName(application)},
                    {"ern", application.ern},
                    {"accountId", application.accountId},
                    // The other half of what identifies the application, and the only way to see
                    // where one ended up after a move: an applicationId is unique within
                    // (accountId, namespace), so the id alone does not say which application this
                    // is. Empty for an application at the account root.
                    {"namespace", application.nameSpace},
                    {"region", application.region},
                    {"runtime", RuntimeToString(application.runtime)},
                    {"bucketErn", application.bucketErn},
                    {"artifactKey", application.artifactKey},
                    {"version", application.version},
                    {"md5Sum", application.md5Sum},
                    // Bytes, as deployed; 0 for an application deployed before this was recorded.
                    {"artifactSize", application.artifactSize},
                    {"command", application.command},
                    {"arguments", arguments},
                    {"environment", environment},
                    {"resources", resources},
                    // The labels a node has to carry for this application to be placed on it.
                    // Empty is the ordinary case and means the manager runs it itself.
                    {"nodeLabels", nodeLabels},
                    {"userId", application.userId},
                    // Whether that identity still exists, asked here rather than left to whoever
                    // reads the id. It is checked when the application is created and never again,
                    // and a principal can be deleted or renamed underneath a definition that goes
                    // on naming it - after which the application runs, authenticates as nobody and
                    // is refused everything, reporting whatever call it happened to make first.
                    //
                    // False is the interesting answer and is why this is here: it turns a failure
                    // that reads as "euclid refused my secret" into one that reads as "this
                    // application's user does not exist", in the listing an operator already has
                    // open.
                    {"userExists", !application.userId.empty()
                                   && Database::RepositoryFactory::instance().eamRepository()->findUserByUserId(application.userId).has_value()},
                    {"logLevel", application.logLevel},
                    {"minInstances", application.minInstances},
                    {"maxInstances", application.maxInstances},
                    {"readyTimeoutMs", application.readyTimeoutMs},
                    // Per instance, in MiB; 0 is no limit. What each node actually enforces is its
                    // own business - a node whose unit does not delegate its cgroup cannot - and is
                    // in that node's application-memory-limit-mb series and its log.
                    {"memoryLimitMb", application.memoryLimitMb},
                    // Per instance, in cores; 0 is no limit.
                    {"cpuLimit", application.cpuLimit},
                    {"type", Database::Entity::EAP::ApplicationTypeToString(application.type)},
                    {"schedule", application.schedule},
                    // Only reported when there is a schedule it came from. The epoch is how "no
                    // schedule" is stored, and formatting that gives 1970, which reads as a job
                    // overdue by half a century rather than one that is not scheduled at all.
                    {"nextRunAt", application.schedule.empty() ? std::string{} : Core::DateTimeUtils::ToISO8601(application.nextRunAt)},
                    {"desiredState", ApplicationStateToString(application.desiredState)},
                    // What the pool is doing, not merely whether anything answers - see
                    // applicationPool(). RUNNING and STOPPED still mean what they always did; the
                    // difference is that a crash no longer arrives as "STOPPED", which read as
                    // somebody having stopped it on purpose.
                    {"state", pool.state},
                    // Kept as the count it has always been - running instances, not slots held; the
                    // instances themselves, with the ports they were given, are alongside it rather
                    // than in its place.
                    {"instances", count},
                    {"endpoints", pool.endpoints},
                    {"created", Core::DateTimeUtils::ToISO8601(application.created)},
                    {"modified", Core::DateTimeUtils::ToISO8601(application.modified)}};
        }

    }// namespace

    // Whether the account's nodes can keep the promise this memory limit makes - see
    // Entity::EAP::AdmissionRefusal(). @p runtimeName is the application being changed, left out
    // of what the others commit; empty for one not created yet. Nodes count unless drained: one
    // that is down for a moment is still capacity the installation has, and refusing every deploy
    // while a worker restarts would be worse than the check.
    //
    // Only the nodes that serve this application, and only what must fit on those: an application
    // another namespace's worker can take as well is not held against this one, or a busy prod
    // would refuse a deploy to dev that dev's own worker has all the room for.
    static std::string admissionRefusal(const Application &application, const std::string &runtimeName,
                                        const long memoryLimitMb, const long minInstances) {

        if (memoryLimitMb <= 0) return {};

        const auto repo = Database::RepositoryFactory::instance().eapRepository();

        std::vector<Database::Entity::EAP::Node> available;
        for (const auto &node: repo->listNodes(application.accountId)) {
            if (!node.drained) available.push_back(node);
        }

        std::set<std::string> serving;
        std::vector<long> nodeMemory;
        for (const auto &node: Database::Entity::EAP::NodesServing(available, application)) {
            serving.insert(node.key());
            nodeMemory.push_back(node.memoryMb);
        }

        long committedByOthers = 0;
        for (const auto &other: repo->listAllApplications("")) {
            if (other.accountId != application.accountId || other.desiredState != ApplicationState::RUNNING || other.memoryLimitMb <= 0) continue;
            if (!runtimeName.empty() && Database::Entity::EAP::RuntimeName(other) == runtimeName) continue;

            const auto nodesOfOther = Database::Entity::EAP::NodesServing(available, other);
            if (nodesOfOther.empty() || !std::ranges::all_of(nodesOfOther, [&serving](const auto &node) { return serving.contains(node.key()); })) continue;
            committedByOthers += std::max(1L, other.minInstances) * other.memoryLimitMb;
        }

        return Database::Entity::EAP::AdmissionRefusal(memoryLimitMb, minInstances, committedByOthers, nodeMemory,
                                                       Core::Configuration::instance().getOr<double>("euclid.modules.eap.memory-overcommit-ratio", 1.0));
    }

    static AuthResult authenticate(const request<string_body> &req) {
        const auto auth = EapServer::Authenticate(req);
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
        return EapServer::Unauthorized(req, {.subject = std::nullopt, .tokenExpired = auth.tokenExpired, .denialReason = auth.denialReason, .unknownSubject = auth.unknownSubject});
    }

    // Every action here decides which code euclid executes, and under whose identity it does so,
    // which is about as privileged as this system gets - so all of them are administrator-only.
    static std::optional<response<string_body> > requireAdmin(const request<string_body> &req, AuthResult &auth) {
        auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);
        if (!Database::IsEamAdmin(*Database::RepositoryFactory::instance().eamRepository(), auth.user->userId)) {
            return EapServer::ErrorResponse(req, status::forbidden, "Administrator privileges required");
        }
        return std::nullopt;
    }

    // ── Action handlers ──────────────────────────────────────────────────────

    static response<string_body> handleCreateApplication(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "create-application");

        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EapServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");
        const auto &obj = jv.as_object();

        const auto applicationId = stringField(obj, "applicationId");
        if (applicationId.empty()) return EapServer::ErrorResponse(req, status::bad_request, "applicationId is required");

        // Up front, before a principal or any infrastructure is provisioned for it.
        std::map<std::string, std::string> nodeLabels;
        if (const auto refused = nodeLabelsField(obj, nodeLabels)) {
            return EapServer::ErrorResponse(req, status::bad_request, *refused);
        }

        const auto ns = std::string(req["x-euclid-namespace"]);

        const auto repo = Database::RepositoryFactory::instance().eapRepository();
        if (repo->applicationExists(auth.user->accountId, ns, applicationId)) {
            return EapServer::ErrorResponse(req, status::conflict, "Application already exists: " + applicationId);
        }

        // Issued here and never again: the name this application will be run, supervised, stored
        // and logged under for as long as it exists, whatever is edited about it afterwards.
        const auto runtimeName = issueRuntimeName(applicationId);

        const auto runtime = RuntimeFromString(stringField(obj, "runtime"));
        if (runtime == Runtime::UNKNOWN) {
            return EapServer::ErrorResponse(req, status::bad_request, "runtime must be one of JAVA, JAVA21, JAVA25, PYTHON, NODEJS, BINARY, RUST");
        }

        // The bucket and the artifact are resolved now rather than at start-up, so a typo is
        // reported to whoever deploys the application instead of surfacing later as a pool that
        // never comes up.
        const auto bucketName = stringField(obj, "bucket");
        if (bucketName.empty()) return EapServer::ErrorResponse(req, status::bad_request, "bucket is required");

        const auto esmRepository = Database::RepositoryFactory::instance().esmRepository();
        // The deployer's own account and namespace, the same pair the application is created in -
        // the artifact is then looked for in this bucket, so a name resolved anywhere else would
        // deploy whatever another account happened to store under the same key.
        const auto bucket = esmRepository->findBucketByName(auth.user->accountId, ns, bucketName);
        if (!bucket.has_value()) {
            return EapServer::ErrorResponse(req, status::not_found, "Bucket not found: " + bucketName);
        }

        const auto artifactKey = stringField(obj, "artifact");
        if (artifactKey.empty()) return EapServer::ErrorResponse(req, status::bad_request, "artifact is required");
        const auto lookup = findSettledArtifact(bucket->ern, artifactKey);
        if (!lookup.object.has_value()) {
            if (lookup.pending) {
                return EapServer::ErrorResponse(req, status::conflict, artifactPendingMessage(artifactKey));
            }
            return EapServer::ErrorResponse(req, status::not_found, "Artifact not found in bucket '" + bucketName + "': " + artifactKey);
        }
        const auto &artifact = lookup.object;

        // Which build this is has to be answerable from the definition alone, so it is settled
        // here: taken from the artifact's name when it carries one, and asked for when it does
        // not. Nothing later can supply it - a redeploy is refused unless the version changes, and
        // there is nothing to compare against if the first one was never recorded.
        auto version = stringField(obj, "version");
        if (version.empty()) version = VersionFromArtifactName(artifactKey);
        if (version.empty()) {
            return EapServer::ErrorResponse(req, status::bad_request,
                                            "version is required: it could not be read from the artifact name '" + artifactKey + "' (expected something like 1.4.0)");
        }

        // The application runs as some identity and signs its own calls back into euclid with that
        // identity's access key. Left unnamed, it gets one of its own: a technical principal
        // created here and removed with the application, which is what keeps an application from
        // having to borrow a person's credentials.
        //
        // A caller can still name an existing user - for an application that genuinely should act
        // as somebody - in which case that user has to exist and have a key already. Refused here
        // rather than at start-up for the same reason as the artifact: an application that comes
        // up and then cannot talk to anything is a worse failure than a rejected deployment.
        // What this application is allowed to touch, resolved from names to ERNs now so a typo is
        // a rejected deployment rather than an application that runs and is denied everything.
        std::string unresolved;
        const auto resources = resolveResources(auth.user->accountId, ns,
                                                stringArray(obj, "buckets"), stringArray(obj, "queues"), stringArray(obj, "topics"),
                                                stringArray(obj, "secrets"), unresolved);
        if (!resources.has_value()) {
            return EapServer::ErrorResponse(req, status::not_found, "Not found: " + unresolved);
        }

        auto userId = stringField(obj, "user");
        if (userId.empty()) {
            userId = createTechnicalUser(runtimeName, auth.user->accountId, auth.user->region,
                                         ns, *resources)
                             .userId;
        } else {
            const auto user = Database::RepositoryFactory::instance().eamRepository()->findUserByUserId(userId);
            if (!user.has_value()) {
                return EapServer::ErrorResponse(req, status::not_found, "User not found: " + userId);
            }
            if (user->accessKeys.empty()) {
                return EapServer::ErrorResponse(req, status::bad_request,
                                                "User '" + userId + "' has no access key - create one with 'euclid-cli eam create-access-key' so the application can authenticate");
            }
        }

        Application application;
        application.applicationId = applicationId;
        application.runtimeName = runtimeName;
        application.accountId = auth.user->accountId;
        application.region = auth.user->region;
        // The namespace the application will work in, which is the one it is being created in -
        // the same one its technical user is granted just above. Written here so the manager can
        // hand it to the application in its credentials, which is what lets the application name
        // a queue or topic instead of spelling out a full ERN.
        application.nameSpace = ns;
        application.ern = Core::createEapApplicationErn(application.accountId, ns, applicationId);
        application.runtime = runtime;
        application.bucketErn = bucket->ern;
        application.artifactKey = artifactKey;
        application.version = version;
        // The checksum is ESM's, not one computed here: it is the same hash the manager compares
        // the copy on the host against, and the same one a redeploy has to differ from.
        application.md5Sum = artifact->md5Sum;
        // And its size, from the same row, so the two always describe the same build.
        application.artifactSize = artifact->size;
        application.command = stringField(obj, "command");
        application.arguments = stringArray(obj, "arguments");
        application.environment = stringMap(obj, "environment");
        application.nodeLabels = nodeLabels;
        application.resources = *resources;
        application.userId = userId;
        application.minInstances = std::max(1L, longField(obj, "minInstances", 1));
        application.maxInstances = std::max(application.minInstances, longField(obj, "maxInstances", 1));
        application.readyTimeoutMs = std::max(1000L, longField(obj, "readyTimeoutMs", 30000));
        application.memoryLimitMb = longField(obj, "memoryLimitMb", 0);
        if (const auto refusal = Database::Entity::EAP::LimitRefusal(application.memoryLimitMb); !refusal.empty()) {
            return EapServer::ErrorResponse(req, status::bad_request, refusal);
        }
        application.cpuLimit = doubleField(obj, "cpuLimit", 0.0);
        if (const auto refusal = Database::Entity::EAP::CpuLimitRefusal(application.cpuLimit); !refusal.empty()) {
            return EapServer::ErrorResponse(req, status::bad_request, refusal);
        }
        // Checked though the application is created stopped: it is created to be run, and finding
        // out at start-application that it never could be is finding out late.
        if (const auto refusal = admissionRefusal(application, {}, application.memoryLimitMb, application.minInstances); !refusal.empty()) {
            return EapServer::ErrorResponse(req, status::conflict, refusal);
        }
        application.desiredState = ApplicationState::STOPPED;

        // PROCESS unless asked for otherwise, and an unrecognised word is refused rather than
        // silently becoming one: "type": "job" in the wrong case, or a typo, would otherwise read
        // as UNKNOWN, behave as a long-running process, and be found out the first time a run that
        // was meant to finish was restarted instead.
        if (const auto requested = stringField(obj, "type"); !requested.empty()) {
            application.type = Database::Entity::EAP::ApplicationTypeFromString(requested);
            if (application.type == Database::Entity::EAP::ApplicationType::UNKNOWN) {
                return EapServer::ErrorResponse(req, status::bad_request,
                                                "type must be PROCESS or JOB, not '" + requested + "'");
            }
        }

        // After the type, because a schedule only means something on a JOB and this is where that
        // is found out. A PROCESS is held at its instance count for as long as it is RUNNING, so a
        // cron expression on one would be stored, listed, and never fire.
        if (const auto schedule = stringField(obj, "schedule"); !schedule.empty()) {
            if (!Database::Entity::EAP::IsJob(application.type)) {
                return EapServer::ErrorResponse(req, status::bad_request,
                                                "schedule is only valid on a JOB - pass '--type JOB' as well");
            }
            if (const auto refusal = applySchedule(application, schedule); refusal.has_value()) {
                return EapServer::ErrorResponse(req, status::bad_request, *refusal);
            }
        }

        // Before the application is stored, so that what it owns exists by the time the manager
        // reads the row and starts a pool against it.
        const auto principal = Database::RepositoryFactory::instance().eamRepository()->findUserByUserId(application.userId);
        const auto infrastructure = provisionInfrastructure(application, principal.has_value() ? principal->ern : std::string{});

        const auto stored = repo->upsertApplication(application);
        log_info << "EAP created application, applicationId: " << stored.applicationId << ", runtime: " << RuntimeToString(stored.runtime)
                << ", artifact: " << stored.artifactKey << ", version: " << stored.version << ", user: " << stored.userId;

        auto response = toJson(stored);
        response["infrastructure"] = infrastructure;
        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(response));
    }

    // Applies the declaration stored beside an application's artifact, now.
    //
    // create, update and redeploy each apply it as a side effect of deploying; this is the way to
    // apply it on its own - after the sidecar has been re-uploaded, or to see what a declaration
    // would do before a release depends on it.
    //
    // Answers with what changed: what was created, what was removed, what access was granted and
    // what was revoked. The removals are the reason it answers rather than just succeeding - a full
    // reconcile deletes what the file no longer names, and that should never be something an operator
    // has to go looking for.
    static response<string_body> applyOrPlanInfrastructure(const request<string_body> &req, bool plan);
    static response<string_body> applyOrPlanPlatform(const request<string_body> &req, bool plan);

    // A platform declaration - see PlatformStore.h. Applied like an application's, by the same
    // engine, with three differences: it is handed over rather than read from beside an artifact,
    // since a platform has none; it owns and never uses, since it has no principal to grant to; and
    // what it owns is tagged "platform:<name>".
    static response<string_body> handleApplyPlatform(const request<string_body> &req) {
        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "apply-platform");
        return applyOrPlanPlatform(req, false);
    }

    // Its dry run, an action of its own for the reason plan-infrastructure is.
    static response<string_body> handlePlanPlatform(const request<string_body> &req) {
        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "plan-platform");
        return applyOrPlanPlatform(req, true);
    }

    static response<string_body> applyOrPlanPlatform(const request<string_body> &req, const bool plan) {

        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EapServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");
        const auto &obj = jv.as_object();

        namespace Infra = Database::Entity::EAP::Infrastructure;
        const auto name = stringField(obj, "name", "platform");
        if (const auto problem = Infra::NameProblem(name)) return EapServer::ErrorResponse(req, status::bad_request, "platform " + *problem);

        const auto *declarationValue = obj.if_contains("declaration");
        if (declarationValue == nullptr) return EapServer::ErrorResponse(req, status::bad_request, "declaration is required");
        auto read = Infra::Read(*declarationValue);
        if (!read.error.empty()) return EapServer::ErrorResponse(req, status::bad_request, "declaration: " + read.error);

        // A folder that names an application is that application's, and applying it as a platform
        // would record its objects against the wrong owner.
        if (!read.declaration.applicationId.empty()) {
            return EapServer::ErrorResponse(req, status::bad_request,
                                            "this declaration belongs to application '" + read.declaration.applicationId + "', not to a platform");
        }
        if (!read.declaration.uses.empty()) {
            return EapServer::ErrorResponse(req, status::bad_request,
                                            "a platform has no principal, so it uses nothing; applications reach its objects with uses");
        }

        ApplyOptions options;
        options.dryRun = plan;
        if (const auto *prune = obj.if_contains("prune"); prune != nullptr && prune->is_bool()) options.prune = prune->as_bool();

        const auto nameSpace = std::string(req["x-euclid-namespace"]);
        const auto existing = Platform::Find(auth.user->accountId, nameSpace, name);

        InfrastructureOwner owner{Platform::OwnerTag(name), auth.user->accountId, nameSpace, auth.user->region,
                                  existing.has_value() ? existing->infrastructure : std::vector<std::string>{}, true};
        const auto result = applyInfrastructure(owner, read.declaration, {}, options);
        if (!result.error.empty()) return EapServer::ErrorResponse(req, status::bad_request, result.error);

        if (!plan) {
            Platform::Record record{name, auth.user->accountId, nameSpace, auth.user->region,
                                    boost::json::serialize(Infra::Write(read.declaration)), result.owned, {}};
            if (!Platform::Store(record)) {
                return EapServer::ErrorResponse(req, status::internal_server_error, "applied, but the platform record could not be stored: " + name);
            }
            log_info << "EAP applied a platform declaration, platform: " << name << ", created: " << result.created.size()
                     << ", adopted: " << result.adopted.size() << ", updated: " << result.updated.size()
                     << ", deleted: " << result.deleted.size() << ", kept: " << result.kept.size();
        }

        auto response = planToJson(result, plan);
        response["platform"] = name;
        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(response));
    }

    static boost::json::object platformToJson(const Platform::Record &record) {
        boost::json::array owns;
        for (const auto &ern: record.infrastructure) owns.push_back(boost::json::value(ern));
        boost::json::value declaration;
        boost::system::error_code ec;
        declaration = boost::json::parse(record.declaration, ec);
        return {{"name", record.name},
                {"namespace", record.nameSpace},
                {"owns", owns},
                {"declaration", ec ? boost::json::value(nullptr) : declaration},
                {"modified", Core::DateTimeUtils::ToISO8601(record.modified)}};
    }

    static response<string_body> handleGetPlatform(const request<string_body> &req) {
        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "get-platform");
        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;
        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;
        const auto name = jv.is_object() ? stringField(jv.as_object(), "name", "platform") : std::string("platform");
        const auto record = Platform::Find(auth.user->accountId, std::string(req["x-euclid-namespace"]), name);
        if (!record.has_value()) return EapServer::ErrorResponse(req, status::not_found, "Platform not found, name: " + name);
        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(platformToJson(*record)));
    }

    static response<string_body> handleListPlatforms(const request<string_body> &req) {
        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "list-platforms");
        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;
        boost::json::array platforms;
        for (const auto &record: Platform::List(auth.user->accountId, std::string(req["x-euclid-namespace"]))) {
            platforms.push_back(platformToJson(record));
        }
        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{{"platforms", platforms}}));
    }

    static response<string_body> handleApplyInfrastructure(const request<string_body> &req) {
        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "apply-infrastructure");
        return applyOrPlanInfrastructure(req, false);
    }

    // A dry run, as an action of its own rather than a flag on apply-infrastructure. An EAP from
    // before dry runs existed ignores a field it does not know, so `"dryRun": true` sent to one would
    // be applied for real - removals included. An action it does not know it refuses.
    static response<string_body> handlePlanInfrastructure(const request<string_body> &req) {
        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "plan-infrastructure");
        return applyOrPlanInfrastructure(req, true);
    }

    static response<string_body> applyOrPlanInfrastructure(const request<string_body> &req, const bool plan) {

        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EapServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");
        const auto &obj = jv.as_object();

        const auto applicationId = stringField(obj, "applicationId");
        if (applicationId.empty()) {
            return EapServer::ErrorResponse(req, status::bad_request, "applicationId is required");
        }

        const auto repo = Database::RepositoryFactory::instance().eapRepository();
        auto application = repo->findApplicationByApplicationId(auth.user->accountId, std::string(req["x-euclid-namespace"]), applicationId);
        if (!application.has_value()) {
            return EapServer::ErrorResponse(req, status::not_found, "Application not found, applicationId: " + applicationId);
        }

        ApplyOptions options;
        options.dryRun = plan;
        if (const auto *prune = obj.if_contains("prune"); prune != nullptr && prune->is_bool()) options.prune = prune->as_bool();

        // A declaration handed over rather than read from beside the artifact - what lets
        // `eap apply --dry-run` show what a folder would do before it is stored. Only to plan with:
        // applied for real, it would be undone by the next deploy, which applies the stored one.
        std::optional<Database::Entity::EAP::Infrastructure::Declaration> inlineDeclaration;
        if (const auto *declaration = obj.if_contains("declaration"); declaration != nullptr) {
            if (!options.dryRun) {
                return EapServer::ErrorResponse(req, status::bad_request,
                                                "a declaration can only be handed to plan-infrastructure; store it beside the artifact to apply it");
            }
            auto read = Database::Entity::EAP::Infrastructure::Read(*declaration);
            if (!read.error.empty()) return EapServer::ErrorResponse(req, status::bad_request, "declaration: " + read.error);
            if (const auto mismatch = Database::Entity::EAP::Infrastructure::Belongs(read.declaration, applicationId); !mismatch.empty()) {
                return EapServer::ErrorResponse(req, status::bad_request, mismatch);
            }
            inlineDeclaration = std::move(read.declaration);
        }

        const auto principal = Database::RepositoryFactory::instance().eamRepository()->findUserByUserId(application->userId);
        const auto infrastructure = provisionInfrastructure(*application, principal.has_value() ? principal->ern : std::string{},
                                                            options, inlineDeclaration);

        // A declaration that could not be applied is an error the caller asked for directly, unlike
        // the same failure during a deploy - there, refusing would stop a release over a JSON typo.
        if (const auto *error = infrastructure.if_contains("error"); error != nullptr) {
            return EapServer::ErrorResponse(req, status::bad_request, std::string(error->as_string()));
        }

        // Written by hand rather than through upsertApplication: that stamps `modified`, which the
        // manager reads as a new revision and restarts the pool for. Applying a declaration changes
        // nothing about the running processes, so it must not.
        if (!options.dryRun) {
            std::ignore = repo->setApplicationInfrastructure(auth.user->accountId, std::string(req["x-euclid-namespace"]),
                                                             applicationId, application->infrastructure);
        }

        boost::json::object response;
        response["applicationId"] = applicationId;
        for (const auto &[key, value]: infrastructure) response[key] = value;
        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(response));
    }

    // Changes how many instances an application runs, without restarting the ones it has.
    //
    // Separate from update-application, which can set the same two fields, because that one writes
    // the whole definition and stamps the modification date - and the manager restarts a pool whose
    // application has been modified since it started it. Scaling through it therefore stops every
    // running instance and starts it again, which is the opposite of what asking for more capacity
    // means, and worst at exactly the moment somebody asks.
    //
    // What this sets is the range the autoscaler works within, not a count: the manager scales
    // toward it on its next reconcile. Naming the same number for both pins the pool there, which
    // is how an application is held at a fixed size.
    static response<string_body> handleScaleApplication(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "scale-application");

        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EapServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");
        const auto &obj = jv.as_object();

        const auto applicationId = stringField(obj, "applicationId");
        if (applicationId.empty()) return EapServer::ErrorResponse(req, status::bad_request, "applicationId is required");

        const auto ns = std::string(req["x-euclid-namespace"]);
        const auto repo = Database::RepositoryFactory::instance().eapRepository();
        const auto application = repo->findApplicationByApplicationId(auth.user->accountId, ns, applicationId);
        if (!application.has_value()) {
            return EapServer::ErrorResponse(req, status::not_found, "Application not found: " + applicationId);
        }

        // Absent means "leave alone", which is what lets a ceiling be raised without touching the
        // floor. -1 rather than 0 as the sentinel, because 0 is a number somebody might mean.
        const auto minInstances = obj.contains("minInstances") ? longField(obj, "minInstances", -1) : -1;
        const auto maxInstances = obj.contains("maxInstances") ? longField(obj, "maxInstances", -1) : -1;
        if (const auto refusal = Database::Entity::EAP::ScaleRefusal(minInstances, maxInstances,
                                                                     application->minInstances, application->maxInstances);
            !refusal.empty()) {
            return EapServer::ErrorResponse(req, status::bad_request, refusal);
        }

        const auto effectiveMin = minInstances >= 0 ? minInstances : application->minInstances;
        const auto effectiveMax = maxInstances >= 0 ? maxInstances : application->maxInstances;

        // A higher floor is a bigger promise. Only the floor: the ceiling is the autoscaler's room
        // to grow, and whether each instance beyond the floor fits is placement's question, asked
        // when it is wanted.
        if (effectiveMin > application->minInstances && application->desiredState == ApplicationState::RUNNING) {
            if (const auto refusal = admissionRefusal(*application, Database::Entity::EAP::RuntimeName(*application),
                                                      application->memoryLimitMb, effectiveMin);
                !refusal.empty()) {
                return EapServer::ErrorResponse(req, status::conflict, refusal);
            }
        }

        if (!repo->setApplicationInstances(auth.user->accountId, ns, applicationId, minInstances, maxInstances)) {
            return EapServer::ErrorResponse(req, status::internal_server_error, "Could not scale application: " + applicationId);
        }

        log_info << "EAP scaled application, applicationId: " << applicationId
                << ", minInstances: " << application->minInstances << " -> " << effectiveMin
                << ", maxInstances: " << application->maxInstances << " -> " << effectiveMax;

        const auto stored = repo->findApplicationByApplicationId(auth.user->accountId, ns, applicationId);
        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(toJson(stored.value_or(*application))));
    }

    // Sets an application's per-instance memory limit - docs/resource-limits.md §11.
    //
    // Separate from update-application, which can set it too, for the reason scale-application is:
    // that one stamps the modification date and so restarts every instance. This writes the one
    // field, and the limit reaches instances as they start - a new one, a replacement, a restart.
    // Not applied to running instances' groups behind their backs: a JVM sized its heap from the
    // limit it started under, and a lower ceiling than it planned for is an OOM kill waiting for
    // the next busy minute. restart-application is how running instances are given it.
    static response<string_body> handleSetApplicationLimits(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "set-application-limits");

        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EapServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");
        const auto &obj = jv.as_object();

        const auto applicationId = stringField(obj, "applicationId");
        if (applicationId.empty()) return EapServer::ErrorResponse(req, status::bad_request, "applicationId is required");
        if (!obj.contains("memoryLimitMb") && !obj.contains("cpuLimit")) {
            return EapServer::ErrorResponse(req, status::bad_request, "Nothing to change: give memoryLimitMb, cpuLimit or both (0 removes a limit)");
        }

        // -1 leaves a limit as it is, as scale-application leaves a bound.
        const auto memoryLimitMb = obj.contains("memoryLimitMb") ? longField(obj, "memoryLimitMb", -1) : -1L;
        if (obj.contains("memoryLimitMb")) {
            if (const auto refusal = Database::Entity::EAP::LimitRefusal(memoryLimitMb); !refusal.empty()) {
                return EapServer::ErrorResponse(req, status::bad_request, refusal);
            }
        }
        const auto cpuLimit = obj.contains("cpuLimit") ? doubleField(obj, "cpuLimit", -1.0) : -1.0;
        if (obj.contains("cpuLimit")) {
            if (const auto refusal = Database::Entity::EAP::CpuLimitRefusal(cpuLimit); !refusal.empty()) {
                return EapServer::ErrorResponse(req, status::bad_request, refusal);
            }
        }

        const auto ns = std::string(req["x-euclid-namespace"]);
        const auto repo = Database::RepositoryFactory::instance().eapRepository();
        const auto application = repo->findApplicationByApplicationId(auth.user->accountId, ns, applicationId);
        if (!application.has_value()) {
            return EapServer::ErrorResponse(req, status::not_found, "Application not found: " + applicationId);
        }

        if (memoryLimitMb >= 0) {
            if (const auto refusal = admissionRefusal(*application, Database::Entity::EAP::RuntimeName(*application),
                                                      memoryLimitMb, application->minInstances);
                !refusal.empty()) {
                return EapServer::ErrorResponse(req, status::conflict, refusal);
            }
        }

        if (!repo->setApplicationLimits(auth.user->accountId, ns, applicationId, memoryLimitMb, cpuLimit)) {
            return EapServer::ErrorResponse(req, status::internal_server_error, "Could not set limits of application: " + applicationId);
        }

        log_info << "EAP set application limits, applicationId: " << applicationId
                 << ", memoryLimitMb: " << application->memoryLimitMb << " -> " << (memoryLimitMb >= 0 ? memoryLimitMb : application->memoryLimitMb)
                 << ", cpuLimit: " << application->cpuLimit << " -> " << (cpuLimit >= 0.0 ? cpuLimit : application->cpuLimit);

        const auto stored = repo->findApplicationByApplicationId(auth.user->accountId, ns, applicationId);
        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(toJson(stored.value_or(*application))));
    }

    // Defines the same application again in another namespace, leaving the original alone.
    //
    // The sibling of update-application's namespace move, and the difference is the whole point:
    // a move takes the definition with it, so what ran in development stops running there. A copy
    // is how the same build is promoted - development to integration, integration to production -
    // while the namespace it came from goes on serving.
    //
    // What is deliberately not copied:
    //
    // - The runtime name, which is installation-wide. Two applications cannot share a data
    //   directory, a unix socket or a log channel, so the copy is issued its own.
    // - The technical principal, for the same reason: it is named after the runtime name. The copy
    //   gets its own identity and its own access key, so revoking one does not disarm the other.
    //   An application told to run as a named user keeps that user, which is the caller's to manage.
    // - The resource grants, as ERNs. An ERN carries the namespace it was resolved in, so copying
    //   the list verbatim would point the copy at the *source* namespace's queues and buckets -
    //   a production application quietly reading development's data, or worse the reverse. The
    //   names are re-resolved in the target namespace instead, and a name that does not exist
    //   there fails the copy rather than silently narrowing what it may reach.
    //
    // The artifact is not re-resolved: bucket, key and checksum are taken as they stand, so the
    // copy runs the same bytes the original does. A promotion that rebuilt from a different
    // bucket's contents would be a different build wearing the same version.
    static response<string_body> handleCopyApplication(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "copy-application");

        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EapServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");
        const auto &obj = jv.as_object();

        const auto applicationId = stringField(obj, "applicationId");
        if (applicationId.empty()) return EapServer::ErrorResponse(req, status::bad_request, "applicationId is required");

        const auto targetNameSpace = stringField(obj, "targetNamespace");
        if (targetNameSpace.empty()) return EapServer::ErrorResponse(req, status::bad_request, "targetNamespace is required");

        // Named separately so one application can be copied beside itself - useful within a
        // namespace, and the only way to copy without a namespace to move to.
        const auto targetApplicationId = stringField(obj, "targetApplicationId", applicationId);

        const auto sourceNameSpace = std::string(req["x-euclid-namespace"]);
        if (targetNameSpace == sourceNameSpace && targetApplicationId == applicationId) {
            return EapServer::ErrorResponse(req, status::bad_request,
                                            "The copy would be the original: give a different targetNamespace or a targetApplicationId");
        }

        const auto repo = Database::RepositoryFactory::instance().eapRepository();
        const auto source = repo->findApplicationByApplicationId(auth.user->accountId, sourceNameSpace, applicationId);
        if (!source.has_value()) {
            return EapServer::ErrorResponse(req, status::not_found, "Application not found: " + applicationId);
        }
        if (repo->applicationExists(auth.user->accountId, targetNameSpace, targetApplicationId)) {
            return EapServer::ErrorResponse(req, status::conflict,
                                            "Application already exists in namespace '" + targetNameSpace + "': " + targetApplicationId);
        }

        // Checked rather than assumed: an application defined in a namespace nobody created runs
        // fine and is invisible to every list that scopes by namespace.
        const auto eamRepository = Database::RepositoryFactory::instance().eamRepository();
        if (!eamRepository->namespaceExists(auth.user->accountId, targetNameSpace)) {
            return EapServer::ErrorResponse(req, status::not_found, "Namespace not found: " + targetNameSpace);
        }

        // The same resources by name, resolved where the copy will run. See the note above.
        std::vector<std::string> buckets;
        std::vector<std::string> queues;
        std::vector<std::string> topics;
        std::vector<std::string> secrets;
        for (const auto &resource: source->resources) {
            const auto service = Core::serviceFromErn(resource);
            const auto name = Core::resourceNameFromErn(resource);
            if (name.empty()) continue;
            if (service == "esm") buckets.push_back(name);
            else if (service == "eqs") queues.push_back(name);
            else if (service == "ens") topics.push_back(name);
            // The same secret *name* in the target namespace, which is a different secret holding
            // a different value - the whole point of a name rather than an ERN in configuration.
            // A copy into a namespace where it has not been written is refused below, which is the
            // right answer: the copy would start and fail to build its datasource.
            else if (service == "ess") secrets.push_back(name);
        }

        std::string unresolved;
        const auto resources = resolveResources(auth.user->accountId, targetNameSpace, buckets, queues, topics, secrets, unresolved);
        if (!resources.has_value()) {
            return EapServer::ErrorResponse(req, status::not_found,
                                            "Not found in namespace '" + targetNameSpace + "': " + unresolved +
                                                    " - the copy would otherwise run with less access than the original");
        }

        const auto runtimeName = issueRuntimeName(targetApplicationId);

        // An application running as its own technical principal gets a new one; one told to run as
        // a named user keeps it, because that user is not EAP's to duplicate.
        auto userId = source->userId;
        if (isOwnedTechnicalUser(*source)) {
            userId = createTechnicalUser(runtimeName, auth.user->accountId, auth.user->region,
                                         targetNameSpace, *resources)
                             .userId;
        }

        Application copy = *source;
        copy.applicationId = targetApplicationId;
        copy.runtimeName = runtimeName;
        copy.nameSpace = targetNameSpace;
        copy.ern = Core::createEapApplicationErn(copy.accountId, targetNameSpace, targetApplicationId);
        copy.resources = *resources;
        // Emphatically not copied: infrastructure records the resources *this* application's
        // declaration created, and a copy has created nothing. Carrying it over would make the copy
        // believe it owned the original's queues and topics - and the next reconcile, seeing them
        // recorded and not declared, would delete them out from under the application that does own
        // them. Which is exactly what happened before this line existed.
        copy.infrastructure.clear();
        copy.userId = userId;

        // Stopped, whatever the original is doing. A copy that started itself would put a second
        // consumer on the target namespace's queues the moment the command returned, before
        // anybody had looked at what it was about to do.
        copy.desiredState = ApplicationState::STOPPED;

        const auto stored = repo->upsertApplication(copy);
        log_info << "EAP copied application, applicationId: " << applicationId << " ('" << sourceNameSpace << "')"
                << " -> " << stored.applicationId << " ('" << stored.nameSpace << "')"
                << ", runtimeName: " << Database::Entity::EAP::RuntimeName(stored)
                << ", user: " << stored.userId
                << ", resources: " << stored.resources.size();

        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(toJson(stored)));
    }

    static response<string_body> handleUpdateApplication(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "update-application");

        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EapServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");
        const auto &obj = jv.as_object();

        const auto applicationId = stringField(obj, "applicationId");
        const auto ns = std::string(req["x-euclid-namespace"]);
        const auto repo = Database::RepositoryFactory::instance().eapRepository();
        auto application = repo->findApplicationByApplicationId(auth.user->accountId, ns, applicationId);
        if (!application.has_value()) {
            return EapServer::ErrorResponse(req, status::not_found, "Application not found: " + applicationId);
        }

        // Checked before anything is touched, because some of what follows - a change of user -
        // acts on other records straight away, and a request refused afterwards would have done
        // half of what it asked.
        std::map<std::string, std::string> nodeLabels;
        if (const auto refused = nodeLabelsField(obj, nodeLabels)) {
            return EapServer::ErrorResponse(req, status::bad_request, *refused);
        }

        // Only what the caller actually sent is touched: an update that named a single field
        // would otherwise reset everything else to its default.
        if (obj.contains("runtime")) {
            const auto runtime = RuntimeFromString(stringField(obj, "runtime"));
            if (runtime == Runtime::UNKNOWN) {
                return EapServer::ErrorResponse(req, status::bad_request, "runtime must be one of JAVA, JAVA21, JAVA25, PYTHON, NODEJS, BINARY, RUST");
            }
            application->runtime = runtime;
        }
        if (obj.contains("artifact")) {
            const auto artifactKey = stringField(obj, "artifact");
            const auto lookup = findSettledArtifact(application->bucketErn, artifactKey);
            if (!lookup.object.has_value()) {
                if (lookup.pending) {
                    return EapServer::ErrorResponse(req, status::conflict, artifactPendingMessage(artifactKey));
                }
                return EapServer::ErrorResponse(req, status::not_found, "Artifact not found: " + artifactKey);
            }
            const auto &artifact = lookup.object;
            application->artifactKey = artifactKey;

            // Deliberately without the checks redeploy-application makes: this is the way to
            // deploy a build that a redeploy would refuse - the same version rebuilt, a rollback
            // to a version already seen - and the recorded checksum has to follow the artifact
            // either way, or the definition would claim a build it no longer points at.
            application->md5Sum = artifact->md5Sum;
            application->artifactSize = artifact->size;
        }
        // The namespace an application works in, changeable like any other setting - and the only
        // way an application created before applications carried one can acquire it without being
        // deleted and made again. Sending it empty moves the application back to the account root,
        // which is a legitimate thing to ask for, so absent and empty mean different things here.
        //
        // It is now a move rather than a field change: the namespace is part of what identifies the
        // application, so the row it lives in, the ERN it is known by, the name it runs under and
        // the principal named after that all follow it. What that costs is handled below, once the
        // resources this application may touch have been resolved in the namespace it is moving to.
        const auto previousNameSpace = application->nameSpace;
        if (obj.contains("namespace")) application->nameSpace = stringField(obj, "namespace");
        const bool namespaceChanged = application->nameSpace != previousNameSpace;

        if (namespaceChanged && repo->applicationExists(application->accountId, application->nameSpace, applicationId)) {
            return EapServer::ErrorResponse(req, status::conflict,
                                            "Namespace '" + application->nameSpace + "' already has an application called '" + applicationId + "'");
        }

        // The identity the application runs as, which until now could be set when an application
        // was created and never again. That left one way out of a definition naming a principal
        // that does not exist - delete the application and make it again - and the manager's own
        // advice for that state ("point it at a principal that exists") named a command that did
        // not take the argument. An application outliving the identity it was given is ordinary:
        // principals are deleted, renamed, or were created by hand under a name one letter off.
        if (obj.contains("user")) {
            const auto userId = stringField(obj, "user");
            if (userId.empty()) {
                // Not read as "give it one of its own": that would mint a principal and its access
                // key as a side effect of an empty field, which is not something to do by accident.
                return EapServer::ErrorResponse(req, status::bad_request, "user must name a user; it cannot be emptied");
            }

            const auto eamRepository = Database::RepositoryFactory::instance().eamRepository();
            const auto user = eamRepository->findUserByUserId(userId);
            if (!user.has_value()) {
                return EapServer::ErrorResponse(req, status::not_found, "User not found: " + userId);
            }
            if (user->accessKeys.empty()) {
                // The same rule create-application applies, and for the same reason: an application
                // pointed at a principal that cannot authenticate is one that starts and is refused
                // everything, which is the failure this whole change is about.
                return EapServer::ErrorResponse(req, status::bad_request,
                                                "User '" + userId + "' has no access key - create one with 'euclid-cli eam create-access-key' "
                                                "so the application can authenticate");
            }

            // Asked before the field is overwritten, because it is the old value that says whether
            // the principal being left behind was EAP's to keep.
            const bool hadOwnPrincipal = isOwnedTechnicalUser(*application);
            const auto previousUserId = application->userId;

            if (previousUserId != userId) {
                application->userId = userId;

                // The principal EAP made for this application goes with it, exactly as it does on
                // delete-application and for the same reason: it was issued to this application,
                // nothing else can use it, and a credential outliving the thing it was issued to is
                // the orphan that arrangement exists to avoid. Its grants go first - a grant left
                // pointing at a deleted principal comes back to life the day somebody creates a
                // user of that name again.
                if (hadOwnPrincipal) {
                    if (const auto principal = eamRepository->findUserByUserId(previousUserId); principal.has_value()) {
                        const auto grants = eamRepository->findGrantsByPrincipals({principal->ern});
                        for (const auto &grant: grants) eamRepository->deleteGrant(grant.oid);
                        eamRepository->deleteUser(previousUserId);

                        log_info << "EAP deleted the technical user its application no longer runs as, userId: " << previousUserId
                                 << ", grants: " << grants.size();
                    }
                }

                log_info << "EAP changed application identity, applicationId: " << applicationId
                         << ", user: " << previousUserId << " -> " << userId;
            }
        }

        if (obj.contains("version")) application->version = stringField(obj, "version");
        if (obj.contains("command")) application->command = stringField(obj, "command");
        if (obj.contains("arguments")) application->arguments = stringArray(obj, "arguments");
        if (obj.contains("environment")) application->environment = stringMap(obj, "environment");
        if (obj.contains("minInstances")) application->minInstances = std::max(1L, longField(obj, "minInstances", application->minInstances));
        if (obj.contains("maxInstances")) application->maxInstances = std::max(application->minInstances, longField(obj, "maxInstances", application->maxInstances));
        if (obj.contains("readyTimeoutMs")) application->readyTimeoutMs = std::max(1000L, longField(obj, "readyTimeoutMs", application->readyTimeoutMs));
        // Through update-application the change restarts the pool like any other, which is the
        // one way a running JVM gets a heap sized for its new limit. set-application-limits is the
        // way that does not.
        if (obj.contains("memoryLimitMb")) {
            const auto memoryLimitMb = longField(obj, "memoryLimitMb", application->memoryLimitMb);
            if (const auto refusal = Database::Entity::EAP::LimitRefusal(memoryLimitMb); !refusal.empty()) {
                return EapServer::ErrorResponse(req, status::bad_request, refusal);
            }
            application->memoryLimitMb = memoryLimitMb;
        }
        if (obj.contains("cpuLimit")) {
            const auto cpuLimit = doubleField(obj, "cpuLimit", application->cpuLimit);
            if (const auto refusal = Database::Entity::EAP::CpuLimitRefusal(cpuLimit); !refusal.empty()) {
                return EapServer::ErrorResponse(req, status::bad_request, refusal);
            }
            application->cpuLimit = cpuLimit;
        }
        if (obj.contains("memoryLimitMb") || obj.contains("minInstances")) {
            if (const auto refusal = admissionRefusal(*application, Database::Entity::EAP::RuntimeName(*application),
                                                      application->memoryLimitMb, application->minInstances);
                !refusal.empty()) {
                return EapServer::ErrorResponse(req, status::conflict, refusal);
            }
        }

        // Changeable, because an application deployed as a PROCESS before anybody noticed it was a
        // job should not have to be deleted and recreated to say so. Refused the same way as on
        // create - a value nobody recognises must not quietly leave the type as it was.
        if (obj.contains("type")) {
            const auto requested = stringField(obj, "type");
            const auto parsed = Database::Entity::EAP::ApplicationTypeFromString(requested);
            if (parsed == Database::Entity::EAP::ApplicationType::UNKNOWN) {
                return EapServer::ErrorResponse(req, status::bad_request,
                                                "type must be PROCESS or JOB, not '" + requested + "'");
            }
            if (parsed != application->type) {
                log_info << "EAP changed application type, applicationId: " << applicationId
                         << ", type: " << Database::Entity::EAP::ApplicationTypeToString(application->type)
                         << " -> " << Database::Entity::EAP::ApplicationTypeToString(parsed);
            }
            application->type = parsed;
        }

        // Sent empty to unschedule, which is how a job goes back to being on-demand only without
        // being deleted and recreated.
        if (obj.contains("schedule")) {
            const auto requested = stringField(obj, "schedule");
            if (const auto refusal = applySchedule(*application, requested); refusal.has_value()) {
                return EapServer::ErrorResponse(req, status::bad_request, *refusal);
            }
            log_info << "EAP changed application schedule, applicationId: " << applicationId
                     << ", schedule: " << (requested.empty() ? "<none>" : requested);
        }

        // Checked once both have been applied, because either one can be what breaks the pair, and
        // a type change is the likelier way in: a JOB turned back into a PROCESS would otherwise
        // keep a schedule that stopped firing without anybody being told.
        if (!application->schedule.empty() && !Database::Entity::EAP::IsJob(application->type)) {
            return EapServer::ErrorResponse(req, status::bad_request,
                                            "application has schedule '" + application->schedule + "', which only fires on a JOB - "
                                            "send an empty schedule in the same request to clear it");
        }

        // Replaced whole, like environment: the set sent is the set wanted, so {} clears it - which
        // hands the application back to the manager, and the manager takes its node slots away.
        if (obj.contains("nodeLabels")) {
            if (application->nodeLabels != nodeLabels) {
                log_info << "EAP changed application node labels, applicationId: " << applicationId
                         << ", labels: " << nodeLabels.size();
            }
            application->nodeLabels = nodeLabels;
        }

        if (obj.contains("buckets") || obj.contains("queues") || obj.contains("topics") || obj.contains("secrets")) {
            std::string unresolved;
            // The application's own account and namespace rather than the request's: the grants
            // being rewritten are the application's, and it is the namespace set just above - the
            // one it will actually run in - that decides which queue a bare name means to it.
            const auto resources = resolveResources(application->accountId, application->nameSpace,
                                                    stringArray(obj, "buckets"), stringArray(obj, "queues"), stringArray(obj, "topics"),
                                                    stringArray(obj, "secrets"), unresolved);
            if (!resources.has_value()) {
                return EapServer::ErrorResponse(req, status::not_found, "Not found: " + unresolved);
            }
            application->resources = *resources;

            // The grants live on the principal, which is what the other modules read - so a
            // definition whose resources changed and whose principal did not would go on being
            // enforced against the old list. Only a principal EAP owns is rewritten; a user the
            // caller named is theirs to grant.
            if (isOwnedTechnicalUser(*application)) {
                const auto eamRepository = Database::RepositoryFactory::instance().eamRepository();
                if (auto principal = eamRepository->findUserByUserId(application->userId); principal.has_value()) {

                    // Replaced rather than added to: the declared resource list is the whole of
                    // what the application may reach, so one that dropped a bucket has to lose it.
                    // Revoking the old grant and writing a new one is how a grant's scope changes -
                    // a grant is immutable once written, and its id is what revoke takes.
                    for (const auto &existing: eamRepository->findGrantsByPrincipals({principal->ern})) {
                        if (existing.role == std::string(Core::BuiltinRoles::Application)) {
                            eamRepository->deleteGrant(existing.oid);
                        }
                    }

                    Database::Entity::EAM::Grant grant;
                    grant.role = std::string(Core::BuiltinRoles::Application);
                    grant.principal = principal->ern;
                    grant.accountId = principal->accountId;
                    grant.namespaces = {"*"};
                    grant.resources = resources->empty() ? std::vector<std::string>{"*"} : *resources;
                    grant.granted = std::chrono::system_clock::now();
                    grant.grantedBy = "eap";
                    std::ignore = eamRepository->addGrant(grant);

                    log_info << "EAP updated technical user resource grants, userId: " << principal->userId
                            << ", resources: " << resources->size();
                }
            }
        }

        if (namespaceChanged) {
            // The ERN carries the namespace, so it is rebuilt rather than left describing where the
            // application used to be.
            application->ern = Core::createEapApplicationErn(application->accountId, application->nameSpace, applicationId);

            // The principal keeps its name and its key - the runtime name it was made after does
            // not move - but what it is allowed to reach does: a grant is checked against the
            // namespace a request names, so a principal still granted the old one would be refused
            // everywhere its application now works. A user the caller named is theirs, and is left
            // exactly as it is.
            if (isOwnedTechnicalUser(*application)) {
                const auto eamRepository = Database::RepositoryFactory::instance().eamRepository();
                if (auto principal = eamRepository->findUserByUserId(application->userId); principal.has_value()) {

                    // Re-granted rather than edited: a grant's scope is fixed once written, so
                    // moving one means revoking it and writing the same role in the new namespace.
                    // Its resources travel unchanged - the application reaches the same buckets and
                    // queues, from somewhere else.
                    for (const auto &existing: eamRepository->findGrantsByPrincipals({principal->ern})) {
                        if (existing.role != std::string(Core::BuiltinRoles::Application)) continue;

                        Database::Entity::EAM::Grant moved = existing;
                        moved.oid.clear();
                        moved.namespaces = application->nameSpace.empty() ? std::vector<std::string>{"*"}
                                                                          : std::vector{application->nameSpace};
                        moved.granted = std::chrono::system_clock::now();
                        moved.grantedBy = "eap";

                        eamRepository->deleteGrant(existing.oid);
                        std::ignore = eamRepository->addGrant(moved);
                    }
                    log_info << "EAP moved technical user's grant with its application, userId: " << principal->userId
                            << ", namespace: '" << previousNameSpace << "' -> '" << application->nameSpace << "'";
                }
            }

            // The row the application used to live in: the namespace is part of what identifies it,
            // so this is a move between rows rather than a field write. Removed before the new one
            // is written, so a failure in between leaves the application where it was rather than
            // in both places.
            repo->deleteApplication(application->accountId, previousNameSpace, applicationId);
            log_info << "EAP moved application, applicationId: " << applicationId
                    << ", namespace: '" << previousNameSpace << "' -> '" << application->nameSpace << "'"
                    << ", runtimeName: " << Database::Entity::EAP::RuntimeName(*application) << " (unchanged)";
        }

        const auto stored = repo->upsertApplication(*application);
        log_info << "EAP updated application, applicationId: " << stored.applicationId;

        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(toJson(stored)));
    }

    /**
     * @brief Deploys a new build of an application: an artifact that differs from the one running.
     *
     * Separate from update-application because it is the one change with a rule attached. A
     * deployment is supposed to move an application from one build to another, and there is one
     * way that silently fails to happen: the artifact hashes the same, so the "new build" is the
     * build already deployed and the restart it would cause buys nothing. That is refused.
     *
     * The version is not part of the rule. Redeploying the same version with different bytes is
     * ordinary - a rebuilt snapshot, a fix that keeps the number - and it is the artifact, not its
     * name, that says whether anything is being deployed.
     *
     * update-application remains the way to repoint an application without this check.
     */
    static response<string_body> handleRedeployApplication(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "redeploy-application");

        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EapServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");
        const auto &obj = jv.as_object();

        const auto applicationId = stringField(obj, "applicationId");
        const auto ns = std::string(req["x-euclid-namespace"]);
        const auto repo = Database::RepositoryFactory::instance().eapRepository();
        auto application = repo->findApplicationByApplicationId(auth.user->accountId, ns, applicationId);
        if (!application.has_value()) {
            return EapServer::ErrorResponse(req, status::not_found, "Application not found: " + applicationId);
        }

        // A redeploy under the same key is the common case - the build changes, its name does not -
        // so the artifact is optional and defaults to the one already deployed.
        const auto artifactKey = stringField(obj, "artifact", application->artifactKey);
        // Settled, not merely present: the checksum below is the whole decision, and an artifact
        // mid-upload still carries the one belonging to the build being replaced.
        const auto lookup = findSettledArtifact(application->bucketErn, artifactKey);
        if (!lookup.object.has_value()) {
            if (lookup.pending) {
                return EapServer::ErrorResponse(req, status::conflict, artifactPendingMessage(artifactKey));
            }
            return EapServer::ErrorResponse(req, status::not_found, "Artifact not found: " + artifactKey);
        }
        const auto &artifact = lookup.object;

        auto version = stringField(obj, "version");
        if (version.empty()) version = VersionFromArtifactName(artifactKey);
        if (version.empty()) {
            return EapServer::ErrorResponse(req, status::bad_request,
                                            "version is required: it could not be read from the artifact name '" + artifactKey + "' (expected something like 1.4.0)");
        }

        // Asked for outright, by somebody who has been told what the refusal would be and means it
        // anyway. The case it exists for is a redeploy of the build already recorded: putting a
        // deleted artifact back, or restarting a pool onto the same bytes after the host lost its
        // copy - both of which are a deployment of something identical, which is exactly what the
        // rule below is otherwise right to refuse.
        const auto force = boolField(obj, "force");

        // Both checksums in this comparison come out of the database, so the refusal is only
        // meaningful while the artifact's bytes are still on disk - see RedeployRefusal(). An
        // artifact whose file has gone is exactly what somebody is redeploying to put right, and it
        // would otherwise be refused as "the build already deployed" on the strength of a hash of
        // bytes that no longer exist.
        const auto bytesPresent = artifactBytesOnDisk(*artifact);
        if (!bytesPresent) {
            // Worth saying: ESM is reporting an object it cannot actually read, which is a problem
            // of its own - and this line is what explains why the redeploy went through without the
            // check that usually applies.
            log_warning << "EAP artifact has no file in storage, redeploying without comparing checksums, applicationId: "
                        << applicationId << ", artifact: " << artifactKey << ", object: " << artifact->internalName;
        }

        if (const auto refused = RedeployRefusal(application->version, application->md5Sum, version, artifact->md5Sum, bytesPresent);
            !refused.empty()) {

            if (!force) {
                return EapServer::ErrorResponse(req, status::conflict,
                                                "Refusing to redeploy '" + applicationId + "': " + refused
                                                        + ". Redeploy with force to do it anyway, or use 'update-application'.");
            }

            // Said at info and with the reason that was overridden, so the log shows both that this
            // deployment changed no bytes and that somebody meant it - which is what anybody
            // reading back "why did this pool restart onto the same build" needs.
            log_info << "EAP redeploy forced, applicationId: " << applicationId << ", artifact: " << artifactKey
                     << ", overridden: " << refused;
        }

        const auto previousVersion = application->version;
        application->artifactKey = artifactKey;
        application->version = version;
        application->md5Sum = artifact->md5Sum;
        application->artifactSize = artifact->size;

        // Storing it is what deploys it: upsertApplication stamps `modified`, the manager reads
        // that as a new revision on its next pass, and restarts the pool onto the new artifact.
        const auto stored = repo->upsertApplication(*application);
        log_info << "EAP redeployed application, applicationId: " << stored.applicationId << ", version: "
                << (previousVersion.empty() ? "(none)" : previousVersion) << " -> " << stored.version << ", artifact: " << stored.artifactKey;

        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(toJson(stored)));
    }

    // How long a job's run history is kept. Ninety days by default: long enough to compare
    // this month's nightly runtime with last month's, short enough that a job every minute
    // stays at some hundred thousand rows.
    static std::chrono::hours jobHistoryRetention() {
        return std::chrono::hours{24 * std::max(1L, Core::Configuration::instance().getOr<long>("euclid.modules.eap.job-history-retention-days", 90))};
    }

    static boost::json::object jobRunToJson(const Database::Entity::EAP::JobRun &run, const std::chrono::system_clock::time_point now) {
        // runId first: it is what delete-job-run takes, and the only field that names one row -
        // a failed job's retries share their instanceId.
        boost::json::object out{{"runId", run.oid},
                                {"instanceId", run.instanceId},
                                {"node", run.node},
                                {"host", run.host},
                                {"pid", run.pid},
                                {"state", run.state},
                                {"startedAt", Core::DateTimeUtils::ToISO8601(run.startedAt)},
                                {"elapsedMs", run.elapsedMs(now)}};
        // Absent while it runs, rather than an empty string a client would have to know means
        // "not yet"; elapsedMs is then the time it has been running so far.
        if (run.endedAt.has_value()) out["endedAt"] = Core::DateTimeUtils::ToISO8601(*run.endedAt);
        if (!run.exit.empty()) out["exit"] = run.exit;
        return out;
    }

    // When a job ran, how long it took and how it ended - one row per process, newest first. See
    // Database::Entity::EAP::JobRun.
    static response<string_body> handleListJobRuns(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "list-job-runs");

        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EapServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");
        const auto &obj = jv.as_object();

        const auto applicationId = stringField(obj, "applicationId");
        if (applicationId.empty()) return EapServer::ErrorResponse(req, status::bad_request, "applicationId is required");
        const auto ns = std::string(req["x-euclid-namespace"]);

        const auto repo = Database::RepositoryFactory::instance().eapRepository();
        const auto application = repo->findApplicationByApplicationId(auth.user->accountId, ns, applicationId);
        if (!application.has_value()) {
            return EapServer::ErrorResponse(req, status::not_found, "Application not found: " + applicationId);
        }

        const auto pageSize = obj.contains("pageSize") && obj.at("pageSize").is_number() ? obj.at("pageSize").to_number<long>() : 50L;
        const auto pageIndex = obj.contains("pageIndex") && obj.at("pageIndex").is_number() ? obj.at("pageIndex").to_number<long>() : 0L;

        const auto now = std::chrono::system_clock::now();
        boost::json::array runs;
        for (const auto &run: repo->listJobRuns(auth.user->accountId, ns, applicationId, pageSize, pageIndex)) {
            runs.push_back(jobRunToJson(run, now));
        }

        // The type is said, so that an empty history for a PROCESS reads as "not kept for this
        // kind of application" rather than "never ran".
        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                                                {"applicationId", applicationId},
                                                                {"type", Database::Entity::EAP::ApplicationTypeToString(application->type)},
                                                                {"runs", runs},
                                                                {"total", repo->countJobRuns(auth.user->accountId, ns, applicationId)}}));
    }

    // Removes an application's run history: every run that has ended. A run still RUNNING is
    // kept, so its end, when the worker reports it, still has a row to close. The definition is
    // untouched.
    static response<string_body> handleClearJobHistory(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "clear-job-history");

        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EapServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");

        const auto applicationId = stringField(jv.as_object(), "applicationId");
        if (applicationId.empty()) return EapServer::ErrorResponse(req, status::bad_request, "applicationId is required");
        const auto ns = std::string(req["x-euclid-namespace"]);

        const auto repo = Database::RepositoryFactory::instance().eapRepository();
        if (!repo->findApplicationByApplicationId(auth.user->accountId, ns, applicationId).has_value()) {
            return EapServer::ErrorResponse(req, status::not_found, "Application not found: " + applicationId);
        }

        const auto removed = repo->deleteEndedJobRuns(auth.user->accountId, ns, applicationId);
        log_info << "Job history cleared, application: " << applicationId << ", runs: " << removed;

        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                                                {"applicationId", applicationId},
                                                                {"removed", removed}}));
    }

    // Removes one run from an application's history, by the runId list-job-runs shows. A run
    // still RUNNING is refused, as clear-job-history keeps one: its end would have no row to close.
    static response<string_body> handleDeleteJobRun(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "delete-job-run");

        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EapServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");

        const auto applicationId = stringField(jv.as_object(), "applicationId");
        const auto runId = stringField(jv.as_object(), "runId");
        if (applicationId.empty()) return EapServer::ErrorResponse(req, status::bad_request, "applicationId is required");
        if (runId.empty()) return EapServer::ErrorResponse(req, status::bad_request, "runId is required");
        const auto ns = std::string(req["x-euclid-namespace"]);

        const auto repo = Database::RepositoryFactory::instance().eapRepository();
        if (!repo->findApplicationByApplicationId(auth.user->accountId, ns, applicationId).has_value()) {
            return EapServer::ErrorResponse(req, status::not_found, "Application not found: " + applicationId);
        }

        const auto run = repo->findJobRun(auth.user->accountId, ns, applicationId, runId);
        if (!run.has_value()) {
            return EapServer::ErrorResponse(req, status::not_found, "Job run not found: " + runId + " of " + applicationId);
        }
        if (!run->endedAt.has_value()) {
            return EapServer::ErrorResponse(req, status::conflict, "Job run " + runId + " is still running; it can be deleted once it has ended");
        }

        // The run can end between the look and the delete only in the direction that makes it
        // deletable; one that is gone by now was deleted by somebody else, which is the same 404.
        if (!repo->deleteEndedJobRun(auth.user->accountId, ns, applicationId, runId)) {
            return EapServer::ErrorResponse(req, status::not_found, "Job run not found: " + runId + " of " + applicationId);
        }
        log_info << "Job run deleted, application: " << applicationId << ", runId: " << runId << ", state: " << run->state;

        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                                                {"applicationId", applicationId},
                                                                {"runId", runId},
                                                                {"deleted", true}}));
    }

    static response<string_body> handleListApplications(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "list-applications");

        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;

        std::string prefix, matchTypeName, typeName;
        if (jv.is_object()) {
            prefix = stringField(jv.as_object(), "prefix");
            matchTypeName = stringField(jv.as_object(), "matchType");
            typeName = stringField(jv.as_object(), "type");
        }
        Database::MatchType matchType{};
        if (const auto error = Database::ParseMatch(prefix, matchTypeName, matchType)) {
            return EapServer::ErrorResponse(req, status::bad_request, *error);
        }

        // Optional: only JOBs, or only PROCESSes. Refused when it is neither, as create-application
        // does, so a typo is an error rather than an empty list. Compared through IsJob() so that an
        // UNKNOWN definition lists as the PROCESS it behaves as.
        std::optional<bool> wantJobs;
        if (!typeName.empty()) {
            const auto type = Database::Entity::EAP::ApplicationTypeFromString(typeName);
            if (type == Database::Entity::EAP::ApplicationType::UNKNOWN) {
                return EapServer::ErrorResponse(req, status::bad_request, "type must be PROCESS or JOB, not '" + typeName + "'");
            }
            wantJobs = Database::Entity::EAP::IsJob(type);
        }

        // The caller's own namespace, not the installation: every other action here resolves an
        // applicationId in the namespace the request was made in, so a listing that crossed
        // namespaces would show applications the caller cannot then address.
        const auto ns = std::string(req["x-euclid-namespace"]);
        boost::json::array applications;
        for (const auto &application: Database::RepositoryFactory::instance().eapRepository()->listApplications(auth.user->accountId, ns, prefix, matchType)) {
            if (wantJobs.has_value() && Database::Entity::EAP::IsJob(application.type) != *wantJobs) continue;
            applications.push_back(toJson(application));
        }

        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{{"applications", applications}}));
    }

    static response<string_body> handleGetApplication(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "get-application");

        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EapServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");

        const auto applicationId = stringField(jv.as_object(), "applicationId");
        const auto ns = std::string(req["x-euclid-namespace"]);
        const auto application = Database::RepositoryFactory::instance().eapRepository()->findApplicationByApplicationId(auth.user->accountId, ns, applicationId);
        if (!application.has_value()) {
            return EapServer::ErrorResponse(req, status::not_found, "Application not found: " + applicationId);
        }

        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(toJson(*application)));
    }

    static response<string_body> handleDeleteApplication(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "delete-application");

        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EapServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");

        const auto applicationId = stringField(jv.as_object(), "applicationId");
        const auto ns = std::string(req["x-euclid-namespace"]);
        const auto repo = Database::RepositoryFactory::instance().eapRepository();
        if (!repo->applicationExists(auth.user->accountId, ns, applicationId)) {
            return EapServer::ErrorResponse(req, status::not_found, "Application not found: " + applicationId);
        }

        // Deleting the definition is what stops the processes: the reconciler runs whatever is
        // defined and RUNNING, so a definition that no longer exists is torn down on the next tick.
        const auto application = repo->findApplicationByApplicationId(auth.user->accountId, ns, applicationId);
        repo->deleteApplication(auth.user->accountId, ns, applicationId);
        log_info << "EAP deleted application, applicationId: " << applicationId;

        // Its run history with it: an application created again under the same id is a new one,
        // and should not inherit the runs of the one before.
        if (const auto removed = repo->deleteJobRuns(auth.user->accountId, ns, applicationId); removed > 0) {
            log_info << "EAP deleted job runs, applicationId: " << applicationId << ", runs: " << removed;
        }

        // The principal goes with the application it was made for - a credential outliving the
        // thing it was issued to is exactly the orphan this arrangement exists to avoid. A user
        // the caller named themselves is left alone.
        if (application.has_value() && isOwnedTechnicalUser(*application)) {

            const auto eamRepository = Database::RepositoryFactory::instance().eamRepository();

            // The grants go before the principal does, and they used not to go at all. Deleting an
            // application removed its user and left every grant that user held behind, pointing at
            // an ERN that no longer resolves - so they accumulated, and worse, they came back.
            //
            // A technical principal is named after the application, so deleting an application and
            // creating one of the same name later produces a user with the same ERN - and the old
            // grants attach themselves to it. Deleting an application to take its access away did
            // not take its access away; it only waited for the name to be used again. Observed on
            // this installation: a principal recreated under its old name came up holding
            // thirty-seven grants nobody had issued to it.
            if (const auto principal = eamRepository->findUserByUserId(application->userId); principal.has_value()) {
                const auto grants = eamRepository->findGrantsByPrincipals({principal->ern});
                for (const auto &grant: grants) eamRepository->deleteGrant(grant.oid);
                if (!grants.empty()) {
                    log_info << "EAP revoked technical user's grants, userId: " << application->userId
                            << ", grants: " << grants.size();
                }
            }

            eamRepository->deleteUser(application->userId);
            log_info << "EAP deleted technical user, userId: " << application->userId;
        }

        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{{"applicationId", applicationId}, {"deleted", true}}));
    }

    // start-application and stop-application only record intent; euclid-mgr's reconciler is what
    // acts on it.
    static response<string_body> handleSetState(const request<string_body> &req, const ApplicationState desired) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method",
                                                  desired == ApplicationState::RUNNING ? "start-application" : "stop-application");

        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EapServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");

        const auto applicationId = stringField(jv.as_object(), "applicationId");
        const auto ns = std::string(req["x-euclid-namespace"]);
        const auto repo = Database::RepositoryFactory::instance().eapRepository();
        auto application = repo->findApplicationByApplicationId(auth.user->accountId, ns, applicationId);
        if (!application.has_value()) {
            return EapServer::ErrorResponse(req, status::not_found, "Application not found: " + applicationId);
        }

        // Starting it is what turns its floor into a commitment.
        if (desired == ApplicationState::RUNNING && application->desiredState != ApplicationState::RUNNING) {
            if (const auto refusal = admissionRefusal(*application, Database::Entity::EAP::RuntimeName(*application),
                                                      application->memoryLimitMb, application->minInstances);
                !refusal.empty()) {
                return EapServer::ErrorResponse(req, status::conflict, "Refusing to start '" + applicationId + "': " + refusal);
            }
        }

        application->desiredState = desired;
        const auto stored = repo->upsertApplication(*application);
        log_info << "EAP set application state, applicationId: " << applicationId << ", desiredState: " << ApplicationStateToString(desired);

        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(toJson(stored)));
    }

    // Starts an application's instances again without changing what it is or whether it should be
    // running.
    //
    // Like everything else here it only writes something down. The manager already stops and
    // restarts a pool whose definition changed since its instances were started - that is how a
    // redeploy takes effect - so stamping the modification date is a restart, and one the
    // reconciler carries out on its next pass rather than something a client has to sequence.
    //
    // Which is why this is not "stop-application, wait, start-application": that leaves the
    // application stopped for as long as the caller takes to come back, and stopped for good if it
    // never does. Here the desired state is never anything but RUNNING, so there is no state to be
    // stranded in.
    static response<string_body> handleRestartApplication(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "restart-application");

        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EapServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");

        const auto applicationId = stringField(jv.as_object(), "applicationId");
        const auto ns = std::string(req["x-euclid-namespace"]);
        const auto repo = Database::RepositoryFactory::instance().eapRepository();
        const auto application = repo->findApplicationByApplicationId(auth.user->accountId, ns, applicationId);
        if (!application.has_value()) {
            return EapServer::ErrorResponse(req, status::not_found, "Application not found: " + applicationId);
        }

        if (const auto refused = Database::Entity::EAP::RestartRefusal(*application); !refused.empty()) {
            return EapServer::ErrorResponse(req, status::bad_request, "Refusing to restart '" + applicationId + "': " + refused);
        }

        if (!repo->touchApplication(auth.user->accountId, ns, applicationId)) {
            return EapServer::ErrorResponse(req, status::internal_server_error, "Could not request a restart: " + applicationId);
        }

        // What the manager will stop and start again on its next pass. Nothing has happened yet
        // when this is answered, so it is what is running now rather than what came back.
        const auto instances = static_cast<long>(applicationEndpoints(Database::Entity::EAP::RuntimeName(*application)).size());

        log_info << "EAP restart application, applicationId: " << applicationId << ", instances: " << instances;

        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                                                {"applicationId", applicationId},
                                                                {"restarting", true},
                                                                {"instances", instances}}));
    }

    // Asks the manager to move an application's instances to where placement would put them now:
    // onto a node that has joined since they were placed, off one that is busier than the others.
    // The manager does that by itself after an instance goes away; this is for every other time -
    // a new node, or a pool that ended up lopsided and was never scaled since.
    //
    // Only writes down the request, as restart-application does. The manager moves one instance
    // per pass, each move withdrawing a slot and placing its replacement on the next, until no move
    // would help - so a pool is one instance short while a move is under way, never more, and one
    // already balanced is left exactly as it is. Done regardless of euclid.modules.eap.rebalance,
    // which turns off the automatic kind: an operator asking is an operator who means it.
    static response<string_body> handleRebalanceApplication(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "rebalance-application");

        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EapServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");

        const auto applicationId = stringField(jv.as_object(), "applicationId");
        const auto ns = std::string(req["x-euclid-namespace"]);
        const auto repo = Database::RepositoryFactory::instance().eapRepository();
        const auto application = repo->findApplicationByApplicationId(auth.user->accountId, ns, applicationId);
        if (!application.has_value()) {
            return EapServer::ErrorResponse(req, status::not_found, "Application not found: " + applicationId);
        }

        // A job's instance is a run of it, and moving one would start that run again.
        if (Database::Entity::EAP::IsJob(application->type)) {
            return EapServer::ErrorResponse(req, status::bad_request,
                                            "Refusing to rebalance '" + applicationId + "': it is a JOB, and moving a run would start it again");
        }

        if (!repo->requestRebalance(auth.user->accountId, ns, applicationId)) {
            return EapServer::ErrorResponse(req, status::internal_server_error, "Could not request a rebalance: " + applicationId);
        }

        // What there is to rebalance now; where each instance ends up is the manager's to decide
        // over the next passes, and nothing has moved when this is answered.
        const auto instances = static_cast<long>(applicationEndpoints(Database::Entity::EAP::RuntimeName(*application)).size());

        log_info << "EAP rebalance application requested, applicationId: " << applicationId
                 << ", instances: " << instances << ", user: " << auth.user->userId;

        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                                                {"applicationId", applicationId},
                                                                {"rebalancing", true},
                                                                {"instances", instances}}));
    }

    // Records the level an application's own output is logged at. Like start-application and
    // stop-application, this only writes down an intention: the manager reads the applications it
    // runs on every reconcile and applies the level to that application's log channel.
    //
    // Nothing is restarted and nothing is interrupted - which is the point, since the reason to
    // reach for this is usually that something is going wrong right now and the log either says
    // too little about it or so much that nothing else can be read.
    // An instance saying how loaded it is, which is what the autoscaler grows and shrinks a pool on.
    //
    // @par Why this is not a metric
    // It was one: the application pushed `application-utilisation` to EMO and the manager read it
    // back. EMO accumulates samples in memory and writes a row only when its averaging bucket
    // closes - every `euclid.modules.emo.average-period` seconds, five minutes as shipped - so a
    // figure reported every fifteen seconds reached the autoscaler up to five minutes later, and
    // scaling was late by that much in both directions.
    //
    // @par
    // Utilisation is a control signal, not a measurement to graph. The monitoring store is built to
    // aggregate for cheap retention, and shortening its bucket to serve a control loop would cost
    // twenty times the rows for every metric euclid keeps in order to fix one. So this writes to
    // the instance record the manager already reads on every reconcile, and the application goes on
    // pushing the same numbers to EMO for the history and the dashboards.
    //
    // @par Who may report
    // Only for itself. An application that could report another's load could make somebody else's
    // pool grow to maxInstances or shrink to its floor. The pool is taken from the caller's own
    // identity rather than from the body: an application deployed without a named user runs as
    // "app-<runtimeName>", which says which pool it is; one deployed with a user of its own has to
    // name the application, and that application has to be the one that runs as the caller.
    // ── Worker nodes ────────────────────────────────────────────────────────────────────────────
    //
    // The four a worker calls, and the three an operator does. See docs/worker-nodes.md §7.
    //
    // All of them are ordinary signed requests through the gateway, which is the point: the audit
    // trail, the role concept and the permission vocabulary apply without a new mechanism, and a
    // worker is a euclid client rather than a module.

    namespace {

        // How long a lease is good for, and how long silence before a node is not considered live.
        //
        // Forty-five seconds against a ten-second tick gives a worker three chances to renew
        // before it gives up, and matches the freshness window the autoscaler already uses for
        // load reports. Both are the master's to decide - a worker is told the deadline, it does
        // not choose one.
        std::chrono::seconds leasePeriod() {
            return std::chrono::seconds{std::max(1L, Core::Configuration::instance().getOr<long>("euclid.modules.eap.node-lease-seconds", 45))};
        }


        // The node a worker is calling about, checked against who is calling.
        //
        // Every worker action names its node, and every one of them has to establish that the
        // caller is the principal that registered it - otherwise a worker could renew another
        // node's leases, report on its instances, or ask for its credentials. See
        // Entity::EAP::Node::principal.
        struct NodeClaim {
            std::optional<Database::Entity::EAP::Node> node;
            std::optional<response<string_body> > refusal;
        };

        // The node this session speaks as when it gives that name - see NodeId::OfSession().
        Database::Entity::EAP::NodeId sessionNode(const request<string_body> &req, const AuthResult &auth, const std::string &name) {
            return Database::Entity::EAP::NodeId::OfSession(std::string(req["x-euclid-region"]), auth.user->accountId,
                                                            std::string(req["x-euclid-namespace"]), name);
        }

        // A worker's own node: the one registered under its whole identity or, the first time a
        // worker calls after an upgrade, the registration from before nodes had one - which is
        // given its scope here together with the slots it holds. Without that a worker that ran
        // through the upgrade would find itself unregistered and holding nothing, and stop
        // everything it is running.
        std::optional<Database::Entity::EAP::Node> ownNode(const Database::Entity::EAP::NodeId &id, const std::string &principal) {

            const auto repository = Database::RepositoryFactory::instance().eapRepository();
            if (auto node = repository->findNode(id); node.has_value()) return node;
            if (!repository->adoptNode(id, principal)) return std::nullopt;

            auto node = repository->findNode(id);
            if (!node.has_value()) return std::nullopt;

            // The leases as they stand. A slot of an application this node does not serve any more
            // is left as it is: nobody renews it, so the manager places it elsewhere once its lease
            // has run out, which is also when this worker has stopped it for certain.
            const auto modules = Database::RepositoryFactory::instance().emmRepository();
            long slots = 0;
            for (const auto &module: modules->findAll()) {
                std::optional<Application> application;
                for (const auto &instance: module.instances) {
                    if (instance.assignedTo != id.name) continue;
                    if (!application.has_value()) application = repository->findApplicationByRuntimeName(module.name);
                    if (!application.has_value() || !Database::Entity::EAP::ServesApplication(*node, *application)) continue;
                    if (modules->assignInstance(module.name, instance.instanceId, id.key(), instance.leaseExpiresAt)) ++slots;
                }
            }
            log_info << "EAP gave a registration its scope, node: " << id.key() << ", slots: " << slots;
            return node;
        }

        // The node an operator means. By name, or by the whole identity list-nodes answers as "id"
        // when the name is not enough.
        //
        // A node of another namespace than the session's is only found by somebody who may do this
        // there too, so draining "worker-1" while working in dev cannot take prod's out of service.
        // Asked of the same gate the request came through, with the node's namespace in place of
        // the session's. The session's own node wins over another of the same name.
        NodeClaim operatorNode(const request<string_body> &req, const AuthResult &auth, const std::string &nameOrId) {

            if (nameOrId.empty()) {
                return {.node = std::nullopt, .refusal = EapServer::ErrorResponse(req, status::bad_request, "node is required")};
            }

            const auto own = sessionNode(req, auth, nameOrId);
            std::vector<Database::Entity::EAP::Node> found;
            for (const auto &node: Database::RepositoryFactory::instance().eapRepository()->listNodes(auth.user->accountId)) {
                if (node.name != nameOrId && node.key() != nameOrId) continue;
                if (node.id() == own) return {.node = node, .refusal = std::nullopt};
                if (node.nameSpace != own.nameSpace) {
                    auto there = req;
                    there.set("x-euclid-namespace", node.nameSpace);
                    if (EapServer::Authorize(there).has_value()) continue;
                }
                found.push_back(node);
            }

            if (found.empty()) {
                return {.node = std::nullopt, .refusal = EapServer::ErrorResponse(req, status::not_found, "Node is not registered, node: " + nameOrId)};
            }
            if (found.size() > 1) {
                std::string ids;
                for (const auto &node: found) ids += (ids.empty() ? "" : ", ") + node.key();
                return {.node = std::nullopt,
                        .refusal = EapServer::ErrorResponse(req, status::conflict,
                                                            "Several nodes are called '" + nameOrId + "'; name one by its id: " + ids)};
            }
            return {.node = found.front(), .refusal = std::nullopt};
        }

        NodeClaim claimNode(const request<string_body> &req, const AuthResult &auth, const boost::json::object &obj) {

            const auto name = stringField(obj, "node");
            if (name.empty()) {
                return {.node = std::nullopt,
                        .refusal = EapServer::ErrorResponse(req, status::bad_request, "node is required")};
            }

            const auto node = ownNode(sessionNode(req, auth, name), auth.user->userId);
            if (!node.has_value()) {
                // A worker whose registration is gone has to register again rather than carry on
                // renewing into nothing, so this is worth distinguishing from a refusal.
                return {.node = std::nullopt,
                        .refusal = EapServer::ErrorResponse(req, status::not_found, "Node is not registered, node: " + name)};
            }
            if (!node->principal.empty() && node->principal != auth.user->userId) {
                return {.node = std::nullopt,
                        .refusal = EapServer::ErrorResponse(req, status::forbidden,
                                                            "Node '" + name + "' is registered to another principal")};
            }
            return {.node = node, .refusal = std::nullopt};
        }

        // The applications a node is actually running: which application, what the manager runs it
        // as, and how many of its instances this node is holding.
        //
        // Read off the slots and nowhere else. An application's own `nodes` is the other direction -
        // where it *may* be placed - and answers this wrongly in both: an application allowed
        // anywhere names no node at all, and a named node is still not placed on while it is drained.
        //
        // Pools that are not applications are skipped rather than reported without an id: the
        // manager's own modules are not placed on a worker, and a node holding one would be a record
        // nobody can act on.
        //
        // Deliberately not on list-nodes, which this would make a walk of every pool per row: a
        // listing is read to find a node, not to read what is on it.
        boost::json::array nodeApplications(const Database::Entity::EAP::Node &node) {

            const auto repository = Database::RepositoryFactory::instance().eapRepository();

            boost::json::array applications;
            for (const auto &module: Database::RepositoryFactory::instance().emmRepository()->findAll()) {

                long placed = 0;
                long running = 0;
                for (const auto &instance: module.instances) {
                    if (!instance.isAssignedTo(node.key())) continue;
                    ++placed;
                    if (instance.state == Database::Entity::ModuleState::RUNNING) ++running;
                }
                if (placed == 0) continue;

                const auto application = repository->findApplicationByRuntimeName(module.name);
                if (!application.has_value()) continue;
                // A runtime name is installation-wide while a node belongs to an account, so the
                // account is checked rather than assumed from the pool having been found: a slot
                // from before nodes had a scope says only a name, which another account may use too.
                if (application->accountId != node.accountId) continue;

                applications.push_back(boost::json::object{
                        {"applicationId", application->applicationId},
                        {"runtimeName", module.name},
                        {"namespace", application->nameSpace},
                        {"runtime", RuntimeToString(application->runtime)},
                        // Slots this node holds, and the ones actually serving out of them. Both,
                        // because a node holding four slots and running none is the state worth
                        // seeing, and a single count cannot say it.
                        {"instances", placed},
                        {"running", running}});
            }
            return applications;
        }

        boost::json::object nodeToJson(const Database::Entity::EAP::Node &node) {

            boost::json::object labels;
            for (const auto &[key, value]: node.labels) labels[key] = value;

            return boost::json::object{
                    // The whole identity, which is what names this node to get-node, drain-node,
                    // delete-node and assign-instance when its name alone is several nodes'.
                    {"id", node.key()},
                    {"name", node.name},
                    {"region", node.region},
                    {"accountId", node.accountId},
                    // Empty for a node that serves every namespace of its account.
                    {"namespace", node.nameSpace},
                    {"address", node.address},
                    {"principal", node.principal},
                    {"labels", labels},
                    {"cpuCount", node.cpuCount},
                    {"memoryMb", node.memoryMb},
                    // The machine's installed memory and how much of it was in use at the last
                    // renewal, both in MiB - "64 GB / 128 GB". memoryMb above is what applications
                    // are offered, which is less. 0 for a node that has not said.
                    {"memoryTotalMb", node.memoryTotalMb},
                    {"memoryUsedMb", node.memoryUsedMb},
                    // The one-minute figure from the node's last heartbeat, set by the same tick
                    // that set lastSeen - so it is exactly as current as lastSeen says it is.
                    // Reported here as well as pushed to EMO because the gauge is not an answer for
                    // every node: one sharing the manager's host publishes none of them (see
                    // sharesThisHost in handleRenewNode), and reading it back from monitoring would
                    // mean a query per node for what the record already holds.
                    //
                    // Zero for a heartbeat that carried no reading, which is also what an idle
                    // machine reports. The two are not told apart here, any more than placement
                    // tells them apart - it reads absent as idle on purpose.
                    {"loadAverage", node.loadAverage},
                    {"version", node.version},
                    {"os", node.os},
                    {"arch", node.arch},
                    {"drained", node.drained},
                    {"live", node.isLive(leasePeriod())},
                    {"lastSeen", Core::DateTimeUtils::ToISO8601(node.lastSeen)},
            };
        }

    }// namespace

    // Announces a node. Idempotent: this is what a worker does every time it starts, and a
    // restarted worker has to come back as the node it was or it abandons the instances it is
    // still running.
    static response<string_body> handleRegisterNode(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "register-node");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EapServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");

        const auto &obj = jv.as_object();
        const auto name = stringField(obj, "node");
        if (name.empty()) return EapServer::ErrorResponse(req, status::bad_request, "node is required");

        const auto repository = Database::RepositoryFactory::instance().eapRepository();

        // The name is bound to whoever registered it first. Taking it over would hand this caller
        // the other node's assignments and, through issue-instance-credentials, the application
        // credentials that go with them.
        //
        // A registration from before nodes had a scope holds its name as well, until its own worker
        // has called and been given one: taken now, that worker would find its name gone and stop
        // what it is running.
        const auto id = sessionNode(req, auth, name);
        auto existing = ownNode(id, auth.user->userId);
        if (!existing.has_value()) existing = repository->findNode({.accountId = id.accountId, .name = name});
        if (existing.has_value() && !existing->principal.empty() && existing->principal != auth.user->userId) {
            return EapServer::ErrorResponse(req, status::conflict,
                                            "Node '" + name + "' is registered to another principal; delete the registration to move the name");
        }

        Database::Entity::EAP::Node node;
        node.name = name;
        node.accountId = id.accountId;
        // What this node serves, from the session it registers with - see Node::nameSpace.
        node.region = id.region;
        node.nameSpace = id.nameSpace;
        node.principal = auth.user->userId;
        node.cpuCount = obj.contains("cpuCount") ? obj.at("cpuCount").to_number<long>() : 0;
        node.memoryMb = obj.contains("memoryMb") ? obj.at("memoryMb").to_number<long>() : 0;
        node.memoryTotalMb = obj.contains("memoryTotalMb") ? obj.at("memoryTotalMb").to_number<long>() : 0;
        node.memoryUsedMb = obj.contains("memoryUsedMb") ? obj.at("memoryUsedMb").to_number<long>() : 0;
        node.version = stringField(obj, "version");
        node.os = stringField(obj, "os");
        node.arch = stringField(obj, "arch");
        node.address = stringField(obj, "address");
        node.lastSeen = std::chrono::system_clock::now();

        if (const auto labels = obj.if_contains("labels"); labels != nullptr && labels->is_object()) {
            for (const auto &label: labels->as_object()) {
                if (label.value().is_string()) node.labels.emplace(label.key(), std::string(label.value().as_string()));
            }
        }

        const auto stored = repository->upsertNode(node);

        // A worker that has just started runs nothing yet, so a job run still open on this node
        // belonged to its previous process and ended with it, unseen. Only on a start: a worker
        // re-registering because the master forgot it is still running its instances.
        if (const auto *starting = obj.if_contains("starting"); starting != nullptr && starting->is_bool() && starting->as_bool()) {
            if (const auto lost = repository->abandonJobRunsOnNode(id, std::chrono::system_clock::now(),
                                                                   "the worker on " + name + " restarted; how the run ended was not seen");
                lost > 0) {
                log_warning << "Job runs left open by the previous worker on node " << name << " closed as LOST: " << lost;
            }
        }

        log_info << "EAP RegisterNode, node: " << stored.key() << ", address: " << stored.address << ", principal: " << stored.principal
                 << ", cpus: " << stored.cpuCount << ", memoryMb: " << stored.memoryMb << ", version: " << stored.version << ", os: " << stored.os << ", arch: " << stored.arch;

        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                                                {"node", nodeToJson(stored)},
                                                                {"leaseSeconds", leasePeriod().count()}}));
    }

    // The labels of a figure a node reports about itself: its name, and the account and namespace
    // that tell it from another of that name - two accounts' "worker-1" are two machines, and
    // accumulated into one series they average into neither. No namespace label for a node that
    // serves every one.
    static std::map<std::string, std::string> nodeLabels(const std::string &label, const Database::Entity::EAP::Node &node) {
        std::map<std::string, std::string> labels{{label, node.name}, {"account", node.accountId}};
        if (!node.nameSpace.empty()) labels["namespace"] = node.nameSpace;
        return labels;
    }

    // Records what a node says each of its application instances costs - CPU and memory, by pid -
    // as gauges labelled with the application, the instance, the node and the pid.
    //
    // Published here rather than pushed by the worker for the reason the host figures are: the
    // labels come from the master's own records. An entry is recorded only for a slot assigned to
    // the node that sent it, so a worker can report on what it runs and cannot put figures on
    // another node's instances or invent an application. Unlike the host figures, these are
    // recorded for the local node too - the monitoring module measures that host, but not the
    // applications on it.
    //
    // Each figure only when it was sent: the first renewal after an instance starts carries no
    // CPU percentage, and a recorded zero would read as an idle instance.
    //
    // The cgroup figures - docs/resource-limits.md §9 - beside the pid ones rather than instead of
    // them: a cgroup is charged page cache a pid's resident size is not, it remembers its peak, and
    // it counts the OOM killer's visits. Sent only by a worker whose unit delegates its cgroup.
    static void recordInstanceUsage(const boost::json::object &body, const Database::Entity::EAP::Node &reporting,
                                    const std::map<std::string, std::string> &applicationOf) {

        const auto &node = reporting.name;

        // The worker's whole cgroup, every instance on the node and the worker itself: the figure
        // the OOM killer and a MemoryMax= on the unit go by. Recorded for the local node too - the
        // monitoring module measures the host, not what is charged to one service on it.
        const auto nodeGauge = [&body, &reporting](const std::string &name, const char *field) {
            if (const auto *figure = body.if_contains(field); figure != nullptr && figure->is_number()) {
                Core::Monitoring::MetricEventBus::instance().sigMetricGaugeWithLabels(name, nodeLabels("node", reporting), figure->to_number<double>());
            }
        };
        nodeGauge("node-applications-memory-mb", "cgroupMemoryMb");
        nodeGauge("node-applications-memory-peak-mb", "cgroupMemoryPeakMb");
        nodeGauge("node-applications-memory-limit-mb", "cgroupMemoryMaxMb");
        nodeGauge("node-applications-oom-kills", "cgroupOomKills");

        const auto *entries = body.if_contains("instanceUsage");
        if (entries == nullptr || !entries->is_array()) return;

        for (const auto &value: entries->as_array()) {
            if (!value.is_object()) continue;
            const auto &entry = value.as_object();

            const auto instanceId = stringField(entry, "instanceId");
            const auto application = applicationOf.find(instanceId);
            if (application == applicationOf.end()) continue;

            const auto *pid = entry.if_contains("pid");
            if (pid == nullptr || !pid->is_number()) continue;

            const std::map<std::string, std::string> labels{{"application", application->second},
                                                            {"instance", instanceId},
                                                            {"node", node},
                                                            {"pid", std::to_string(pid->to_number<long long>())}};

            const auto gauge = [&labels, &entry](const std::string &name, const char *field) {
                if (const auto *figure = entry.if_contains(field); figure != nullptr && figure->is_number()) {
                    Core::Monitoring::MetricEventBus::instance().sigMetricGaugeWithLabels(name, labels, figure->to_number<double>());
                }
            };
            gauge("application-cpu-usage", "cpuUsage");
            gauge("application-memory-usage-real-mb", "memoryRealMb");
            gauge("application-memory-usage-virtual-mb", "memoryVirtualMb");
            gauge("application-memory-usage-percent", "memoryPercent");
            gauge("application-memory-cgroup-mb", "cgroupMemoryMb");
            gauge("application-memory-peak-mb", "cgroupMemoryPeakMb");
            gauge("application-memory-limit-mb", "cgroupMemoryMaxMb");
            gauge("application-cpu-limit-cores", "cgroupCpuLimit");
            gauge("application-cpu-throttled-percent", "cpuThrottledPercent");
            gauge("application-tasks", "tasks");
            gauge("application-tasks-limit-hits", "tasksLimitHits");
            gauge("application-open-files", "openFiles");
            gauge("application-oom-kills", "oomKills");
        }
    }

    // Renews every lease this node holds and answers with what it should be running.
    //
    // One call on purpose: the heartbeat and the "what should I be running" poll are the same
    // request, so there is no way to be heartbeating and not reconciling.
    static response<string_body> handleRenewNode(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "renew-node");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EapServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");

        auto claim = claimNode(req, auth, jv.as_object());
        if (claim.refusal.has_value()) return *claim.refusal;

        const auto now = std::chrono::system_clock::now();
        const auto expiry = now + leasePeriod();

        const auto repository = Database::RepositoryFactory::instance().eapRepository();
        const auto modules = Database::RepositoryFactory::instance().emmRepository();

        // The load average travels with the heartbeat because it is the same call and the same
        // tick - a separate action for one number would be a second request per node per tick.
        // Absent reads as zero, which is idle: optimistic, and the right direction, because this
        // only ever breaks a tie between nodes already running the same number of instances.
        const auto loadAverage = jv.as_object().contains("loadAverage")
                                         ? jv.as_object().at("loadAverage").to_number<double>()
                                         : 0.0;

        // The machine's memory, installed and in use, for the node pages' "used / total". On the
        // record rather than only a gauge for the reason the load average is: the local node sends
        // no host gauges (sharesThisHost below), and a page of nodes would otherwise be a
        // monitoring query per node. Absent from a worker older than the fields.
        const auto memoryField = [&jv](const char *name) -> std::optional<long> {
            const auto *value = jv.as_object().if_contains(name);
            if (value == nullptr || !value->is_number()) return std::nullopt;
            const auto mb = value->to_number<long>();
            return mb > 0 ? std::optional<long>(mb) : std::nullopt;
        };

        std::ignore = repository->touchNode(claim.node->id(), now, loadAverage,
                                            memoryField("memoryTotalMb"), memoryField("memoryUsedMb"));

        // What the node says about its own health, recorded under the same metric names the
        // monitoring module records the manager's host under - so anything that reads
        // "system-cpu-usage" gets every host in the installation rather than only the one EMO
        // happens to run on, which is the whole point of those series being labelled by host.
        //
        // Published here rather than pushed by the worker because emo:push-metrics is
        // unauthenticated by design - a module-to-module call over a Unix socket - and because the
        // host label is written from the node this request authenticated as. A worker can be wrong
        // about its own load; it cannot claim to be another machine. EAP runs a MetricsPusher, so
        // these reach EMO on its next tick like any other module's.
        //
        // Each one only when the node sent it: a platform with no reading sends nothing, and a
        // recorded zero would be indistinguishable from an idle host.
        //
        // And nothing at all from a node that shares this host with the monitoring module, which
        // already measures it. Two series for one machine is the mildest version of that - the
        // local node registers as "local", so its figures would sit beside the same machine's
        // under its host name as though they were two hosts. A worker that took the default node
        // name is the worse one: identical labels, so EMO accumulates both samplers into one
        // series, and since a worker renews every 10s against EMO's 60s period the mean comes out
        // weighted six to one towards the worker's readings rather than wrong in an obvious way.
        const auto sharesThisHost = claim.node->labels.contains("local")
                                    || claim.node->name == Core::SystemUtils::GetHostName();

        if (!sharesThisHost) {
            const auto &object = jv.as_object();
            const auto host = nodeLabels("host", *claim.node);

            const auto gauge = [&host](const std::string &name, const double value) {
                Core::Monitoring::MetricEventBus::instance().sigMetricGaugeWithLabels(name, host, value);
            };

            if (object.contains("cpuUsage")) gauge("system-cpu-usage", object.at("cpuUsage").to_number<double>());
            if (object.contains("memoryUsage")) gauge("system-memory-usage-percent", object.at("memoryUsage").to_number<double>());

            // A Windows node's queue, under the names EmoServer records a Windows host's under, so a
            // Windows worker draws the same series as a Windows manager would.
            if (const auto *queue = object.if_contains("processorQueueLength"); queue != nullptr && queue->is_number()) {
                const auto length = queue->to_number<double>();
                gauge("system-processor-queue-length", length);
                const auto cores = object.contains("cpuCount") ? object.at("cpuCount").to_number<long>() : claim.node->cpuCount;
                if (cores > 0) gauge("system-processor-queue-per-core", length / static_cast<double>(cores));
            }

            // An estimated load - a Windows node's, see WorkerClient::Renew - is placement's input
            // and nothing more. Recorded as a load average it would sit in a series of kernel
            // figures looking like one; the queue above is what Windows actually measured.
            const auto estimated = object.contains("loadEstimated") && object.at("loadEstimated").is_bool()
                                   && object.at("loadEstimated").as_bool();

            // Three series labelled by the window they average over, exactly as EmoServer records
            // them: the host says whose figure it is and the interval says which of the three the
            // kernel reports, and spiking or subsiding is the difference between them.
            if (!estimated && (loadAverage > 0.0 || object.contains("loadAverage5m"))) {
                const auto loadGauge = [&host](const std::string &interval, const double value) {
                    auto labels = host;
                    labels["interval"] = interval;
                    Core::Monitoring::MetricEventBus::instance().sigMetricGaugeWithLabels("system-load-average", labels, value);
                };
                loadGauge("1m", loadAverage);
                if (object.contains("loadAverage5m")) loadGauge("5m", object.at("loadAverage5m").to_number<double>());
                if (object.contains("loadAverage15m")) loadGauge("15m", object.at("loadAverage15m").to_number<double>());
            }

            // The one-minute figure over the core count, which is the series worth alerting on:
            // one is the saturation point whatever the hardware. The count the load was read
            // against if the node sent one, and the count it registered with otherwise.
            if (const auto cores = object.contains("cpuCount")
                                           ? static_cast<long>(object.at("cpuCount").to_number<long>())
                                           : static_cast<long>(claim.node->cpuCount);
                !estimated && cores > 0 && loadAverage > 0.0) {
                gauge("system-load-per-core", loadAverage / static_cast<double>(cores));
            }
        }

        // Only slots still assigned to this node, which is what makes a partition safe with no
        // extra rule: a worker whose lease lapsed and whose slot was re-placed extends nothing,
        // finds the slot absent below, and stops the process.
        const auto renewed = modules->renewInstanceLeases(claim.node->key(), expiry);

        boost::json::array assigned;

        // The application behind each slot this node holds, by instance id - what an instance's
        // usage below is labelled with, and the check that the node is reporting on its own slots.
        std::map<std::string, std::string> applicationOf;

        for (const auto &module: modules->findAll()) {
            for (const auto &instance: module.instances) {
                if (instance.assignedTo != claim.node->key()) continue;

                // The application behind the pool, so the worker has something to fetch and run.
                // A slot whose application is gone is left out rather than reported: the worker
                // would have nothing to do with it but stop it, which is what its absence says.
                const auto application = repository->findApplicationByRuntimeName(module.name);
                if (!application.has_value()) continue;
                applicationOf[instance.instanceId] = application->applicationId;

                boost::json::array arguments;
                for (const auto &argument: application->arguments) arguments.push_back(boost::json::value(argument));

                // The object's own size and content hash, read from ESM's row as the manager reads
                // them for its own applications. The size is what decides whether the artifact is
                // fetched in one call or in parts - a worker that did not know it fetched everything
                // in one, which ESM refuses for anything at or above the part size - and the hash is
                // what tells a worker its copy is already the build to run.
                const auto object = Database::RepositoryFactory::instance().esmRepository()->findObjectByBucketAndKey(
                        application->bucketErn, application->artifactKey);

                boost::json::object environment;
                for (const auto &[name, value]: Database::Entity::EAP::ApplicationEnvironment(*application, true)) environment[name] = value;

                // §7 describes this as the tuple (instanceId, applicationId, revision), which is
                // what a worker needs to *decide*. What it needs to *act* is everything below: the
                // artifact to fetch and the runtime to hand it to. Sent here rather than fetched
                // per instance with get-application, because the master has already read the
                // definition to get this far and a worker asking again would be one extra round
                // trip per instance per tick for data that cannot have changed in between.
                assigned.push_back(boost::json::object{
                        {"instanceId", instance.instanceId},
                        {"applicationId", application->applicationId},
                        {"runtimeName", module.name},
                        // What the manager compares to decide an instance is running the wrong
                        // build - see touchApplication. The worker carries it so a redeploy is a
                        // restart rather than a re-download that nothing acts on.
                        {"revision", Core::DateTimeUtils::ToISO8601(application->modified)},
                        {"leaseExpiresAt", Core::DateTimeUtils::ToISO8601(expiry)},
                        {"bucketErn", application->bucketErn},
                        {"artifactKey", application->artifactKey},
                        {"artifactSize", object.has_value() ? object->size : 0L},
                        {"md5Sum", object.has_value() ? object->md5Sum : application->md5Sum},
                        {"runtime", RuntimeToString(application->runtime)},
                        // What an exit means on the far end: a JOB that exits 0 has finished and
                        // is not restarted, a PROCESS that exits has crashed. See
                        // Reconciler::Assignment::type.
                        {"type", Database::Entity::EAP::ApplicationTypeToString(application->type)},
                        // What the slot last reported. A worker that has just started knows nothing
                        // of its slots' past, and a JOB slot that says COMPLETED has finished and is
                        // only waiting for the manager to take it away - not one to run again.
                        {"state", Database::Entity::ModuleStateToString(instance.state)},
                        // The application's own command, which overrides the runtime's
                        // interpreter on a node exactly as it does on the manager.
                        {"command", application->command},
                        {"arguments", arguments},
                        // The definition's half of the process environment - exactly the one the
                        // manager starts its own applications with, an operator-named user's access
                        // key included, so an application behaves the same wherever it is placed.
                        // The worker adds the host's half itself.
                        {"environment", environment},
                        // What the worker labels the instance's output with, so a line from a node
                        // carries the same account and namespace a line from the manager would.
                        {"accountId", application->accountId},
                        {"nameSpace", application->nameSpace},
                        // The level set with set-log-level, which the worker applies to the
                        // instance's channel. Not part of the revision, so changing it restarts
                        // nothing - here or on the manager.
                        {"logLevel", application->logLevel},
                        // The instance's memory ceiling in MiB, 0 for none, which the worker makes
                        // its cgroup's memory.max when it starts the instance. Not part of the
                        // revision, so set-application-limits restarts nothing.
                        {"memoryLimitMb", application->memoryLimitMb},
                        // And its CPU ceiling in cores, 0 for none: the group's cpu.max.
                        {"cpuLimit", application->cpuLimit},
                });
            }
        }

        recordInstanceUsage(jv.as_object(), *claim.node, applicationOf);

        log_debug << "EAP RenewNode, node: " << claim.node->key() << ", renewed: " << renewed
                  << ", assigned: " << assigned.size();

        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                                                {"node", claim.node->name},
                                                                {"leaseSeconds", leasePeriod().count()},
                                                                {"leaseExpiresAt", Core::DateTimeUtils::ToISO8601(expiry)},
                                                                {"instances", assigned}}));
    }

    // What a node reports about one slot it is running: where the process is, its pid, its port
    // and its state. The worker's half of what spawnInstance writes locally.
    static response<string_body> handleReportNodeInstance(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "report-node-instance");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EapServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");

        const auto &obj = jv.as_object();
        auto claim = claimNode(req, auth, obj);
        if (claim.refusal.has_value()) return *claim.refusal;

        const auto instanceId = stringField(obj, "instanceId");
        const auto runtimeName = stringField(obj, "runtimeName");
        if (instanceId.empty() || runtimeName.empty()) {
            return EapServer::ErrorResponse(req, status::bad_request, "instanceId and runtimeName are required");
        }

        const auto state = Database::Entity::ModuleStateFromString(stringField(obj, "state", "RUNNING"));

        // When the process started, as the worker saw it spawn; only a running instance has one.
        // A worker too old to send it reports a start just the same, so now - the report follows
        // the spawn by moments - is closer to the truth than leaving the previous process's start
        // standing, or none at all.
        std::chrono::system_clock::time_point startedAt{};
        if (state == Database::Entity::ModuleState::RUNNING) {
            const auto reported = stringField(obj, "startedAt");
            startedAt = reported.empty() ? std::chrono::system_clock::now() : Core::DateTimeUtils::FromISO8601(reported);
        }

        const auto modules = Database::RepositoryFactory::instance().emmRepository();
        if (!modules->reportInstanceFromNode(runtimeName, instanceId, claim.node->key(),
                                             stringField(obj, "host"),
                                             obj.contains("pid") ? static_cast<int>(obj.at("pid").to_number<long>()) : -1,
                                             obj.contains("httpPort") ? static_cast<int>(obj.at("httpPort").to_number<long>()) : 0,
                                             state, startedAt)) {
            // Refused rather than silently dropped: a worker reporting on a slot that is not its
            // own is a worker whose lease lapsed and whose work was re-placed, and it needs to
            // learn that from the answer rather than carry on.
            return EapServer::ErrorResponse(req, status::conflict,
                                            "Instance '" + instanceId + "' is not assigned to node '" + claim.node->key() + "'");
        }

        // A process that ended on its own, which the worker starts again in the same slot after its
        // backoff - the one kind of restart nobody asked for. Counted here, where the worker says
        // so, under the application's id rather than its runtime name: the id is what a person
        // writes an alert rule for. The manager records the same metric for module instances.
        //
        // An OOM kill the worker has given up on is counted too, although it is not started again:
        // it is the case somebody most needs to hear about.
        const auto stateName = stringField(obj, "state", "RUNNING");
        const bool crashed = state == Database::Entity::ModuleState::CRASHED || state == Database::Entity::ModuleState::OOM_KILLED;
        const bool started = state == Database::Entity::ModuleState::RUNNING;
        const bool ended = Database::Entity::EAP::EndsJobRun(stateName);
        if (!crashed && !started && !ended) return EapServer::JsonResponse(req, status::ok);

        // Looked up once for both uses below, and only for a report that needs it: a start or an
        // end, a handful a minute, never the heartbeat.
        const auto eap = Database::RepositoryFactory::instance().eapRepository();
        const auto application = eap->findApplicationByRuntimeName(runtimeName);

        if (crashed) {
            Core::Monitoring::MetricEventBus::instance().sigMetricRate("instance-restarts", "application",
                                                                       application.has_value() ? application->applicationId : runtimeName);
        }

        // A job's run history: the start opens a row, the end closes it. Only for a JOB - a
        // service's starts and stops are its uptime, which the instance record already says, and
        // a row per restart of every pool would be a log nobody asked for.
        //
        // Never a reason to refuse the report: the slot's state is written above, and a history
        // row that could not be is said in the log and lost.
        if (application.has_value() && application->type == Database::Entity::EAP::ApplicationType::JOB) {
            if (started) {
                Database::Entity::EAP::JobRun run;
                run.accountId = application->accountId;
                run.nameSpace = application->nameSpace;
                run.applicationId = application->applicationId;
                run.runtimeName = runtimeName;
                run.instanceId = instanceId;
                run.node = claim.node->name;
                run.nodeKey = claim.node->key();
                run.host = stringField(obj, "host");
                run.pid = obj.contains("pid") ? obj.at("pid").to_number<long>() : -1;
                run.startedAt = startedAt;
                run.expiresAt = startedAt + jobHistoryRetention();
                if (!eap->startJobRun(run)) {
                    log_warning << "EAP could not record a job run, applicationId: " << application->applicationId << ", instanceId: " << instanceId;
                }
            } else if (ended) {
                // No open row is ordinary for a run that started before history was kept, and
                // for the STOPPED a worker sends when it lets go of a slot whose job had finished.
                std::ignore = eap->finishJobRun(instanceId, stateName, stringField(obj, "exit"), std::chrono::system_clock::now());
            }
        }

        return EapServer::JsonResponse(req, status::ok);
    }

    // The credentials for one instance this node has been assigned.
    //
    // The master mints and the worker receives, which is the whole of §3.2. A worker must never
    // hold HttpActionServer::JwtSecret(): anything holding it can mint a token for any principal
    // in the installation, including admin, offline and unloggably - so distributing it would make
    // every worker host a full compromise of the control plane.
    static response<string_body> handleIssueInstanceCredentials(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "issue-instance-credentials");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EapServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");

        const auto &obj = jv.as_object();
        auto claim = claimNode(req, auth, obj);
        if (claim.refusal.has_value()) return *claim.refusal;

        const auto instanceId = stringField(obj, "instanceId");
        const auto runtimeName = stringField(obj, "runtimeName");
        if (instanceId.empty() || runtimeName.empty()) {
            return EapServer::ErrorResponse(req, status::bad_request, "instanceId and runtimeName are required");
        }

        const auto modules = Database::RepositoryFactory::instance().emmRepository();
        const auto module = modules->findByName(runtimeName);
        if (!module.has_value()) {
            return EapServer::ErrorResponse(req, status::not_found, "No such pool, runtimeName: " + runtimeName);
        }

        // The slot has to be this node's, and its lease has to be live. Both, because the first
        // alone would let a worker whose lease lapsed keep minting fresh credentials for work that
        // has been re-placed - and a credential outliving the claim it was issued under is exactly
        // what a lease is for.
        const auto slot = std::ranges::find_if(module->instances, [&instanceId](const auto &candidate) {
            return candidate.instanceId == instanceId;
        });
        if (slot == module->instances.end() || slot->assignedTo != claim.node->key()) {
            return EapServer::ErrorResponse(req, status::forbidden,
                                            "Instance '" + instanceId + "' is not assigned to node '" + claim.node->key() + "'");
        }
        if (slot->leaseHasExpired()) {
            return EapServer::ErrorResponse(req, status::conflict,
                                            "The lease on instance '" + instanceId + "' has expired; renew before asking for credentials");
        }

        const auto repository = Database::RepositoryFactory::instance().eapRepository();
        const auto application = repository->findApplicationByRuntimeName(runtimeName);
        if (!application.has_value()) {
            return EapServer::ErrorResponse(req, status::not_found, "No application behind pool " + runtimeName);
        }

        // Exactly the blob the manager writes to disk itself - one function makes both, see
        // Core::Launch::IssueCredentials - so a worker writes the same file an application already
        // expects to read, and the refresh rule carries over unchanged.
        // The namespace by the same fallback the manager uses, so an application resolves names
        // the same way whichever host it is on. The endpoint in the blob is this host's view of the
        // gateway; a worker replaces it with its own, which is the one that works from there.
        const auto credentials = Core::Launch::IssueCredentials({.userId = application->userId,
                                                                 .accountId = application->accountId,
                                                                 .region = application->region,
                                                                 .nameSpace = Database::Entity::EAP::ApplicationNamespace(*application)});

        log_info << "EAP IssueInstanceCredentials, node: " << claim.node->key() << ", instance: " << instanceId
                 << ", application: " << application->applicationId;

        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(credentials));
    }

    // Gives one slot to a node, with a deadline on the claim. The operator's half of step 4: there
    // is no placement yet, so the master is told by hand.
    static response<string_body> handleAssignInstance(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "assign-instance");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EapServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");

        const auto &obj = jv.as_object();
        const auto instanceId = stringField(obj, "instanceId");
        const auto runtimeName = stringField(obj, "runtimeName");
        if (instanceId.empty() || runtimeName.empty()) {
            return EapServer::ErrorResponse(req, status::bad_request, "instanceId and runtimeName are required");
        }

        // Empty takes the slot back to the manager's own host, which is a legitimate thing to ask
        // for - so absent and empty mean different things here, as they do for a namespace.
        const auto nodeName = stringField(obj, "node");

        std::string assignTo;
        if (!nodeName.empty()) {
            const auto named = operatorNode(req, auth, nodeName);
            if (named.refusal.has_value()) return *named.refusal;
            const auto &node = named.node;

            // By hand as by placement: a node runs what is in its own region, account and
            // namespace, and is handed the credentials of nothing else.
            const auto application = Database::RepositoryFactory::instance().eapRepository()->findApplicationByRuntimeName(runtimeName);
            if (!application.has_value()) {
                return EapServer::ErrorResponse(req, status::not_found, "No application behind pool " + runtimeName);
            }
            if (!Database::Entity::EAP::ServesApplication(*node, *application)) {
                return EapServer::ErrorResponse(req, status::conflict,
                                                "Node '" + node->key() + "' does not serve the region, account and namespace of " + runtimeName);
            }
            assignTo = node->key();

            // A drained node is refused a *new* assignment and keeps what it has, which is the
            // whole difference between draining and stopping.
            if (node->drained) {
                return EapServer::ErrorResponse(req, status::conflict, "Node '" + nodeName + "' is drained");
            }
        }

        const auto expiry = std::chrono::system_clock::now() + leasePeriod();

        const auto modules = Database::RepositoryFactory::instance().emmRepository();
        if (!modules->assignInstance(runtimeName, instanceId, assignTo, expiry)) {
            return EapServer::ErrorResponse(req, status::not_found,
                                            "No such instance, runtimeName: " + runtimeName + ", instanceId: " + instanceId);
        }

        log_info << "EAP AssignInstance, runtimeName: " << runtimeName << ", instance: " << instanceId
                 << ", node: " << (assignTo.empty() ? "(the manager)" : assignTo);

        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                                                {"runtimeName", runtimeName},
                                                                {"instanceId", instanceId},
                                                                {"node", nodeName},
                                                                {"leaseExpiresAt", Core::DateTimeUtils::ToISO8601(expiry)}}));
    }

    static response<string_body> handleListNodes(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "list-nodes");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::array nodes;
        for (const auto &node: Database::RepositoryFactory::instance().eapRepository()->listNodes(auth.user->accountId)) {
            nodes.push_back(nodeToJson(node));
        }

        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                                                {"nodes", nodes},
                                                                {"total", nodes.size()}}));
    }

    static response<string_body> handleGetNode(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "get-node");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EapServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");

        const auto named = operatorNode(req, auth, stringField(jv.as_object(), "node"));
        if (named.refusal.has_value()) return *named.refusal;
        const auto &node = named.node;

        // Only here, and only for one node: what a node is running is the question its own page is
        // open to answer, and it is the one thing about a node that is not on the node record.
        auto answer = nodeToJson(*node);
        answer["applications"] = nodeApplications(*node);

        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(answer));
    }

    // Removes a node's registration, which is how a node name is freed for another principal - see
    // Node::principal. Administrators only, unlike the other node actions, for exactly that reason:
    // a worker able to delete another's registration could re-register under its name and be
    // handed its assignments and credentials, which is the hole binding the name closes.
    //
    // The leases are left alone - see IEapRepository::deleteNode. A worker that is still running
    // finds itself unregistered on its next renewal and registers again, so this does not stop a
    // node; drain-node, then stopping the worker, is how one is taken out of service.
    static response<string_body> handleDeleteNode(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "delete-node");

        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EapServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");

        const auto named = operatorNode(req, auth, stringField(jv.as_object(), "node"));
        if (named.refusal.has_value()) return *named.refusal;
        const auto &name = named.node->name;

        if (!Database::RepositoryFactory::instance().eapRepository()->deleteNode(named.node->id())) {
            return EapServer::ErrorResponse(req, status::not_found, "Node is not registered, node: " + named.node->key());
        }

        log_info << "EAP DeleteNode, node: " << named.node->key() << ", user: " << auth.user->userId;

        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                                                {"node", name}, {"deleted", true}}));
    }

    // Stops new instances being placed on a node, and lets the ones it has leave as they are
    // replaced. Not a stop: the node keeps running what it has and keeps renewing, because a node
    // that downed tools on being drained would make draining an outage.
    static response<string_body> handleDrainNode(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "drain-node");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EapServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");

        const auto &obj = jv.as_object();
        const auto named = operatorNode(req, auth, stringField(obj, "node"));
        if (named.refusal.has_value()) return *named.refusal;
        const auto &name = named.node->name;

        // Absent means drain, because that is what the action is called. Sending false is how a
        // node is put back into service.
        const bool drained = !obj.contains("drained") || obj.at("drained").as_bool();

        const auto repository = Database::RepositoryFactory::instance().eapRepository();
        if (!repository->setNodeDrained(named.node->id(), drained)) {
            return EapServer::ErrorResponse(req, status::not_found, "Node is not registered, node: " + name);
        }

        log_info << "EAP DrainNode, node: " << named.node->key() << ", drained: " << (drained ? "true" : "false");

        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                                                {"node", name}, {"drained", drained}}));
    }

    static response<string_body> handleReportLoad(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "report-load");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EapServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");

        const auto &obj = jv.as_object();
        const auto instanceId = stringField(obj, "instanceId");
        if (instanceId.empty()) {
            // The manager hands every process EUCLID_INSTANCE_ID; a report that cannot say which
            // slot it came from cannot be attributed to one, and attributing it to the wrong one
            // would be worse than dropping it.
            return EapServer::ErrorResponse(req, status::bad_request, "instanceId is required - see EUCLID_INSTANCE_ID");
        }

        const auto repository = Database::RepositoryFactory::instance().eapRepository();

        // Which pool this report belongs to, asked of the application record rather than guessed
        // from the caller's name.
        //
        // It used to be guessed: a principal called "app-<x>" was taken to run a pool called "<x>".
        // That holds only while an application's id and the identity it runs as agree, and nothing
        // makes them. Observed: applicationId "parser-dev" running as "app-parser", so every report
        // was written to a pool named "parser" - which does not exist. The update matched nothing,
        // said nothing, and answered 200. Nine hundred reports in twenty minutes went nowhere, and
        // the autoscaler drove the pool on five-minute-old EMO buckets for days without one line
        // anywhere saying why.
        const auto &caller = auth.user->userId;
        const auto applicationId = stringField(obj, "applicationId");

        std::string runtimeName;
        if (!applicationId.empty()) {
            const auto ns = std::string(req["x-euclid-namespace"]);
            const auto application = repository->findApplicationByApplicationId(auth.user->accountId, ns, applicationId);
            if (!application.has_value()) {
                return EapServer::ErrorResponse(req, status::not_found, "Application not found, applicationId: " + applicationId);
            }
            // Checked whoever the caller is: an application may report for itself and nothing else,
            // or one could drive another's pool to its ceiling or its floor.
            if (application->userId != caller) {
                return EapServer::ErrorResponse(req, status::forbidden, "Not the identity application '" + applicationId + "' runs as");
            }
            runtimeName = Database::Entity::EAP::RuntimeName(*application);

        } else if (caller.starts_with("app-")) {
            // No applicationId in the body, which is what an SDK older than the field sends. The
            // old guess is all there is for those, and it is right whenever the two names agree.
            runtimeName = caller.substr(4);

        } else {
            return EapServer::ErrorResponse(req, status::bad_request,
                                            "applicationId is required when the caller is not an application's own principal");
        }

        // That the pool exists is the manager's business, not this one's: an instance reporting
        // while its record is being written is a race the update simply misses, and the next report
        // fifteen seconds later lands.
        const auto utilisation = std::clamp(doubleField(obj, "utilisation"), 0.0, 100.0);
        const auto backlog = std::max<long>(0, longField(obj, "backlog"));

        // Work started and not finished. Absent from an older SDK's report, which is why it reads
        // as zero rather than being required: a client that does not send it says nothing about
        // what it is doing, and scale-down treats it as it did before this field existed.
        const auto active = std::max<long>(0, longField(obj, "active"));

        const auto landed = Database::RepositoryFactory::instance().emmRepository()->reportInstanceLoad(
                runtimeName, instanceId, utilisation, backlog, active);

        // A report that matches no instance record is usually the race the comment above describes
        // and corrects itself. One that never matches is a pool nobody is reporting to, and that is
        // invisible from every other angle: the caller gets 200, the manager sees nothing, and the
        // autoscaler quietly falls back to a slower signal. Said once per pool, so a race costs one
        // line and a misconfiguration is not silent.
        if (!landed) {
            static std::mutex missesMutex;
            static std::set<std::string> missed;
            std::lock_guard lock(missesMutex);
            if (missed.insert(runtimeName).second) {
                log_warning << "EAP load report matched no instance, runtimeName: " << runtimeName
                            << ", instanceId: " << instanceId
                            << " - if this does not settle, no pool of that name is running and the "
                               "autoscaler is not seeing this application";
            }
        }

        log_debug << "EAP load reported, runtimeName: " << runtimeName << ", instanceId: " << instanceId
                  << ", utilisation: " << utilisation << ", backlog: " << backlog << ", active: " << active;

        boost::json::object answer;
        answer["instanceId"] = instanceId;
        answer["utilisation"] = utilisation;
        answer["backlog"] = backlog;
        answer["active"] = active;
        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(answer));
    }

    static response<string_body> handleSetLogLevel(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "set-log-level");

        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EapServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");

        const auto &obj = jv.as_object();
        const auto applicationId = stringField(obj, "applicationId");
        if (applicationId.empty()) {
            return EapServer::ErrorResponse(req, status::bad_request, "applicationId is required");
        }
        const auto ns = std::string(req["x-euclid-namespace"]);

        // An empty level puts the application back under whatever euclid.logging.channels says,
        // which is how a level set here is taken back rather than merely changed.
        const auto level = stringField(obj, "level");
        std::string canonical;
        if (!level.empty()) {
            const auto parsed = Core::LogStream::CanonicalLevel(level);
            if (!parsed.has_value()) {
                // Refused rather than defaulted: "warnign" quietly meaning "info" is an
                // application logging more than somebody asked for, and quietly meaning "off" is
                // silence nobody asked for at all.
                return EapServer::ErrorResponse(req, status::bad_request,
                                                R"(level must be "trace", "debug", "info", "warning", "error", "fatal" or "off": )" + level);
            }
            canonical = *parsed;
        }

        // Read before it is written, because the answer names the channel the level was set on -
        // and only the application itself knows what it runs under.
        const auto repo = Database::RepositoryFactory::instance().eapRepository();
        const auto application = repo->findApplicationByApplicationId(auth.user->accountId, ns, applicationId);
        if (!application.has_value() || !repo->setApplicationLogLevel(auth.user->accountId, ns, applicationId, canonical)) {
            return EapServer::ErrorResponse(req, status::not_found, "Application not found: " + applicationId);
        }
        log_info << "EAP set application log level, applicationId: " << applicationId
                 << ", level: " << (canonical.empty() ? "(configured default)" : canonical);

        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                                                {"applicationId", applicationId},
                                                                {"logLevel", canonical},
                                                                // The channel the manager actually logs the application on, which is
                                                                // named after what it runs as rather than what it is defined as.
                                                                {"channel", std::string(Core::LogStream::kApplicationChannel) + "."
                                                                                    + Database::Entity::EAP::RuntimeName(*application)}}));
    }

    // ── Egress permits ───────────────────────────────────────────────────────
    //
    // How often an application may call one outside site, all of its instances together - see
    // EgressPermits.h for why the limit has to live here rather than in the application, and for
    // the decisions themselves, and EgressStore.h for how every EAP instance shares one state.
    //
    // Per application: each has its own bucket, slots and limits for each site, so one that has to
    // go gently with a site is not held back by - and does not hold back - another calling it too.

    namespace {

        using Egress::StoredSite;
        using Egress::defaultEgressLimits;
        using Egress::egressCollection;
        using Egress::limitsFor;
        using Egress::updateSite;
        using Egress::parseSite;
        using Egress::isoOrEmpty;

        constexpr long kDefaultEgressLeaseSeconds = 900;
        constexpr long kMaxEgressLeaseSeconds = 6 * 3600;

        std::string siteField(const boost::json::object &obj) {
            return Egress::NormalizeSite(stringField(obj, "site"));
        }

        // A site, or "*" for all of an application's sites - which only the limit actions take.
        std::string siteOrAllField(const boost::json::object &obj) {
            return stringField(obj, "site") == Egress::kAllSites ? std::string(Egress::kAllSites) : siteField(obj);
        }

        boost::json::object limitsJson(const Egress::Limits &l) {
            return {{"requestsPerSecond", l.requestsPerSecond}, {"burst", l.burst}, {"concurrent", l.concurrent}};
        }

        // The application a request is about, or the answer refusing it.
        struct EgressScope {
            std::optional<Application> application;
            std::optional<response<string_body> > refusal;
        };

        // Looked up by the applicationId in the body - EUCLID_APPLICATION_ID, to an application - in
        // the caller's account and namespace.
        //
        // `own`: the caller must be the identity the application runs as, or an administrator. An
        // application may spend its own permits and nobody else's: otherwise one could use up
        // another's allowance for a site, or report a block that stops it.
        EgressScope egressScope(const request<string_body> &req, const AuthResult &auth, const boost::json::object &obj, const bool own) {
            const auto applicationId = stringField(obj, "applicationId");
            if (applicationId.empty()) {
                return {.application = std::nullopt,
                        .refusal = EapServer::ErrorResponse(req, status::bad_request, "applicationId is required - see EUCLID_APPLICATION_ID")};
            }
            const auto ns = std::string(req["x-euclid-namespace"]);
            auto application = Database::RepositoryFactory::instance().eapRepository()->findApplicationByApplicationId(auth.user->accountId, ns, applicationId);
            if (!application.has_value()) {
                return {.application = std::nullopt,
                        .refusal = EapServer::ErrorResponse(req, status::not_found, "Application not found, applicationId: " + applicationId)};
            }
            if (own && application->userId != auth.user->userId &&
                !Database::IsEamAdmin(*Database::RepositoryFactory::instance().eamRepository(), auth.user->userId)) {
                return {.application = std::nullopt,
                        .refusal = EapServer::ErrorResponse(req, status::forbidden, "Not the identity application '" + applicationId + "' runs as")};
            }
            return {.application = std::move(application), .refusal = std::nullopt};
        }

    }// namespace

    // Asks for one request's worth of a site for one application: a token from its bucket and a
    // slot among its requests to the site in flight. Never waits - an EAP thread held for every
    // application waiting on a slow site would be an EAP that answers nothing else - but says how
    // long to wait before asking again. Both answers are 200: being told to wait is the action
    // working.
    static response<string_body> handleAcquireEgressPermit(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "acquire-egress-permit");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EapServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");
        const auto &obj = jv.as_object();

        const auto site = siteField(obj);
        if (site.empty()) return EapServer::ErrorResponse(req, status::bad_request, "site is required: the host name to be called, e.g. downloads.example.com");
        const auto scope = egressScope(req, auth, obj, true);
        if (scope.refusal) return *scope.refusal;
        const auto &application = *scope.application;

        const auto lease = std::chrono::seconds{std::clamp(longField(obj, "leaseSeconds", kDefaultEgressLeaseSeconds), 1L, kMaxEgressLeaseSeconds)};
        const auto permitId = Core::UuidUtils::CreateRandomUuid();

        Egress::Decision decision;
        Egress::Limits limits;
        const bool written = updateSite(application.ern, application.applicationId, site, [&](StoredSite &stored, const Egress::Clock::time_point now) {
            limits = limitsFor(stored);
            decision = Egress::Acquire(stored.state, limits, now, permitId, lease);
            return true;// a refusal still refreshes the bucket and drops expired slots
        });
        if (!written) {
            decision = {.granted = false, .refusal = Egress::Refusal::Concurrency, .retryAfter = std::chrono::milliseconds{100}, .permit = std::nullopt};
        }

        boost::json::object answer{{"applicationId", application.applicationId}, {"site", site}, {"granted", decision.granted}, {"limits", limitsJson(limits)}};
        if (decision.granted) {
            answer["permitId"] = decision.permit->id;
            answer["expiresAt"] = Core::DateTimeUtils::ToISO8601(decision.permit->expiresAt);
        } else {
            answer["reason"] = Egress::RefusalToString(decision.refusal);
            answer["retryAfterMs"] = decision.retryAfter.count();
        }
        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(answer));
    }

    // Gives a slot back. Answered the same whether it was still held or had already expired: the
    // slot is free either way, and a client releasing late has nothing to do about it.
    static response<string_body> handleReleaseEgressPermit(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "release-egress-permit");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EapServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");
        const auto &obj = jv.as_object();

        const auto site = siteField(obj);
        const auto permitId = stringField(obj, "permitId");
        if (site.empty() || permitId.empty()) return EapServer::ErrorResponse(req, status::bad_request, "site and permitId are required");
        const auto scope = egressScope(req, auth, obj, true);
        if (scope.refusal) return *scope.refusal;
        const auto &application = *scope.application;

        bool released = false;
        const bool written = updateSite(application.ern, application.applicationId, site, [&](StoredSite &stored, const Egress::Clock::time_point) {
            if (stored.version < 0) return false;
            released = Egress::Release(stored.state, permitId);
            return released;
        });
        if (!written) return EapServer::ErrorResponse(req, status::service_unavailable, "egress state is busy, try again");

        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                                                {"applicationId", application.applicationId}, {"site", site}, {"released", released}}));
    }

    // The site refused a request - 429, 503 - and said, or implied, how long to stay away. Every
    // instance of the application stays away for that long, not just the one that was told.
    static response<string_body> handleReportEgressThrottled(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "report-egress-throttled");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EapServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");
        const auto &obj = jv.as_object();

        const auto site = siteField(obj);
        if (site.empty()) return EapServer::ErrorResponse(req, status::bad_request, "site is required");
        const auto scope = egressScope(req, auth, obj, true);
        if (scope.refusal) return *scope.refusal;
        const auto &application = *scope.application;
        const auto retryAfter = std::chrono::seconds{std::max(1L, longField(obj, "retryAfterSeconds", 60))};

        Egress::Clock::time_point until{};
        const bool written = updateSite(application.ern, application.applicationId, site, [&](StoredSite &stored, const Egress::Clock::time_point now) {
            until = Egress::Block(stored.state, now, retryAfter);
            return true;
        });
        if (!written) return EapServer::ErrorResponse(req, status::service_unavailable, "egress state is busy, try again");

        log_warning << "EAP egress: site " << site << " is throttling application " << application.applicationId
                    << ", blocked until " << Core::DateTimeUtils::ToISO8601(until) << ", reported by: " << auth.user->userId;

        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                                                {"applicationId", application.applicationId}, {"site", site},
                                                                {"blockedUntil", Core::DateTimeUtils::ToISO8601(until)}}));
    }

    // Sets what one application is allowed for one site - or, with site "*", for all of its sites
    // that have no limit of their own - over euclid.modules.eap.egress.default. Persisted, so it
    // applies to every EAP instance at once and survives a restart.
    static response<string_body> handleSetEgressLimit(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "set-egress-limit");

        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EapServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");
        const auto &obj = jv.as_object();

        const auto site = siteOrAllField(obj);
        if (site.empty()) return EapServer::ErrorResponse(req, status::bad_request, R"(site is required: a host name, or "*" for all of the application's sites)");
        if (!obj.contains("requestsPerSecond") && !obj.contains("burst") && !obj.contains("concurrent")) {
            return EapServer::ErrorResponse(req, status::bad_request, "at least one of requestsPerSecond, burst or concurrent is required");
        }
        const auto scope = egressScope(req, auth, obj, false);
        if (scope.refusal) return *scope.refusal;
        const auto &application = *scope.application;

        Egress::Limits limits;
        const bool written = updateSite(application.ern, application.applicationId, site, [&](StoredSite &stored, const Egress::Clock::time_point) {
            limits = limitsFor(stored);
            if (obj.contains("requestsPerSecond")) limits.requestsPerSecond = doubleField(obj, "requestsPerSecond");
            if (obj.contains("burst")) limits.burst = std::max(1.0, doubleField(obj, "burst"));
            if (obj.contains("concurrent")) limits.concurrent = longField(obj, "concurrent");
            stored.limits = limits;
            return true;
        });
        if (!written) return EapServer::ErrorResponse(req, status::service_unavailable, "egress state is busy, try again");

        log_info << "EAP egress limit set, application: " << application.applicationId << ", site: " << site
                 << ", requestsPerSecond: " << limits.requestsPerSecond << ", burst: " << limits.burst
                 << ", concurrent: " << limits.concurrent << ", user: " << auth.user->userId;

        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                                                {"applicationId", application.applicationId}, {"site", site}, {"limits", limitsJson(limits)}}));
    }

    // Takes an application's site back to what it would be held to without a limit of its own. The
    // state - tokens, slots, a block - stays: forgetting the slots in flight would let the site be
    // overrun the moment this is called.
    static response<string_body> handleDeleteEgressLimit(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "delete-egress-limit");

        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EapServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");
        const auto &obj = jv.as_object();

        const auto site = siteOrAllField(obj);
        if (site.empty()) return EapServer::ErrorResponse(req, status::bad_request, R"(site is required: a host name, or "*")");
        const auto scope = egressScope(req, auth, obj, false);
        if (scope.refusal) return *scope.refusal;
        const auto &application = *scope.application;

        bool existed = false;
        Egress::Limits now{};
        const bool written = updateSite(application.ern, application.applicationId, site, [&](StoredSite &stored, const Egress::Clock::time_point) {
            existed = stored.limits.has_value();
            stored.limits.reset();
            now = limitsFor(stored);
            return existed;
        });
        if (!written) return EapServer::ErrorResponse(req, status::service_unavailable, "egress state is busy, try again");
        if (!existed) {
            return EapServer::ErrorResponse(req, status::not_found, "application " + application.applicationId + " has no limit set for site " + site);
        }

        log_info << "EAP egress limit removed, application: " << application.applicationId << ", site: " << site << ", user: " << auth.user->userId;
        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                                                {"applicationId", application.applicationId}, {"site", site}, {"limits", limitsJson(now)}}));
    }

    // Forgets one site of one application: its limit, its bucket, its slots, when it was last
    // called. delete-egress-limit's bigger sibling - that one takes back a decision and leaves the
    // site listed, this one leaves nothing.
    //
    // Worth being plain about what it is not: a ban. A site is listed because the application asked
    // for a permit to call it, so one it still calls is back on the next request, holding whatever
    // it inherits. What this is for is the site that is finished with - a host that has been
    // decommissioned, a limit set on a name that turned out to be a typo - where leaving the row
    // standing says somebody is still deciding something about it.
    static response<string_body> handleDeleteEgressSite(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "delete-egress-site");

        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EapServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");
        const auto &obj = jv.as_object();

        const auto site = siteOrAllField(obj);
        if (site.empty()) return EapServer::ErrorResponse(req, status::bad_request, R"(site is required: a host name, or "*")");
        const auto scope = egressScope(req, auth, obj, false);
        if (scope.refusal) return *scope.refusal;
        const auto &application = *scope.application;

        if (!Egress::removeSite(application.ern, site)) {
            // Nothing there to remove, which a caller asking about a site it has just seen listed
            // would rather be told than thanked for: either somebody else removed it, or the name
            // is not the one that is listed.
            return EapServer::ErrorResponse(req, status::not_found,
                                            "application " + application.applicationId + " has no state for site " + site);
        }

        log_info << "EAP egress site removed, application: " << application.applicationId << ", site: " << site
                 << ", user: " << auth.user->userId;
        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                                                {"applicationId", application.applicationId}, {"site", site}, {"removed", true}}));
    }

    // Every application's sites, or one application's with applicationId: what each is allowed and
    // how it stands now.
    static response<string_body> handleListEgressSites(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "list-egress-sites");

        AuthResult auth;
        if (const auto denied = requireAdmin(req, auth)) return *denied;

        boost::json::value jv;
        if (const auto err = EapServer::ParseJsonBody(req, jv)) return *err;
        const auto &obj = jv.is_object() ? jv.as_object() : boost::json::object{};

        // Only this account's and namespace's applications: the ERN is what the state is keyed by,
        // and it is the account's and namespace's to see.
        std::string onlyApplication;
        if (!stringField(obj, "applicationId").empty()) {
            const auto scope = egressScope(req, auth, obj, false);
            if (scope.refusal) return *scope.refusal;
            onlyApplication = scope.application->ern;
        }
        const auto ns = std::string(req["x-euclid-namespace"]);
        std::set<std::string> visible;
        for (const auto &a: Database::RepositoryFactory::instance().eapRepository()->listApplications(auth.user->accountId, ns, "")) {
            visible.insert(a.ern);
        }

        const auto now = Egress::Clock::now();
        boost::json::array sites;
        for (auto cursor = egressCollection().find({}); const auto &doc: cursor) {
            auto stored = parseSite(doc);
            if (!visible.contains(stored.application)) continue;
            if (!onlyApplication.empty() && stored.application != onlyApplication) continue;
            const auto limits = limitsFor(stored);
            boost::json::object entry{
                    {"applicationId", stored.applicationId},
                    {"site", stored.site},
                    {"limits", limitsJson(limits)},
                    {"limitsSet", stored.limits.has_value()},
            };
            // The "*" entry is an application's default and nothing else: nobody acquires a permit
            // for it, so it has no state to show.
            if (stored.site != Egress::kAllSites) {
                // Shown as of now, not as of the last write: a bucket nobody asked of for an hour is
                // full, and slots whose lease ran out are free.
                Egress::Refresh(stored.state, limits, now);
                entry["tokens"] = stored.state.tokens;
                entry["inFlight"] = static_cast<long>(stored.state.permits.size());
                entry["blockedUntil"] = stored.state.blockedUntil > now ? Core::DateTimeUtils::ToISO8601(stored.state.blockedUntil) : std::string();
                entry["lastUsed"] = isoOrEmpty(stored.modified);
            }
            sites.emplace_back(std::move(entry));
        }
        std::ranges::sort(sites, [](const boost::json::value &a, const boost::json::value &b) {
            const auto &l = a.as_object();
            const auto &r = b.as_object();
            if (l.at("applicationId").as_string() != r.at("applicationId").as_string()) return l.at("applicationId").as_string() < r.at("applicationId").as_string();
            return l.at("site").as_string() < r.at("site").as_string();
        });

        return EapServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                                                {"defaultLimits", limitsJson(defaultEgressLimits())}, {"sites", std::move(sites)}}));
    }

    // ── Request dispatcher ───────────────────────────────────────────────────

    static response<string_body> dispatch(const request<string_body> &req) {

        const auto action = std::string(req["x-euclid-action"]);
        if (action.empty()) {
            return EapServer::ErrorResponse(req, status::bad_request, "Missing x-euclid-action header");
        }
        log_debug << "EAP action=" << action;

        if (action == "create-application") return handleCreateApplication(req);
        if (action == "update-application") return handleUpdateApplication(req);
        if (action == "copy-application") return handleCopyApplication(req);
        if (action == "scale-application") return handleScaleApplication(req);
        if (action == "set-application-limits") return handleSetApplicationLimits(req);
        if (action == "redeploy-application") return handleRedeployApplication(req);
        if (action == "list-applications") return handleListApplications(req);
        if (action == "get-application") return handleGetApplication(req);
        if (action == "list-job-runs") return handleListJobRuns(req);
        if (action == "clear-job-history") return handleClearJobHistory(req);
        if (action == "delete-job-run") return handleDeleteJobRun(req);
        if (action == "delete-application") return handleDeleteApplication(req);
        if (action == "start-application") return handleSetState(req, ApplicationState::RUNNING);
        if (action == "stop-application") return handleSetState(req, ApplicationState::STOPPED);
        if (action == "restart-application") return handleRestartApplication(req);
        if (action == "rebalance-application") return handleRebalanceApplication(req);
        if (action == "set-log-level") return handleSetLogLevel(req);
        if (action == "apply-infrastructure") return handleApplyInfrastructure(req);
        if (action == "plan-infrastructure") return handlePlanInfrastructure(req);
        if (action == "apply-platform") return handleApplyPlatform(req);
        if (action == "plan-platform") return handlePlanPlatform(req);
        if (action == "get-platform") return handleGetPlatform(req);
        if (action == "list-platforms") return handleListPlatforms(req);
        if (action == "report-load") return handleReportLoad(req);
        if (action == "register-node") return handleRegisterNode(req);
        if (action == "renew-node") return handleRenewNode(req);
        if (action == "report-node-instance") return handleReportNodeInstance(req);
        if (action == "issue-instance-credentials") return handleIssueInstanceCredentials(req);
        if (action == "assign-instance") return handleAssignInstance(req);
        if (action == "list-nodes") return handleListNodes(req);
        if (action == "get-node") return handleGetNode(req);
        if (action == "delete-node") return handleDeleteNode(req);
        if (action == "drain-node") return handleDrainNode(req);
        if (action == "acquire-egress-permit") return handleAcquireEgressPermit(req);
        if (action == "release-egress-permit") return handleReleaseEgressPermit(req);
        if (action == "report-egress-throttled") return handleReportEgressThrottled(req);
        if (action == "set-egress-limit") return handleSetEgressLimit(req);
        if (action == "delete-egress-limit") return handleDeleteEgressLimit(req);
        if (action == "delete-egress-site") return handleDeleteEgressSite(req);
        if (action == "list-egress-sites") return handleListEgressSites(req);
        if (action == "get-metrics") return EapServer::MetricsResponse(req);

        return EapServer::ErrorResponse(req, status::not_found, "Action not implemented: " + action);
    }

    // ── EapServer ────────────────────────────────────────────────────────────

    // Every namespace the installation serves in one account, plus the account root.
    //
    // A bucket name is unique within (account, namespace), and every lookup that resolves a name -
    // list-buckets, upload-file, create-application - is scoped to the namespace the request was
    // made in. So a single bucket at the account root is not visible to a client working in
    // "development" and cannot be deployed from there: it is a different bucket as far as ESM is
    // concerned, which is exactly right and is why one per namespace is needed rather than one.
    //
    // Two sources, because neither is complete on its own. euclid.namespaces is what the deployment
    // declares it serves and is what CheckScope() enforces requests against; the namespaces in EAM
    // are the ones that actually exist, including any created after the file was written. A
    // namespace created later than this pass gets its bucket on EAP's next start.
    static std::set<std::string> servedNamespaces(const std::string &accountId, const Database::IEamRepository &identities) {

        // The account root, always: that is where a request carrying no x-euclid-namespace lands,
        // and it is what a single-environment installation uses.
        std::set namespaces{std::string()};

        const auto &configuration = Core::Configuration::instance();
        if (configuration.has("euclid.namespaces")) {
            for (const auto &declared: configuration.getArray<std::string>("euclid.namespaces")) {
                if (!declared.empty()) namespaces.insert(declared);
            }
        }

        // Unpaged and unsorted - every namespace in the account is wanted, in no particular order.
        for (const auto &existing: identities.listNamespaces(accountId, "", 0, 0, "")) {
            if (!existing.name.empty()) namespaces.insert(existing.name);
        }

        return namespaces;
    }

    void EapServer::EnsureApplicationBucket(Database::IEsmRepository &repository, const Database::IEamRepository &identities) {

        const auto &configuration = Core::Configuration::instance();


        // Configurable, and configurable to nothing: an installation that keeps its artifacts in a
        // bucket of its own naming says so by setting this empty, and then nothing is created.
        const auto name = configuration.getOr<std::string>("euclid.modules.eap.bucket", kDefaultApplicationBucket);
        if (name.empty()) {
            log_debug << "EAP application bucket not configured, none created";
            return;
        }

        // has() before getArray(), which throws on a missing key - the same order ESM reads this in.
        // Without an account there is nowhere to put the bucket: the account is part of the ERN, and
        // a row written with a hole in it would not be found by the lookup create-application makes,
        // so it would be invisible rather than merely unused.
        if (!configuration.has("euclid.account-ids")) {
            log_warning << "EAP could not create the '" << name << "' bucket: euclid.account-ids is not configured";
            return;
        }

        // One per configured account rather than one for the installation. A bucket name is unique
        // within an account and namespace, and create-application resolves the name it is given in
        // the deployer's own account - so an account without this bucket cannot deploy from it, and
        // one account's artifacts are not visible to another.
        const auto accountIds = configuration.getArray<std::string>("euclid.account-ids");
        const auto region = configuration.getOr<std::string>("euclid.region", "eu-central-1");

        for (const auto &accountId: accountIds) {
            if (accountId.empty()) continue;

            // And one per namespace as well as one at the account root - see servedNamespaces() for
            // why a single bucket is not enough. They cost nothing where nothing is deployed: an
            // empty bucket, hidden from every listing and every count.
            for (const auto &nameSpace: servedNamespaces(accountId, identities)) {

                // Where it is, for a log line and for the error path - "the apps bucket" is not
                // enough to act on when there are four of them.
                const auto where = "accountId: " + accountId + ", namespace: '" + nameSpace + "', bucket: " + name;

                try {
                    // Checked rather than upserted over, and not only because an existing bucket is
                    // to be left alone: upsertBucket() writes the whole document from the copy handed
                    // to it, so an unconditional upsert here would reset the bucket's object count,
                    // its size and any encryption key it had been given, once per EAP start.
                    if (repository.bucketExists(accountId, nameSpace, name)) {
                        log_debug << "EAP application bucket exists, " << where;
                        continue;
                    }

                    Database::Entity::ESM::Bucket bucket;
                    bucket.name = name;
                    bucket.ern = Core::createEsmBucketErn(accountId, nameSpace, name);
                    bucket.accountId = accountId;
                    bucket.region = region;
                    bucket.nameSpace = nameSpace;
                    // Not a person. Nobody asked for this bucket, and naming whoever happened to
                    // start the module would put an owner on it that means nothing once that user
                    // is gone.
                    bucket.owner = "eap";
                    // Kept out of list-buckets and the bucket count - see
                    // Entity::ESM::Bucket::internal, which exists for exactly this bucket. Hidden,
                    // not protected: artifacts are uploaded into it and read out of it by name like
                    // any other object, which is what makes the documented
                    // `upload-file --bucket apps` go on working.
                    bucket.internal = true;

                    const auto stored = repository.upsertBucket(bucket);
                    log_info << "EAP created internal application bucket, " << where << ", ern: " << stored.ern;

                } catch (const std::exception &e) {
                    // Never fatal, and deliberately inside the loop rather than around it: a module
                    // that refused to start over this would take every application definition with
                    // it, and one bucket failing is no reason to skip the rest. The bucket can still
                    // be made by hand, and the next start tries again.
                    log_error << "EAP could not create the application bucket, " << where << ", error: " << e.what();
                }
            }
        }
    }

    EapServer::EapServer(std::string socketPath, const int threads) : HttpActionServer("EAP", std::move(socketPath), threads) {

        // Before the socket is served: the first thing a client is likely to ask for is a deployment,
        // and the bucket it deploys from should not be something they have to have known to create.
        auto &repositories = Database::RepositoryFactory::instance();
        EnsureApplicationBucket(*repositories.esmRepository(), *repositories.eamRepository());
    }

    response<string_body> EapServer::DispatchAction(const request<string_body> &req) {
        return dispatch(req);
    }

}// namespace Euclid::EAP
