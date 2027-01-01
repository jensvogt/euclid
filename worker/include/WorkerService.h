// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#if defined(_WIN32)

// C++ includes
#include <string>

// Worker includes
#include <ServiceName.h>

namespace Euclid::Worker::Service {

    /**
     * @brief Registers the running executable as the Windows service @p serviceName
     *        (SERVICE_AUTO_START, running as Local System), with the configuration and credentials
     *        paths baked into its start command line.
     *
     * For anyone deploying the binaries without the MSI. The package installs the same service
     * declaratively (ServiceInstall), which is the better route when there is a package: Windows
     * then owns installing, starting, stopping and removing it as steps of a transaction that rolls
     * back. This is the equivalent for a hand-built tree, and the manager has had one for the same
     * reason - see Platform::InstallService.
     *
     * Started at once, with --wait-for-config on its command line, as the MSI starts its own. A
     * fresh install has no credentials, and the service waits for them in the running state rather
     * than refusing to start - see RunWorker - so it picks them up as soon as the file is in place,
     * with no second step. Starting is reported separately, through @p startError: the service is
     * installed whether or not it came up, and a failed start is a warning rather than a failed
     * install.
     *
     * A host may have several, "euclid-wrk" and any number of "euclid-wrk-<name>", each a process of
     * its own with a configuration of its own. The name is baked into the command line too, for the
     * process to know which of them it is.
     *
     * @param serviceName     one InvalidNameReason has nothing against
     * @param configFilePath  passed to the service as --config; may be empty, in which case no
     *                        --config is baked in and the worker runs on its defaults
     * @param credentialsFilePath passed as --credentials; may be empty, in which case the worker
     *                        falls back to the invoking user's own credentials file, which for a
     *                        service means Local System's
     * @param dataDir        passed as --data-dir; may be empty, in which case the configuration's
     *                        euclid.worker.data-dir decides
     * @param startError     written with why the service did not start, or left empty if it did
     * @param start          false to register it only - what euclid-wrk --setup does under the
     *                        MSI, which starts the further workers itself once its files are in place
     * @return empty string on success; a human-readable error message otherwise (e.g.
     *         "already exists", "access denied - run as Administrator").
     */
    std::string Install(const std::string &serviceName, const std::string &configFilePath, const std::string &credentialsFilePath,
                        const std::string &dataDir, std::string &startError, bool start = true);

    /**
     * @brief Stops the service @p serviceName if it is running and removes it from the Service Control Manager.
     *
     * Stopped first, because DeleteService on a running service only marks it for deletion and the
     * registration survives until the process exits - which, for a service nobody stops, is until
     * the host reboots. An operator who then runs --install gets "already installed" and no
     * explanation.
     *
     * @return empty string on success; a human-readable error message otherwise.
     */
    std::string Uninstall(const std::string &serviceName);

}// namespace Euclid::Worker::Service

#endif
