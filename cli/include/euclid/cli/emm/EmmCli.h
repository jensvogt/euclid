// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

// C++ includes
#include <iostream>
#include <string>
#include <utility>
#include <vector>

// Boost includes
#include <boost/json.hpp>
#include <boost/program_options.hpp>

// Euclid includes
#include <euclid/cli/BaseCli.h>
#include <euclid/cli/credentials/Credentials.h>
#include <euclid/cli/help/CliHelp.h>
#include <euclid/cli/http/HttpClient.h>
#include <euclid/core/JsonUtils.h>
#include <euclid/core/LogStream.h>

namespace Euclid::CLI {

    /**
     * @brief Processes commands for the "emm" (Euclid module manager) module (e.g. "emm list-modules").
     *
     * @author jensvogt47\@gmail.com
     */
    class EmmCli final : BaseCli {

    public:

        /**
         * @brief Constructs the handler.
         *
         * @param endpoint  Euclid server endpoint
         * @param authentication authentication including the bearer token used to authenticate requests
         * @param pretty pretty print output
         * @param caCertPath if non-empty, path to a PEM CA certificate trusted in addition to the
         * system trust store, e.g. for self-signed development certificates
         */
        explicit EmmCli(std::string endpoint, Credentials::Entry authentication = {}, bool pretty = true, std::string caCertPath = {});

        /**
         * @brief Every action this module takes, with the one-line summary each is listed by.
         *
         * @return the actions, in the order "help" lists them
         */
        static const std::vector<std::pair<std::string, std::string> > &Actions();

        /**
         * @brief Dispatches to the handler for the given action. Returns the process exit code.
         *
         * @param action action string
         * @param args list of action arguments
         */
        [[nodiscard]]
        int process(const std::string &action, const std::vector<std::string> &args) const;

    private:

        /**
         * @brief Lists modules known to the manager, as persisted in the module repository
         * (Mongo or in-memory, per euclid.database.backend).
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int listModules(const std::vector<std::string> &args) const;

        /**
         * @brief Shows the version of the euclid-mgr the endpoint is served by.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int getServerVersion(const std::vector<std::string> &args) const;

        /**
         * @brief Lists the backups EMM has written, newest first, and how the nightly backup is
         * configured.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int listBackups(const std::vector<std::string> &args) const;

        /**
         * @brief Starts a backup now, as the nightly one would write it, and returns once it has
         * started.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int createBackup(const std::vector<std::string> &args) const;

        /**
         * @brief Sets the instance limits the autoscaler works within for one module.
         *
         * Either limit may be given on its own; the one left out keeps whatever is in force. The
         * setting is persisted and applied to the running manager, so it outlives a restart rather
         * than reverting to what the configuration file says.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int setInstances(const std::vector<std::string> &args) const;

        /**
         * @brief Shows the instance limits in force for one module, and where each comes from.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int getInstances(const std::vector<std::string> &args) const;

        /**
         * @brief Shows the number of worker threads a module's processes run, and where it comes from.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int getThreads(const std::vector<std::string> &args) const;

        /**
         * @brief Sets the number of worker threads one module's processes serve requests with.
         *
         * The setting is persisted and takes precedence over euclid.json. A thread count is fixed
         * when a process starts, so the manager restarts the module's instances - one at a time,
         * so the pool keeps serving - to put it into effect.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int setThreads(const std::vector<std::string> &args) const;

        /**
         * @brief Sets the level a module's own output is logged at.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int setLogLevel(const std::vector<std::string> &args) const;

        /**
         * @brief Shows the level a module's own output is logged at, and where that level comes from.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int getLogLevel(const std::vector<std::string> &args) const;

        /**
         * @brief Stops a module and keeps it stopped, or lets it run again.
         *
         * Records desired state rather than issuing a one-off stop: an instance that is merely
         * stopped is one the manager brings straight back, so this is what makes a stop hold
         * across crashes, scale events and manager restarts.
         *
         * @param args command line arguments
         * @param stopped true for "stop-module", false for "start-module"
         * @return ok
         */
        [[nodiscard]]
        int setModuleStopped(const std::vector<std::string> &args, bool stopped) const;

        /**
         * @brief Restarts a module's instances, one at a time, without changing anything about it.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int restartModule(const std::vector<std::string> &args) const;

        /**
         * @brief Exports one or more modules' own MongoDB collections to a local JSON file.
         * --module takes a comma-separated list; --all exports every module instead - exactly one
         * of the two is required. By default only each module's top-level resource collection(s)
         * are included (what euclid-cli's own list-* actions show: queues, topics, buckets, ...);
         * --full additionally includes the bulk child data each resource owns (EQS/ENS messages,
         * ESM objects).
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int exportModule(const std::vector<std::string> &args) const;

        /**
         * @brief Imports a JSON file previously written by "emm export" back into MongoDB,
         * upserting each document by "_id" (replacing the whole document, not merging fields).
         * --module optionally restricts the import to a comma-separated subset of the modules
         * present in the file; by default everything the file contains is imported.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int importModule(const std::vector<std::string> &args) const;

        /**
         * @brief Euclid endpoint
         */
        std::string _endpoint;

        /**
         * @brief Bearer token used to authenticate requests, or empty if not logged in.
         */
        Credentials::Entry _authentication;

        /**
         * @brief Pretty print flag
         */
        bool _pretty;

        /**
         * @brief Path to an additional PEM CA certificate to trust, or empty to use only the
         * system trust store.
         */
        std::string _caCertPath;
    };

}