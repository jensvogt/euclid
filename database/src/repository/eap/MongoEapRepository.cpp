// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//
// Created by vogje01 on 9/1/26.
//

#include <algorithm>
#include <cctype>
#include <chrono>
#include <optional>
#include <tuple>

#include <bsoncxx/builder/basic/array.hpp>
#include <bsoncxx/oid.hpp>
#include <bsoncxx/types.hpp>
#include <euclid/database/repository/eap/MongoEapRepository.h>
#include <euclid/database/MatchType.h>

namespace Euclid::Database {

    MongoEapRepository::MongoEapRepository() {
        // Deferred rather than done here: on the EMD backend a repository can be constructed before
        // the module that holds the store is listening, and a constructor gets no second chance.
        Database::instance().onReachable(&ensureIndexes);
    }

    void MongoEapRepository::ensureIndexes() {

        try {
            const auto collection = Database::instance().collection(COLLECTION);

            // Compound on (accountId, namespace, applicationId) rather than applicationId alone -
            // an application is named within its account and namespace, like every other resource.
            // What has to stay unique installation-wide is the name it *runs* under, which is a
            // name of its own and has an index of its own below.
            //
            // NOTE: replacing a pre-existing unique index on "applicationId" alone requires
            // dropping that old index first (db.eap_application.dropIndex("applicationId_1")) -
            // Mongo won't do this automatically.
            mongocxx::options::index applicationIdOpts;
            applicationIdOpts.unique(true);
            collection.create_index(make_document(kvp("accountId", 1), kvp("namespace", 1), kvp("applicationId", 1)), applicationIdOpts);

            mongocxx::options::index ernOpts;
            ernOpts.unique(true);
            collection.create_index(make_document(kvp("ern", 1)), ernOpts);

            // What the manager, the module registry and the filesystem know an application by, and
            // the one name that has to be unique across the whole installation - a process pool, a
            // data directory and a unix socket have no account or namespace to be unique within.
            //
            // Sparse, because an application deployed before the field existed has none: it runs
            // under its bare applicationId, which the compound index above already keeps unique
            // within its account and namespace. A sparse index skips those documents rather than
            // reading them all as one shared empty name.
            mongocxx::options::index runtimeNameOpts;
            runtimeNameOpts.unique(true);
            runtimeNameOpts.sparse(true);
            collection.create_index(make_document(kvp("runtimeName", 1)), runtimeNameOpts);

        } catch (const std::exception &e) {
            log_error << "Ensure application indexes failed, error: " << e.what();
        }

        try {
            const auto runs = Database::instance().collection(JOB_RUN_COLLECTION);

            // A start reported twice is one run - see startJobRun().
            mongocxx::options::index runOpts;
            runOpts.unique(true);
            runs.create_index(make_document(kvp("instanceId", 1), kvp("startedAt", 1)), runOpts);

            // The listing: one application's runs, newest first.
            runs.create_index(make_document(kvp("accountId", 1), kvp("namespace", 1), kvp("applicationId", 1), kvp("startedAt", -1)));

            // Retention, enforced by the database: expireAfterSeconds 0 expires each row at its own
            // expiresAt, so the period is decided when the row is written.
            mongocxx::options::index ttlOpts;
            ttlOpts.expire_after(std::chrono::seconds(0));
            runs.create_index(make_document(kvp("expiresAt", 1)), ttlOpts);

        } catch (const std::exception &e) {
            log_error << "Ensure job run indexes failed, error: " << e.what();
        }
    }

    bsoncxx::document::value MongoEapRepository::applicationFilter(const std::string &accountId, const std::string &nameSpace,
                                                                   const std::string &applicationId) {
        // The three fields the unique index is built on, in its order.
        return make_document(kvp("accountId", accountId), kvp("namespace", nameSpace), kvp("applicationId", applicationId));
    }

