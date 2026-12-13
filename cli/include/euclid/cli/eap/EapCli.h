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
     * @brief Processes commands for the "eap" (Euclid application) module (e.g. "eap list-applications").
     *
     * @author jensvogt47\@gmail.com
     */
    class EapCli final : BaseCli {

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
        explicit EapCli(std::string endpoint, Credentials::Entry authentication = {}, bool pretty = true, std::string caCertPath = {});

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
         * @brief Defines a new application from an artifact stored in an ESM bucket.
         *
         * The application is created stopped; "start-application" is what asks the manager to run it.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int createApplication(const std::vector<std::string> &args) const;

        /**
         * @brief Changes an existing application's definition.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int updateApplication(const std::vector<std::string> &args) const;

        /**
         * @brief Defines the same application again in another namespace, leaving the original.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int copyApplication(const std::vector<std::string> &args) const;

        /**
         * @brief Changes how many instances an application runs, without restarting it.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int scaleApplication(const std::vector<std::string> &args) const;

        /**
         * @brief eap set-application-limits: the per-instance memory limit, without a restart.
         */
        int setApplicationLimits(const std::vector<std::string> &args) const;

        /**
         * @brief Deploys a new build of an application from a local file.
         *
         * The two commands this replaces - uploading the artifact, then updating the definition so
         * the manager restarts onto it - are always run together and always in that order, and
         * doing only the first is a deployment that silently does not happen.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int redeployApplication(const std::vector<std::string> &args) const;

        /**
         * @brief Stores an application's declaration folder beside its artifact and applies it.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int deployInfrastructure(const std::vector<std::string> &args) const;

        /**
         * @brief get-platform and list-platforms: what the platform declarations of a namespace own.
         */
        int platformInfo(const std::string &action, const std::vector<std::string> &args) const;

        /**
         * @brief Lists applications, with how many instances of each are actually running.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int listApplications(const std::vector<std::string> &args) const;

        /**
         * @brief Shows one application's definition and observed state.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int getApplication(const std::vector<std::string> &args) const;

        /**
         * @brief Prints an application's output - the last lines, and with --follow what it writes
         * next - over the gateway's websocket (logs-subscribe), not over HTTP: there is no HTTP
         * action for it, since a stream is what is being asked for.
         */
        int logs(const std::vector<std::string> &args) const;

        /**
         * @brief Lists a JOB application's runs: start, end, elapsed time and how each ended.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int listJobRuns(const std::vector<std::string> &args) const;

        /**
         * @brief Removes a JOB application's run history.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int clearJobHistory(const std::vector<std::string> &args) const;

        /**
         * @brief Removes one run from a JOB application's history.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int deleteJobRun(const std::vector<std::string> &args) const;

        /**
         * @brief Deletes an application, stopping it if it is running.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int deleteApplication(const std::vector<std::string> &args) const;

        /**
         * @brief Asks the manager to run an application.
         *
         * @param args command line arguments
         * @param start true to start, false to stop
         * @return ok
         */
        [[nodiscard]]
        int setState(const std::vector<std::string> &args, bool start) const;

        /**
         * @brief Asks the manager to start an application's instances again.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int restartApplication(const std::vector<std::string> &args) const;

        /**
         * @brief Asks the manager to spread an application's instances over the nodes again.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int rebalanceApplication(const std::vector<std::string> &args) const;

        /**
         * @brief Sets the level an application's own output is logged at.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int setLogLevel(const std::vector<std::string> &args) const;

        /**
         * @brief Applies an application's euclid/ manifest: creates what it owns, checks what it
         * uses, and says what it did before it does it.
         *
         * @par
         * The same work EAP will do at deploy, from a source tree and under a human's eye first.
         * That order is deliberate: an apply that runs unattended inside a deployment is a bad
         * place to discover what the rules turned out to be.
         *
         * @param args command line arguments
         * @return 0 when the installation matches the manifest, 1 when something is wrong with the
         * manifest or could not be applied, 2 when the question could not be asked at all - the
         * same three answers Euclid::CLI::Exists gives, for the same reason.
         */
        [[nodiscard]]
        int applyManifest(const std::vector<std::string> &args) const;

        /**
         * @brief Lists the worker nodes registered in the account.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int listNodes(const std::vector<std::string> &args) const;

        /**
         * @brief Lists the outside sites applications call through egress permits, with their
         * limits and how each stands now.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int listEgressSites(const std::vector<std::string> &args) const;

        /**
         * @brief Sets how fast all applications together may call one outside site.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int setEgressLimit(const std::vector<std::string> &args) const;

        /**
         * @brief Returns one outside site to the default egress limits.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int deleteEgressLimit(const std::vector<std::string> &args) const;

        /**
         * @brief Forgets one outside site of one application entirely.
         *
         * @par
         * Its limit, its bucket, its slots and when it was last called. Not a ban: a site the
         * application still calls is listed again on its next request for a permit.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int deleteEgressSite(const std::vector<std::string> &args) const;

        /**
         * @brief Posts one egress action and prints its answer.
         *
         * @param action  the eap action
         * @param request its body
         * @return ok
         */
        [[nodiscard]]
        int postEgress(const std::string &action, const boost::json::object &request) const;

        /**
         * @brief Shows one worker node's registration.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int getNode(const std::vector<std::string> &args) const;

        /**
         * @brief Removes a worker node's registration, freeing its name for another principal.
         *
         * @param args command line arguments
         * @return ok
         */
        [[nodiscard]]
        int deleteNode(const std::vector<std::string> &args) const;

        std::string _endpoint;
        Credentials::Entry _authentication;
        bool _pretty;
        std::string _caCertPath;
    };

}// namespace Euclid::CLI
