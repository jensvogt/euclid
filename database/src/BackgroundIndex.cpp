// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// C++ includes
#include <chrono>
#include <memory>
#include <thread>

// MongoDB includes
#include <mongocxx/options/index.hpp>

// Euclid includes
#include <euclid/core/LogStream.h>
#include <euclid/database/BackgroundIndex.h>
#include <euclid/database/Database.h>
#include <euclid/database/PeriodicClaim.h>

namespace Euclid::Database {

    namespace {

        // How long a build's claim holds. Long enough that a slow but healthy build is not asked
        // for twice in a row, short enough that a builder that died is succeeded the same hour.
        constexpr auto kClaimLease = std::chrono::hours(1);

        // How often a process that is not building looks whether the index exists yet.
        constexpr auto kPollInterval = std::chrono::seconds(60);

        // The name MongoDB gives an index by default, "queueErn_1_status_1_size_1" - used for the
        // claim, so that each index has its own, and in the log.
        std::string indexName(const bsoncxx::document::view keys) {
            std::string name;
            for (const auto &field: keys) {
                if (!name.empty()) name += "_";
                name += std::string(field.key()) + "_";
                switch (field.type()) {
                    case bsoncxx::type::k_int32: name += std::to_string(field.get_int32().value); break;
                    case bsoncxx::type::k_int64: name += std::to_string(field.get_int64().value); break;
                    case bsoncxx::type::k_string: name += std::string(field.get_string().value); break;
                    default: name += "x"; break;
                }
            }
            return name;
        }

        void build(const BackgroundIndex &index, const std::optional<std::int32_t> commitQuorum) {
            // Options built here, beside the filter they point into, and used before either goes.
            mongocxx::options::index options;
            if (index.sparse) options.sparse(true);
            if (index.partialFilter.has_value()) options.partial_filter_expression(index.partialFilter->view());

            const auto collection = Database::instance().collection(index.collection);
            if (commitQuorum.has_value()) collection.create_index(index.keys.view(), options, *commitQuorum);
            else collection.create_index(index.keys.view(), options);
        }

        void afterBuilt(const BackgroundIndex &index) {
            if (!index.afterBuilt) return;
            try {
                index.afterBuilt();
            } catch (const std::exception &e) {
                log_warning << "Follow-up to building the " << index.label << " failed, error: " << e.what();
            }
        }

    }// namespace

    void EnsureIndexInBackground(BackgroundIndex request) {

        if (Database::instance().inMemory()) {
            build(request, std::nullopt);
            afterBuilt(request);
            return;
        }

        // Shared, so the detached thread owns it: a BackgroundIndex holds a std::function, and a
        // lambda capturing one by value would have to copy it.
        auto shared = std::make_shared<const BackgroundIndex>(std::move(request));
        std::thread([shared] {
            const auto &index = *shared;
            const auto name = indexName(index.keys.view());
            const auto claim = "index-build:" + index.collection + ":" + name;
            bool announced = false;

            while (true) {
                try {
                    // The usual case on every start: it is there, and this is all that happens.
                    if (Database::instance().collection(index.collection).has_index(index.keys.view())) {
                        afterBuilt(index);
                        return;
                    }

                    if (ClaimPeriodicRun(claim, std::chrono::duration_cast<std::chrono::seconds>(kClaimLease))) {
                        log_info << "Building the " << index.label << " in the background, collection: " << index.collection
                                 << ", index: " << name;
                        const auto started = std::chrono::steady_clock::now();
                        build(index, 1);
                        log_info << "Built the " << index.label << ", seconds: "
                                 << std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - started).count();
                        afterBuilt(index);
                        return;
                    }

                    if (!announced) {
                        log_debug << "The " << index.label << " is being built by another process; waiting for it, index: " << name;
                        announced = true;
                    }

                } catch (const std::exception &e) {
                    // A socket timeout is the usual one, and is not a failure: the build carries on
                    // in MongoDB after the client stops waiting. Either way the loop looks again,
                    // and after the claim lapses another process asks again.
                    const std::string what = e.what();
                    if (what.find("timeout") != std::string::npos) {
                        log_info << "Still building the " << index.label << " in MongoDB after the request timed out; "
                                 << "it finishes on the server, index: " << name;
                    } else {
                        log_error << "Building the " << index.label << " failed, will try again, index: " << name << ", error: " << what;
                    }
                }
                std::this_thread::sleep_for(kPollInterval);
            }
        }).detach();
    }

}// namespace Euclid::Database