    Entity::EAP::Application MongoEapRepository::upsertApplication(Entity::EAP::Application &application) {

        try {
            const auto collection = Database::instance().collection(COLLECTION);

            // created is carried in toDocument(), so it is stamped here on the insert path rather
            // than through $setOnInsert - which would collide with the same field in $set.
            const auto now = std::chrono::system_clock::now();
            if (application.created.time_since_epoch().count() == 0) {
                application.created = now;
            }
            application.modified = now;

            mongocxx::options::find_one_and_update opts;
            opts.upsert(true);
            opts.return_document(mongocxx::options::return_document::k_after);

            // Matches the unique index: filtered on the applicationId alone this would find another
            // account's application of that name and overwrite its definition.
            const auto filter = applicationFilter(application.accountId, application.nameSpace, application.applicationId);
            if (const auto result = collection.find_one_and_update(filter.view(),
                                                                   make_document(kvp("$set", application.toDocument())).view(), opts)) {
                return Entity::EAP::Application::fromDocument(result->view());
            }

        } catch (const std::exception &e) {
            log_error << "Upsert application failed, error: " << e.what();
        }
        return application;
    }

    std::optional<Entity::EAP::Application> MongoEapRepository::findApplicationByApplicationId(const std::string &accountId, const std::string &nameSpace,
                                                                                               const std::string &applicationId) const {

        try {
            const auto collection = Database::instance().collection(COLLECTION);

            if (const auto result = collection.find_one(applicationFilter(accountId, nameSpace, applicationId).view())) {
                return Entity::EAP::Application::fromDocument(result->view());
            }

        } catch (const std::exception &e) {
            log_error << "Find application failed, error: " << e.what();
        }
        return std::nullopt;
    }

    std::optional<Entity::EAP::Application> MongoEapRepository::findApplicationByErn(const std::string &ern) const {

        try {
            const auto collection = Database::instance().collection(COLLECTION);

            if (const auto result = collection.find_one(make_document(kvp("ern", ern)).view())) {
                return Entity::EAP::Application::fromDocument(result->view());
            }

        } catch (const std::exception &e) {
            log_error << "Find application by ERN failed, error: " << e.what();
        }
        return std::nullopt;
    }

    std::optional<Entity::EAP::Application> MongoEapRepository::findApplicationByRuntimeName(const std::string &runtimeName) const {

        try {
            const auto collection = Database::instance().collection(COLLECTION);

            // Either an application issued that name, or one from before the field existed is
            // running under it by virtue of being called that - RuntimeName() answers the bare
            // applicationId for those, so a name already taken that way is just as taken.
            const auto filter = make_document(kvp("$or", make_array(
                                                          make_document(kvp("runtimeName", runtimeName)),
                                                          make_document(kvp("applicationId", runtimeName), kvp("runtimeName", make_document(kvp("$exists", false)))))));

            if (const auto result = collection.find_one(filter.view())) {
                return Entity::EAP::Application::fromDocument(result->view());
            }

        } catch (const std::exception &e) {
            log_error << "Find application by runtime name failed, error: " << e.what();
        }
        return std::nullopt;
    }

    bool MongoEapRepository::applicationExists(const std::string &accountId, const std::string &nameSpace,
                                               const std::string &applicationId) const {
        return findApplicationByApplicationId(accountId, nameSpace, applicationId).has_value();
    }

    std::vector<Entity::EAP::Application> MongoEapRepository::listApplications(const std::string &accountId, const std::string &nameSpace,
                                                                               const std::string &prefix, const MatchType matchType) const {

        try {
            document filter{};
            filter.append(kvp("accountId", accountId), kvp("namespace", nameSpace));
            if (!prefix.empty()) {
                filter.append(kvp("applicationId", make_document(kvp("$regex", MatchPattern(prefix, matchType)))));
            }

            mongocxx::options::find opts;
            opts.sort(make_document(kvp("applicationId", 1)));

            const auto collection = Database::instance().collection(COLLECTION);

            std::vector<Entity::EAP::Application> result;
            for (auto cursor = collection.find(filter.extract(), opts); const auto &doc: cursor) {
                result.push_back(Entity::EAP::Application::fromDocument(doc));
            }
            return result;

        } catch (const std::exception &e) {
            log_error << "List applications failed, error: " << e.what();
            return {};
        }
    }

