// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

// C++ includes
#include <chrono>
#include <optional>
#include <string>

// MongoDB includes
#include <bsoncxx/builder/basic/document.hpp>
#include <bsoncxx/document/value.hpp>
#include <bsoncxx/document/view.hpp>

// Euclid includes
#include <euclid/database/entity/BaseEntity.h>

namespace Euclid::Database::Entity::ESM {

    /**
     * @brief A bucket copy that has been accepted: the target bucket exists, and its objects are
     * being copied into it.
     *
     * @par
     * The same shape as PurgeJob, for the same reason: a copy of a large bucket takes far longer
     * than a request, and the thread doing it can be stopped by the autoscaler at any time. The
     * document is the record that the work exists; whichever instance finds it unclaimed, or
     * claimed by one that has stopped refreshing it, carries on.
     *
     * @par
     * Unlike a purge, a copy cannot work out from the buckets alone how far it got, so it keeps a
     * cursor: the last key it finished. Objects are copied in key order, and a worker that takes
     * the job over starts after that key. An object already in the target is skipped rather than
     * copied again, so the page that was in progress when a worker stopped is safe to redo.
     *
     * @par
     * Kept after it finishes, with the time it did and anything that went wrong, so that
     * get-copy-job can still answer "is it done, and how did it go" - and removed by the sweep a
     * week later.
     */
    struct CopyJob final : BaseEntity {

        /**
         * @brief ID
         */
        std::string oid;

        /**
         * @brief This job's own id, and what the caller is told so it can ask after it.
         */
        std::string jobId;

        /**
         * @brief Bucket being copied.
         */
        std::string sourceErn;

        /**
         * @brief Bucket being copied into, created when the copy was accepted.
         */
        std::string targetErn;

        /**
         * @brief Who asked, carried into the creation events each copied object raises.
         */
        std::string userId;

        /**
         * @brief Whether each copied object is announced to the target bucket's subscribers. Off
         * unless asked for: a copy of a million objects is a million events.
         */
        bool notify{false};

        /**
         * @brief The instance working this job, empty when nobody is.
         */
        std::string claimedBy;

        /**
         * @brief When the claim was last refreshed - after every page.
         */
        std::chrono::system_clock::time_point claimedAt{};

        /**
         * @brief The last key copied; the next page starts after it. Empty before the first page.
         */
        std::string lastKey;

        /**
         * @brief Objects copied so far, directory markers included.
         */
        long copiedObjects{};

        /**
         * @brief Bytes copied so far.
         */
        long copiedSize{};

        /**
         * @brief How many of the copied objects share their file with the source through a hard
         * link rather than having their own copy of the bytes.
         */
        long linkedObjects{};

        /**
         * @brief Objects not copied: archived by the source's lifecycle rules, or whose file was
         * missing. Each is logged.
         */
        long skippedObjects{};

        /**
         * @brief When the copy finished, or nothing while it is running.
         */
        std::optional<std::chrono::system_clock::time_point> finished;

        /**
         * @brief Why it stopped, when it stopped for a reason other than being done - the target
         * bucket deleted while it ran, say. Empty otherwise.
         */
        std::string error;

        /**
         * @brief Creation timestamp
         */
        std::chrono::system_clock::time_point created = std::chrono::system_clock::now();

        /**
         * @brief Last modification timestamp
         */
        std::chrono::system_clock::time_point modified = std::chrono::system_clock::now();

        /**
         * @brief Converts the entity to a MongoDB document
         */
        [[nodiscard]]
        bsoncxx::document::value toDocument() const;

        /**
         * @brief Converts a MongoDB document to an entity
         */
        static CopyJob fromDocument(const std::optional<bsoncxx::document::view> &document);
    };

}// namespace Euclid::Database::Entity::ESM
