// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// C++ includes
#include <algorithm>
#include <cstdint>

// MongoDB includes
#include <bsoncxx/builder/basic/document.hpp>
#include <bsoncxx/types.hpp>

// Euclid includes
#include <euclid/database/entity/eap/JobRun.h>

namespace Euclid::Database::Entity::EAP {

    using std::chrono::system_clock;

    namespace {

        // Read as either width, for the reason Node.cpp gives.
        long integer(const bsoncxx::document::element &field) {
            if (field.type() == bsoncxx::type::k_int64) return field.get_int64().value;
            if (field.type() == bsoncxx::type::k_int32) return field.get_int32().value;
            return 0;
        }

        std::string text(const bsoncxx::document::element &field) {
            if (field.type() == bsoncxx::type::k_string) return std::string(field.get_string().value);
            return {};
        }

        system_clock::time_point date(const bsoncxx::document::element &field) {
            if (field.type() == bsoncxx::type::k_date) return system_clock::time_point{field.get_date().value};
            return {};
        }

        bsoncxx::types::b_date bsonDate(const system_clock::time_point time) {
            return bsoncxx::types::b_date{std::chrono::duration_cast<std::chrono::milliseconds>(time.time_since_epoch())};
        }

    }// namespace

    long JobRun::elapsedMs(const system_clock::time_point now) const {
        const auto end = endedAt.value_or(now);
        return std::max(0L, static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(end - startedAt).count()));
    }

    bsoncxx::document::value JobRun::toDocument() const {

        using bsoncxx::builder::basic::kvp;

        bsoncxx::builder::basic::document document;
        document.append(kvp("accountId", accountId),
                        kvp("namespace", nameSpace),
                        kvp("applicationId", applicationId),
                        kvp("runtimeName", runtimeName),
                        kvp("instanceId", instanceId),
                        kvp("node", node),
                        kvp("host", host),
                        kvp("pid", static_cast<std::int64_t>(pid)),
                        kvp("startedAt", bsonDate(startedAt)),
                        kvp("state", state),
                        kvp("exit", exit),
                        kvp("expiresAt", bsonDate(expiresAt)));
        // Absent rather than null while running: "endedAt": null and a missing field match the
        // same {endedAt: null} filter, but only absence keeps a run that has not ended from
        // reading as one that ended at the epoch to anything that reads the date blindly.
        if (!nodeKey.empty()) document.append(kvp("nodeKey", nodeKey));
        if (endedAt.has_value()) document.append(kvp("endedAt", bsonDate(*endedAt)));
        return document.extract();
    }

    JobRun JobRun::fromDocument(const bsoncxx::document::view &doc) {

        JobRun run;
        for (const auto &field: doc) {
            const auto key = field.key();
            if (key == "_id" && field.type() == bsoncxx::type::k_oid) run.oid = field.get_oid().value.to_string();
            else if (key == "accountId") run.accountId = text(field);
            else if (key == "namespace") run.nameSpace = text(field);
            else if (key == "applicationId") run.applicationId = text(field);
            else if (key == "runtimeName") run.runtimeName = text(field);
            else if (key == "instanceId") run.instanceId = text(field);
            else if (key == "node") run.node = text(field);
            else if (key == "nodeKey") run.nodeKey = text(field);
            else if (key == "host") run.host = text(field);
            else if (key == "pid") run.pid = integer(field);
            else if (key == "startedAt") run.startedAt = date(field);
            else if (key == "endedAt" && field.type() == bsoncxx::type::k_date) run.endedAt = date(field);
            else if (key == "state") run.state = text(field);
            else if (key == "exit") run.exit = text(field);
            else if (key == "expiresAt") run.expiresAt = date(field);
        }
        return run;
    }

    bool EndsJobRun(const std::string &state) {
        return state == "COMPLETED" || state == "CRASHED" || state == "OOM_KILLED" || state == "STOPPED";
    }

}// namespace Euclid::Database::Entity::EAP