    std::vector<Entity::EAP::Application> MongoEapRepository::listAllApplications(const std::string &prefix, const MatchType matchType) const {

        try {
            document filter{};
            if (!prefix.empty()) {
                filter.append(kvp("applicationId", make_document(kvp("$regex", MatchPattern(prefix, matchType)))));
            }

            mongocxx::options::find opts;
            opts.sort(make_document(kvp("applicationId", 1)));

            const auto collection = Database::instance().collection(COLLECTION);

            std::vector<Entity::EAP::Application> result;
            for (const auto cursor = collection.find(filter.extract(), opts); const auto &doc: cursor) {
                result.push_back(Entity::EAP::Application::fromDocument(doc));
            }
            return result;

        } catch (const std::exception &e) {
            log_error << "List applications failed, error: " << e.what();
            return {};
        }
    }

    long MongoEapRepository::countApplications(const std::string &accountId, const std::string &nameSpace) const {

        try {
            const auto collection = Database::instance().collection(COLLECTION);
            return collection.count_documents(make_document(kvp("accountId", accountId), kvp("namespace", nameSpace)).view());

        } catch (const std::exception &e) {
            log_error << "Count applications failed, error: " << e.what();
            return 0;
        }
    }

    void MongoEapRepository::deleteApplication(const std::string &accountId, const std::string &nameSpace,
                                               const std::string &applicationId) {

        try {
            const auto collection = Database::instance().collection(COLLECTION);
            std::ignore = collection.delete_one(applicationFilter(accountId, nameSpace, applicationId).view());

        } catch (const std::exception &e) {
            log_error << "Delete application failed, error: " << e.what();
        }
    }

    bool MongoEapRepository::setApplicationInstances(const std::string &accountId, const std::string &nameSpace,
                                                     const std::string &applicationId, const long minInstances,
                                                     const long maxInstances) {

        try {
            // Nothing asked for is not an error, but it must not become an empty $set - MongoDB
            // rejects that, and "leave both alone" is a request that is already satisfied.
            if (minInstances < 0 && maxInstances < 0) return true;

            document fields;
            if (minInstances >= 0) fields.append(kvp("minInstances", static_cast<std::int64_t>(minInstances)));
            if (maxInstances >= 0) fields.append(kvp("maxInstances", static_cast<std::int64_t>(maxInstances)));

            const auto collection = Database::instance().collection(COLLECTION);

            // The two fields by hand rather than through upsertApplication(), which stamps
            // "modified" - the revision the manager restarts a pool on. See the interface.
            const auto result = collection.update_one(applicationFilter(accountId, nameSpace, applicationId).view(),
                                                      make_document(kvp("$set", fields.extract())).view());
            return result && result->matched_count() > 0;

        } catch (const std::exception &e) {
            log_error << "Set application instances failed, applicationId: " << applicationId << ", error: " << e.what();
        }
        return false;
    }

    bool MongoEapRepository::setApplicationLimits(const std::string &accountId, const std::string &nameSpace,
                                                  const std::string &applicationId, const long memoryLimitMb, const double cpuLimit) {
        try {
            // Nothing asked for is already done, and an empty $set is something MongoDB refuses.
            if (memoryLimitMb < 0 && cpuLimit < 0.0) return true;

            document fields;
            if (memoryLimitMb >= 0) fields.append(kvp("memoryLimitMb", static_cast<std::int64_t>(memoryLimitMb)));
            if (cpuLimit >= 0.0) fields.append(kvp("cpuLimit", cpuLimit));

            const auto collection = Database::instance().collection(COLLECTION);

            // By hand, not through upsertApplication(), for the reason setApplicationInstances()
            // gives: a stamped "modified" is a revision, and a revision restarts the pool.
            const auto result = collection.update_one(applicationFilter(accountId, nameSpace, applicationId).view(),
                                                      make_document(kvp("$set", fields.extract())).view());
            return result && result->matched_count() > 0;

        } catch (const std::exception &e) {
            log_error << "Set application limits failed, applicationId: " << applicationId << ", error: " << e.what();
        }
        return false;
    }

