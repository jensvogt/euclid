// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

// C++ includes
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

// Boost includes
#include <boost/json.hpp>

//
// euclid-wrk --setup: writes the configuration of one worker per namespace on this host, which is
// what the MSI's setup page calls, and what an operator can call by hand on any platform.
//
// Only the planning and the rendering are here, and neither touches the file system or the Service
// Control Manager, so they can be tested anywhere. main.cpp reads the files, writes them and
// registers the services.
//
namespace Euclid::Worker::Setup {

    /**
     * @brief What the operator asked for. An empty string means "leave what the file says".
     */
    struct Request {

        // One worker each, in this order. The first is the package's own worker, "euclid-wrk".
        std::vector<std::string> namespaces;

        std::string endpoint;
        std::string region;
        std::string accountId;
        std::string caCert;
        std::string address;

        // Split evenly between the workers, so that two never hand out the same port.
        long portMin = 9000;
        long portMax = 9999;

        // What each worker keeps back from what it offers, when the operator says. Otherwise, with
        // more than one worker and the host's memory known, one that leaves each worker its share:
        // every worker offers the whole host less its reserve, so three workers with the default
        // reserve would offer the master three times what the host has.
        std::optional<long> memoryReserveMb;
        std::optional<long> hostMemoryMb;

        // Overwrite a configuration that already serves another namespace or account.
        bool force{};
    };

    /**
     * @brief One worker of the plan.
     */
    struct Worker {
        std::string nameSpace;
        std::string serviceName;
        std::filesystem::path configFile;
        std::filesystem::path dataDir;
        std::string logPrefix;
        long portMin{};
        long portMax{};
        std::optional<long> memoryReserveMb;
    };

    /**
     * @brief Splits "dev, int,prod" into its trimmed, non-empty parts.
     */
    std::vector<std::string> SplitList(const std::string &list);

    /**
     * @brief Parses "9000-9999"; std::nullopt when it is not a range of ports low to high.
     */
    std::optional<std::pair<long, long>> ParsePortRange(const std::string &range);

    /**
     * @brief Which worker goes where.
     *
     * The first namespace is served by the package's worker, "euclid-wrk", configured by
     * @p etcDir/euclid-wrk.json and keeping its data in @p dataDir. Each further one is
     * "euclid-wrk-<namespace>", configured by euclid-wrk-<namespace>.json - the file the Linux template
     * unit euclid-wrk@<namespace> reads - with its data in @p dataDir/<namespace>, which is inside what
     * that unit may write.
     *
     * @return empty string on success, otherwise why the request cannot be planned
     */
    std::string Plan(const Request &request, const std::filesystem::path &etcDir, const std::filesystem::path &dataDir, std::vector<Worker> &workers);

    /**
     * @brief The configuration of @p worker: @p base, which is the file already there or else the
     *        package's template, with what the setup decides set in it. Everything else in @p base -
     *        runtimes, labels, the credentials path, the log directory - is kept as it is.
     *
     * @param out written with the pretty-printed JSON
     * @return empty string on success; otherwise why @p base is not to be overwritten, which is a
     *         configuration serving another namespace or account, unless the request says to force it
     */
    std::string Render(const Request &request, const Worker &worker, boost::json::object base, std::string &out);

    /**
     * @brief Parses a configuration file's @p text, which has to be a JSON object.
     *
     * A file that does not parse is the commonest reason a worker does not start, and "syntax error"
     * alone leaves its reader to find the one missing comma in it - so the error says where.
     *
     * @param error written with what is wrong and where, e.g. "line 31, column 7: syntax error";
     *              left empty on success
     * @return the object, or std::nullopt when @p error says why not
     */
    std::optional<boost::json::object> ParseConfig(const std::string &text, std::string &error);

}// namespace Euclid::Worker::Setup
