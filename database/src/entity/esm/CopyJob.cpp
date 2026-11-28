// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include <bsoncxx/types.hpp>

// Euclid includes
#include <euclid/database/entity/esm/CopyJob.h>

namespace Euclid::Database::Entity::ESM {

    using std::chrono::system_clock;
    using bsoncxx::builder::basic::kvp;

    namespace {

        bsoncxx::types::b_date asDate(const system_clock::time_point &when) {
            return bsoncxx::types::b_date{std::chrono::duration_cast<std::chrono::milliseconds>(when.time_since_epoch())};
        }

        long asLong(const bsoncxx::document::element &field) {
            return field.type() == bsoncxx::type::k_int32 ? field.get_int32().value : static_cast<long>(field.get_int64().value);
        }

    }// namespace

    bsoncxx::document::value CopyJob::toDocument() const {

        bsoncxx::builder::basic::document document;
        document.append(kvp("jobId", jobId),
                        kvp("sourceErn", sourceErn),
                        kvp("targetErn", targetErn),
                        kvp("userId", userId),
                        kvp("notify", notify),
                        kvp("claimedBy", claimedBy),
                        kvp("claimedAt", asDate(claimedAt)),
                        kvp("lastKey", lastKey),
                        kvp("copiedObjects", static_cast<std::int64_t>(copiedObjects)),
                        kvp("copiedSize", static_cast<std::int64_t>(copiedSize)),
                        kvp("linkedObjects", static_cast<std::int64_t>(linkedObjects)),
                        kvp("skippedObjects", static_cast<std::int64_t>(skippedObjects)),
                        kvp("error", error),
                        kvp("created", asDate(created)),
                        kvp("modified", asDate(modified)));
        // Absent while running, rather than a zero date: the claim query asks for jobs without one.
        if (finished.has_value()) document.append(kvp("finished", asDate(*finished)));
        return document.extract();
    }

    CopyJob CopyJob::fromDocument(const std::optional<bsoncxx::document::view> &document) {

        if (!document) return {};

        CopyJob job;
        for (const auto &field: *document) {
            if (const auto key = field.key(); key == "_id") job.oid = field.get_oid().value.to_string();
            else if (key == "jobId") job.jobId = std::string(field.get_string().value);
            else if (key == "sourceErn") job.sourceErn = std::string(field.get_string().value);
            else if (key == "targetErn") job.targetErn = std::string(field.get_string().value);
            else if (key == "userId") job.userId = std::string(field.get_string().value);
            else if (key == "notify") job.notify = field.get_bool().value;
            else if (key == "claimedBy") job.claimedBy = std::string(field.get_string().value);
            else if (key == "claimedAt") job.claimedAt = system_clock::time_point{field.get_date().value};
            else if (key == "lastKey") job.lastKey = std::string(field.get_string().value);
            else if (key == "copiedObjects") job.copiedObjects = asLong(field);
            else if (key == "copiedSize") job.copiedSize = asLong(field);
            else if (key == "linkedObjects") job.linkedObjects = asLong(field);
            else if (key == "skippedObjects") job.skippedObjects = asLong(field);
            else if (key == "finished" && field.type() == bsoncxx::type::k_date) job.finished = system_clock::time_point{field.get_date().value};
            else if (key == "error") job.error = std::string(field.get_string().value);
            else if (key == "created") job.created = system_clock::time_point{field.get_date().value};
            else if (key == "modified") job.modified = system_clock::time_point{field.get_date().value};
        }
        return job;
    }

}// namespace Euclid::Database::Entity::ESM