    long MongoEapRepository::repointApplicationResources(const std::function<std::optional<std::string>(const std::string &)> &rewrite) {

        // Not caught: a rename that half-repointed the applications using a bucket has to say so,
        // not report success.
        const auto collection = Database::instance().collection(COLLECTION);
        long changed = 0;
        for (const auto &application: listAllApplications("")) {

            auto bucketErn = application.bucketErn;
            if (const auto rewritten = rewrite(bucketErn)) bucketErn = *rewritten;

            array resources;
            bool resourcesChanged = false;
            for (const auto &resource: application.resources) {
                const auto rewritten = rewrite(resource);
                resourcesChanged = resourcesChanged || rewritten.has_value();
                resources.append(rewritten.value_or(resource));
            }
            if (bucketErn == application.bucketErn && !resourcesChanged) continue;

            // Two fields, by hand, and never "modified" - see the interface.
            std::ignore = collection.update_one(applicationFilter(application.accountId, application.nameSpace, application.applicationId).view(),
                                                make_document(kvp("$set", make_document(kvp("bucketErn", bucketErn), kvp("resources", resources)))).view());
            ++changed;
        }
        return changed;
    }

    bool MongoEapRepository::setApplicationInfrastructure(const std::string &accountId, const std::string &nameSpace,
                                                          const std::string &applicationId,
                                                          const std::vector<std::string> &infrastructure) {

        try {
            array erns;
            for (const auto &ern: infrastructure) erns.append(ern);

            const auto collection = Database::instance().collection(COLLECTION);

            // One field, by hand, for the reason setApplicationLogLevel gives below: upsertApplication
            // stamps "modified", and the manager restarts a pool whose application has been modified
            // since its instances started. Applying a declaration touches no process.
            const auto result = collection.update_one(applicationFilter(accountId, nameSpace, applicationId).view(),
                                                      make_document(kvp("$set", make_document(kvp("infrastructure", erns)))).view());
            return result && result->matched_count() > 0;

        } catch (const std::exception &e) {
            log_error << "Set application infrastructure failed, applicationId: " << applicationId << ", error: " << e.what();
        }
        return false;
    }

    bool MongoEapRepository::setApplicationLogLevel(const std::string &accountId, const std::string &nameSpace,
                                                    const std::string &applicationId, const std::string &logLevel) {

        try {
            const auto collection = Database::instance().collection(COLLECTION);

            // One field, by hand, rather than through upsertApplication(): that writes the whole
            // document and stamps "modified", which the manager compares against the revision the
            // running instances were started with - so saving a log level through it would restart
            // the application.
            const auto result = collection.update_one(applicationFilter(accountId, nameSpace, applicationId).view(),
                                                      make_document(kvp("$set", make_document(kvp("logLevel", logLevel)))).view());
            return result && result->matched_count() > 0;

        } catch (const std::exception &e) {
            log_error << "Set application log level failed, applicationId: " << applicationId << ", error: " << e.what();
        }
        return false;
    }

    bool MongoEapRepository::touchApplication(const std::string &accountId, const std::string &nameSpace,
                                              const std::string &applicationId) {

        try {
            const auto collection = Database::instance().collection(COLLECTION);

            // $currentDate rather than a time read here: the manager compares this against the
            // revision it started an instance with, so the two have to be stamped by the same
            // clock as every other write to this document - the database's.
            //
            // One field, for the reason setApplicationLogLevel() gives above: upsertApplication()
            // would write the whole document from a copy read moments ago, so a restart would
            // quietly revert anything changed in between.
            const auto result = collection.update_one(applicationFilter(accountId, nameSpace, applicationId).view(),
                                                      make_document(kvp("$currentDate", make_document(kvp("modified", true)))).view());
            return result && result->matched_count() > 0;

        } catch (const std::exception &e) {
            log_error << "Touch application failed, applicationId: " << applicationId << ", error: " << e.what();
        }
        return false;
    }

    bool MongoEapRepository::requestRebalance(const std::string &accountId, const std::string &nameSpace,
                                              const std::string &applicationId) {

        try {
            const auto collection = Database::instance().collection(COLLECTION);

            // The database's clock, as touchApplication() uses for "modified": the manager compares
            // this with the last request it acted on, which it read from this same document.
            const auto result = collection.update_one(applicationFilter(accountId, nameSpace, applicationId).view(),
                                                      make_document(kvp("$currentDate", make_document(kvp("rebalanceRequested", true)))).view());
            return result && result->matched_count() > 0;

        } catch (const std::exception &e) {
            log_error << "Request rebalance failed, applicationId: " << applicationId << ", error: " << e.what();
        }
        return false;
    }

