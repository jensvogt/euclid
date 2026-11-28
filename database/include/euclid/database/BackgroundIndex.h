// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

// C++ includes
#include <functional>
#include <optional>
#include <string>

// MongoDB includes
#include <bsoncxx/document/value.hpp>

namespace Euclid::Database {

    /**
     * @brief An index to build over a collection that may be large, without making anybody wait.
     *
     * @par
     * Everything the build needs is owned here, filter included. mongocxx's index options keep
     * views rather than copies, and a filter built in the argument of partial_filter_expression()
     * is freed before the build reads it - which crashed euclid-mgr at startup on 2026-11-28.
     */
    struct BackgroundIndex {

        /**
         * @brief Collection to build it on.
         */
        std::string collection;

        /**
         * @brief The index's keys, in order.
         */
        bsoncxx::document::value keys;

        /**
         * @brief For a partial index, the filter a document has to match to be entered.
         */
        std::optional<bsoncxx::document::value> partialFilter;

        /**
         * @brief Whether the index is sparse.
         */
        bool sparse{false};

        /**
         * @brief How the index is named in the log: "EQS recount index".
         */
        std::string label;

        /**
         * @brief Run once the index exists, in every process that sees it exist - so it has to be
         * idempotent. For dropping the index this one replaces, say.
         */
        std::function<void()> afterBuilt;
    };

    /**
     * @brief Makes sure an index exists, building it in the background when it does not.
     *
     * @par
     * Every euclid module process constructs every repository, so whatever a repository does about
     * its indexes at startup, about thirty processes do at once - and again on every restart and
     * scale-up. For an index that exists that is one cheap listIndexes each. For one that has to
     * be built over millions of documents, asking for it from every process meant every process
     * queued a createIndexes behind the build: 300 of them, waiting for five hours, on 2026-11-28.
     *
     * @par
     * So: each process looks first, and does nothing more when the index is there. When it is
     * not, one process - whichever claims the build, see ClaimPeriodicRun() - asks for it, with
     * commitQuorum 1 so that a secondary that is down or behind cannot hold the primary's build
     * open. The others look again once a minute until it exists. A claim lapses after an hour, so
     * a builder that died, or whose request timed out while MongoDB carried on building, is
     * succeeded by another that asks again, which joins the build still running if there is one.
     *
     * @par
     * The in-memory backend has nothing to build from, so it gets the index inline.
     */
    void EnsureIndexInBackground(BackgroundIndex index);

}// namespace Euclid::Database