    // ── Worker nodes ────────────────────────────────────────────────────────────────────────────

    bsoncxx::document::value MongoEapRepository::nodeFilter(const Entity::EAP::NodeId &id) {
        // Without a region, the registration from before nodes had one - and never one that has,
        // which would be another node of the same name.
        if (id.region.empty()) {
            return make_document(kvp("accountId", id.accountId), kvp("name", id.name), kvp("region", make_document(kvp("$exists", false))));
        }
        return make_document(kvp("region", id.region), kvp("accountId", id.accountId), kvp("namespace", id.nameSpace), kvp("name", id.name));
    }

    Entity::EAP::Node MongoEapRepository::upsertNode(Entity::EAP::Node &node) {

        try {
            const auto collection = Database::instance().collection(NODE_COLLECTION);

            node.modified = std::chrono::system_clock::now();

            mongocxx::options::find_one_and_update opts;
            opts.return_document(mongocxx::options::return_document::k_after);
            opts.upsert(true);

            // The document whole, which is right here and wrong for the two targeted writes below:
            // registration is the worker stating everything about itself, so a label it no longer
            // has should go. `created` is kept on insert only, so re-registering does not make a
            // node look new.
            const auto update = make_document(
                    kvp("$set", node.toDocument()),
                    kvp("$setOnInsert", make_document(kvp("created", bsoncxx::types::b_date{
                                                                  std::chrono::duration_cast<std::chrono::milliseconds>(node.created.time_since_epoch())}))));

            if (const auto result = collection.find_one_and_update(nodeFilter(node.id()).view(), update.view(), opts)) {
                return Entity::EAP::Node::fromDocument(result->view());
            }

        } catch (const std::exception &e) {
            log_error << "Upsert node failed, node: " << node.name << ", error: " << e.what();
        }
        return node;
    }

    std::optional<Entity::EAP::Node> MongoEapRepository::findNode(const Entity::EAP::NodeId &id) const {

        try {
            const auto collection = Database::instance().collection(NODE_COLLECTION);
            if (const auto result = collection.find_one(nodeFilter(id).view())) {
                return Entity::EAP::Node::fromDocument(result->view());
            }
        } catch (const std::exception &e) {
            log_error << "Find node failed, node: " << id.key() << ", error: " << e.what();
        }
        return std::nullopt;
    }

    bool MongoEapRepository::adoptNode(const Entity::EAP::NodeId &id, const std::string &principal) {

        if (id.region.empty()) return false;

        try {
            const Entity::EAP::NodeId before{.accountId = id.accountId, .name = id.name};
            const auto existing = findNode(before);
            if (!existing.has_value() || (!existing->principal.empty() && existing->principal != principal)) return false;

            const auto collection = Database::instance().collection(NODE_COLLECTION);
            const auto update = make_document(kvp("$set", make_document(kvp("region", id.region), kvp("namespace", id.nameSpace))));
            const auto result = collection.update_one(nodeFilter(before).view(), update.view());
            return result && result->matched_count() > 0;

        } catch (const std::exception &e) {
            log_error << "Adopt node failed, node: " << id.key() << ", error: " << e.what();
        }
        return false;
    }

    std::vector<Entity::EAP::Node> MongoEapRepository::listNodes(const std::string &accountId) const {

        std::vector<Entity::EAP::Node> nodes;
        try {
            const auto collection = Database::instance().collection(NODE_COLLECTION);
            for (const auto cursor = collection.find(make_document(kvp("accountId", accountId)).view()); const auto &document: cursor) {
                nodes.push_back(Entity::EAP::Node::fromDocument(document));
            }
        } catch (const std::exception &e) {
            log_error << "List nodes failed, accountId: " << accountId << ", error: " << e.what();
        }
        return nodes;
    }

    bool MongoEapRepository::touchNode(const Entity::EAP::NodeId &id,
                                       const std::chrono::system_clock::time_point seenAt,
                                       const double loadAverage,
                                       const std::optional<long> memoryTotalMb,
                                       const std::optional<long> memoryUsedMb) {

        try {
            const auto collection = Database::instance().collection(NODE_COLLECTION);

            // A few fields, not the document: this runs on every tick of every worker, and a
            // read-modify-write would race an operator draining the node at the same moment and
            // put `drained` back to whatever the worker last registered with.
            bsoncxx::builder::basic::document set;
            set.append(kvp("lastSeen", bsoncxx::types::b_date{
                                               std::chrono::duration_cast<std::chrono::milliseconds>(seenAt.time_since_epoch())}),
                       kvp("loadAverage", loadAverage));
            if (memoryTotalMb.has_value()) set.append(kvp("memoryTotalMb", static_cast<std::int64_t>(*memoryTotalMb)));
            // The used figure is a reading of this tick: one the node did not send this time is
            // cleared rather than shown as though it were current.
            set.append(kvp("memoryUsedMb", static_cast<std::int64_t>(memoryUsedMb.value_or(0))));

            const auto update = make_document(
                    kvp("$set", set.extract()),
                    kvp("$currentDate", make_document(kvp("modified", true))));

            const auto result = collection.update_one(nodeFilter(id).view(), update.view());
            return result && result->matched_count() > 0;

        } catch (const std::exception &e) {
            log_error << "Touch node failed, node: " << id.key() << ", error: " << e.what();
        }
        return false;
    }

    bool MongoEapRepository::setNodeDrained(const Entity::EAP::NodeId &id, const bool drained) {

        try {
            const auto collection = Database::instance().collection(NODE_COLLECTION);

            const auto update = make_document(
                    kvp("$set", make_document(kvp("drained", drained))),
                    kvp("$currentDate", make_document(kvp("modified", true))));

            const auto result = collection.update_one(nodeFilter(id).view(), update.view());
            return result && result->matched_count() > 0;

        } catch (const std::exception &e) {
            log_error << "Set node drained failed, node: " << id.key() << ", error: " << e.what();
        }
        return false;
    }

    bool MongoEapRepository::deleteNode(const Entity::EAP::NodeId &id) {

        try {
            const auto collection = Database::instance().collection(NODE_COLLECTION);
            const auto result = collection.delete_one(nodeFilter(id).view());
            return result && result->deleted_count() > 0;

        } catch (const std::exception &e) {
            log_error << "Delete node failed, node: " << id.key() << ", error: " << e.what();
        }
        return false;
    }

    // ── Job history ─────────────────────────────────────────────────────────────────────────────

    namespace {

        bsoncxx::types::b_date jobRunDate(const std::chrono::system_clock::time_point time) {
            return bsoncxx::types::b_date{std::chrono::duration_cast<std::chrono::milliseconds>(time.time_since_epoch())};
        }

        bsoncxx::document::value jobRunFilter(const std::string &accountId, const std::string &nameSpace, const std::string &applicationId) {
            return make_document(kvp("accountId", accountId), kvp("namespace", nameSpace), kvp("applicationId", applicationId));
        }

        // A runId as an object id, or nothing when it is not one: bsoncxx::oid throws on anything
        // but 24 hex digits, and a typo is "no such run", not a server error.
        std::optional<bsoncxx::oid> jobRunId(const std::string &runId) {
            if (runId.size() != 24 || !std::ranges::all_of(runId, [](const unsigned char c) { return std::isxdigit(c) != 0; })) {
                return std::nullopt;
            }
            return bsoncxx::oid{runId};
        }

    }// namespace

    bool MongoEapRepository::startJobRun(const Entity::EAP::JobRun &run) {

        try {
            const auto collection = Database::instance().collection(JOB_RUN_COLLECTION);

            // The portable half of retention, for a backend without a TTL monitor. One indexed
            // delete per job start, which is a few a day.
            std::ignore = collection.delete_many(make_document(kvp("expiresAt", make_document(kvp("$lt", jobRunDate(std::chrono::system_clock::now()))))));

            // An earlier run of this slot still open: its end was never reported - a worker that
            // went away mid-run, a report that was lost. The slot cannot run two processes, so it
            // ended no later than this one started.
            std::ignore = collection.update_many(
                    make_document(kvp("instanceId", run.instanceId),
                                  kvp("endedAt", make_document(kvp("$exists", false))),
                                  kvp("startedAt", make_document(kvp("$ne", jobRunDate(run.startedAt))))),
                    make_document(kvp("$set", make_document(kvp("state", "LOST"),
                                                            kvp("exit", "its end was never reported"),
                                                            kvp("endedAt", jobRunDate(run.startedAt))))));

            // Inserted once: a repeated report of the same start matches and changes nothing. The
            // two filter fields are left out of $setOnInsert, which an upsert copies in already.
            //
            // Bound to a local first: a range-for over toDocument().view() iterates a view of a
            // temporary that GCC 14 destroys before the loop runs (GCC 15 extends it, so it only
            // broke in CI) - the upsert then wrote garbage and no run was recorded.
            bsoncxx::builder::basic::document onInsert;
            const auto document = run.toDocument();
            for (const auto &field: document.view()) {
                if (field.key() == "instanceId" || field.key() == "startedAt") continue;
                onInsert.append(kvp(field.key(), field.get_value()));
            }
            mongocxx::options::update opts;
            opts.upsert(true);
            const auto result = collection.update_one(make_document(kvp("instanceId", run.instanceId), kvp("startedAt", jobRunDate(run.startedAt))),
                                                      make_document(kvp("$setOnInsert", onInsert.extract())), opts);
            return result.has_value();

        } catch (const std::exception &e) {
            log_error << "Start job run failed, instanceId: " << run.instanceId << ", error: " << e.what();
        }
        return false;
    }

    bool MongoEapRepository::finishJobRun(const std::string &instanceId, const std::string &state, const std::string &exit,
                                          const std::chrono::system_clock::time_point endedAt) {

        try {
            const auto collection = Database::instance().collection(JOB_RUN_COLLECTION);
            const auto open = make_document(kvp("instanceId", instanceId), kvp("endedAt", make_document(kvp("$exists", false))));

            // The newest open one, found first and then closed by its id: the startJobRun() above
            // leaves at most one, but "at most" is a database's promise only while every writer
            // went through it.
            mongocxx::options::find opts;
            opts.sort(make_document(kvp("startedAt", -1)));
            opts.limit(1);
            for (const auto &document: collection.find(open.view(), opts)) {
                const auto id = document["_id"].get_oid().value;
                const auto result = collection.update_one(
                        make_document(kvp("_id", id), kvp("endedAt", make_document(kvp("$exists", false)))),
                        make_document(kvp("$set", make_document(kvp("state", state), kvp("exit", exit), kvp("endedAt", jobRunDate(endedAt))))));
                return result.has_value() && result->matched_count() > 0;
            }

        } catch (const std::exception &e) {
            log_error << "Finish job run failed, instanceId: " << instanceId << ", error: " << e.what();
        }
        return false;
    }

    std::vector<Entity::EAP::JobRun> MongoEapRepository::listJobRuns(const std::string &accountId, const std::string &nameSpace,
                                                                     const std::string &applicationId, const long pageSize,
                                                                     const long pageIndex) const {

        std::vector<Entity::EAP::JobRun> runs;
        try {
            const auto collection = Database::instance().collection(JOB_RUN_COLLECTION);
            mongocxx::options::find opts;
            opts.sort(make_document(kvp("startedAt", -1)));
            if (pageSize > 0) {
                opts.limit(pageSize);
                opts.skip(std::max(0L, pageIndex) * pageSize);
            }
            // The filter outlives the loop - see startJobRun().
            const auto filter = jobRunFilter(accountId, nameSpace, applicationId);
            for (const auto &document: collection.find(filter.view(), opts)) {
                runs.push_back(Entity::EAP::JobRun::fromDocument(document));
            }
        } catch (const std::exception &e) {
            log_error << "List job runs failed, applicationId: " << applicationId << ", error: " << e.what();
        }
        return runs;
    }

    long MongoEapRepository::countJobRuns(const std::string &accountId, const std::string &nameSpace, const std::string &applicationId) const {

        try {
            return Database::instance().collection(JOB_RUN_COLLECTION).count_documents(jobRunFilter(accountId, nameSpace, applicationId).view());
        } catch (const std::exception &e) {
            log_error << "Count job runs failed, applicationId: " << applicationId << ", error: " << e.what();
        }
        return 0;
    }

    long MongoEapRepository::deleteJobRuns(const std::string &accountId, const std::string &nameSpace, const std::string &applicationId) {

        try {
            const auto result = Database::instance().collection(JOB_RUN_COLLECTION).delete_many(jobRunFilter(accountId, nameSpace, applicationId).view());
            return result.has_value() ? result->deleted_count() : 0;
        } catch (const std::exception &e) {
            log_error << "Delete job runs failed, applicationId: " << applicationId << ", error: " << e.what();
        }
        return 0;
    }

    long MongoEapRepository::deleteEndedJobRuns(const std::string &accountId, const std::string &nameSpace, const std::string &applicationId) {

        try {
            // Ended is "has an endedAt", the same test finishJobRun() uses for open, so a row is
            // either kept here or closable there - never neither.
            const auto filter = make_document(kvp("accountId", accountId), kvp("namespace", nameSpace), kvp("applicationId", applicationId),
                                              kvp("endedAt", make_document(kvp("$exists", true))));
            const auto result = Database::instance().collection(JOB_RUN_COLLECTION).delete_many(filter.view());
            return result.has_value() ? result->deleted_count() : 0;
        } catch (const std::exception &e) {
            log_error << "Delete ended job runs failed, applicationId: " << applicationId << ", error: " << e.what();
        }
        return 0;
    }

    std::optional<Entity::EAP::JobRun> MongoEapRepository::findJobRun(const std::string &accountId, const std::string &nameSpace,
                                                                      const std::string &applicationId, const std::string &runId) const {

        const auto id = jobRunId(runId);
        if (!id.has_value()) return std::nullopt;

        try {
            const auto filter = make_document(kvp("_id", *id), kvp("accountId", accountId), kvp("namespace", nameSpace), kvp("applicationId", applicationId));
            if (const auto document = Database::instance().collection(JOB_RUN_COLLECTION).find_one(filter.view()); document.has_value()) {
                return Entity::EAP::JobRun::fromDocument(document->view());
            }
        } catch (const std::exception &e) {
            log_error << "Find job run failed, applicationId: " << applicationId << ", runId: " << runId << ", error: " << e.what();
        }
        return std::nullopt;
    }

    bool MongoEapRepository::deleteEndedJobRun(const std::string &accountId, const std::string &nameSpace,
                                               const std::string &applicationId, const std::string &runId) {

        const auto id = jobRunId(runId);
        if (!id.has_value()) return false;

        try {
            const auto filter = make_document(kvp("_id", *id), kvp("accountId", accountId), kvp("namespace", nameSpace), kvp("applicationId", applicationId),
                                              kvp("endedAt", make_document(kvp("$exists", true))));
            const auto result = Database::instance().collection(JOB_RUN_COLLECTION).delete_one(filter.view());
            return result.has_value() && result->deleted_count() > 0;
        } catch (const std::exception &e) {
            log_error << "Delete job run failed, applicationId: " << applicationId << ", runId: " << runId << ", error: " << e.what();
        }
        return false;
    }

    long MongoEapRepository::abandonJobRunsOnNode(const Entity::EAP::NodeId &id,
                                                  const std::chrono::system_clock::time_point endedAt, const std::string &exit) {

        try {
            // Open is "no endedAt", as in finishJobRun(), so these can no longer be closed twice.
            const auto update = make_document(kvp("$set", make_document(kvp("state", "LOST"), kvp("exit", exit), kvp("endedAt", jobRunDate(endedAt)))));
            auto collection = Database::instance().collection(JOB_RUN_COLLECTION);

            // By the node's whole identity, and the runs from before one was recorded by its name,
            // which is all they say. Those are as old as the upgrade and go with it.
            const auto open = make_document(kvp("$exists", false));
            const auto own = make_document(kvp("accountId", id.accountId), kvp("nodeKey", id.key()), kvp("endedAt", open.view()));
            const auto unscoped = make_document(kvp("accountId", id.accountId), kvp("node", id.name),
                                                kvp("nodeKey", open.view()), kvp("endedAt", open.view()));
            long closed = 0;
            for (const auto &filter: {own.view(), unscoped.view()}) {
                if (const auto result = collection.update_many(filter, update.view()); result.has_value()) closed += result->modified_count();
            }
            return closed;
        } catch (const std::exception &e) {
            log_error << "Abandon job runs failed, node: " << id.key() << ", error: " << e.what();
        }
        return 0;
    }

}// namespace Euclid::Database
