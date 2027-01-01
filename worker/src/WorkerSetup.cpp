// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include <WorkerSetup.h>

// C++ includes
#include <algorithm>
#include <charconv>
#include <set>

// Euclid includes
#include <ServiceName.h>
#include <euclid/core/JsonUtils.h>

namespace Euclid::Worker::Setup {

    namespace {

        // Fewer than this and a worker runs out of ports after a handful of instances, which is a
        // failure nobody would trace back to the setup.
        constexpr long MinPortsPerWorker = 10;

        // What the worker keeps back by default (euclid.worker.memory-reserve-mb), and so what the host
        // keeps for itself when it is shared.
        constexpr long DefaultReserveMb = 1024;

        std::string Trim(const std::string &text) {
            const auto first = text.find_first_not_of(" \t\r\n");
            if (first == std::string::npos) return "";
            const auto last = text.find_last_not_of(" \t\r\n");
            return text.substr(first, last - first + 1);
        }

        std::optional<long> ParseLong(const std::string &text) {
            long value{};
            const auto *end = text.data() + text.size();
            if (const auto [ptr, ec] = std::from_chars(text.data(), end, value); ec != std::errc{} || ptr != end) return std::nullopt;
            return value;
        }

        boost::json::object &ObjectAt(boost::json::object &parent, const char *key) {
            auto &value = parent[key];
            if (!value.is_object()) value = boost::json::object{};
            return value.as_object();
        }

        std::string StringAt(const boost::json::object &parent, const char *key) {
            const auto *value = parent.if_contains(key);
            return value && value->is_string() ? std::string(value->as_string()) : "";
        }

    }// namespace

    std::vector<std::string> SplitList(const std::string &list) {
        std::vector<std::string> parts;
        std::size_t start = 0;
        while (start <= list.size()) {
            const auto comma = list.find(',', start);
            const auto end = comma == std::string::npos ? list.size() : comma;
            if (auto part = Trim(list.substr(start, end - start)); !part.empty()) parts.push_back(std::move(part));
            if (comma == std::string::npos) break;
            start = comma + 1;
        }
        return parts;
    }

    std::optional<std::pair<long, long>> ParsePortRange(const std::string &range) {
        const auto dash = range.find('-');
        if (dash == std::string::npos) return std::nullopt;
        const auto low = ParseLong(Trim(range.substr(0, dash)));
        const auto high = ParseLong(Trim(range.substr(dash + 1)));
        if (!low || !high || *low < 1 || *high > 65535 || *low > *high) return std::nullopt;
        return std::make_pair(*low, *high);
    }

    std::string Plan(const Request &request, const std::filesystem::path &etcDir, const std::filesystem::path &dataDir, std::vector<Worker> &workers) {

        workers.clear();
        if (request.namespaces.empty()) return "no namespace given: --namespace takes one or more, separated by commas";

        // "*" is a worker for all of the account's namespaces, which leaves nothing for a second one.
        std::set<std::string> seen;
        for (std::size_t i = 0; i < request.namespaces.size(); ++i) {
            const auto &ns = request.namespaces[i];
            if (!seen.insert(ns).second) return "namespace '" + ns + "' is given twice";
            if (ns == "*") {
                if (request.namespaces.size() > 1) return "'*' serves every namespace and cannot be combined with others";
                continue;
            }
            if (const auto reason = Service::InvalidNameReason(std::string(Service::Name) + "-" + ns); !reason.empty()) {
                return "namespace '" + ns + "' cannot name a worker: " + reason;
            }
        }

        const auto count = static_cast<long>(request.namespaces.size());
        if (request.portMin < 1 || request.portMax > 65535 || request.portMin > request.portMax) return "the port range is not one";
        const long perWorker = (request.portMax - request.portMin + 1) / count;
        if (perWorker < MinPortsPerWorker) {
            return "the port range " + std::to_string(request.portMin) + "-" + std::to_string(request.portMax) + " leaves fewer than " +
                   std::to_string(MinPortsPerWorker) + " ports per worker";
        }

        std::optional<long> reserve = request.memoryReserveMb;
        if (reserve && *reserve < 0) return "the memory reserve cannot be negative";
        if (!reserve && count > 1 && request.hostMemoryMb && *request.hostMemoryMb > DefaultReserveMb) {
            const long share = (*request.hostMemoryMb - DefaultReserveMb) / count;
            reserve = *request.hostMemoryMb - share;
        }

        for (long i = 0; i < count; ++i) {
            const auto &ns = request.namespaces[static_cast<std::size_t>(i)];
            Worker worker;
            worker.nameSpace = ns;
            worker.serviceName = i == 0 ? std::string(Service::Name) : std::string(Service::Name) + "-" + ns;
            worker.configFile = etcDir / (worker.serviceName + ".json");
            worker.dataDir = i == 0 ? dataDir : dataDir / ns;
            worker.logPrefix = worker.serviceName;
            worker.portMin = request.portMin + i * perWorker;
            // The last one takes what the division left over.
            worker.portMax = i == count - 1 ? request.portMax : worker.portMin + perWorker - 1;
            worker.memoryReserveMb = reserve;
            workers.push_back(std::move(worker));
        }
        return "";
    }

    std::optional<boost::json::object> ParseConfig(const std::string &text, std::string &error) {

        error.clear();
        boost::json::parser parser;
        boost::system::error_code ec;
        // On an error, how far the parser got - which is where the error is.
        const std::size_t consumed = parser.write(text.data(), text.size(), ec);
        if (ec) {
            const auto upTo = text.substr(0, std::min(consumed, text.size()));
            const auto line = 1 + std::count(upTo.begin(), upTo.end(), '\n');
            const auto lastNewline = upTo.rfind('\n');
            const auto column = 1 + (lastNewline == std::string::npos ? upTo.size() : upTo.size() - lastNewline - 1);
            error = "line " + std::to_string(line) + ", column " + std::to_string(column) + ": " + ec.message();
            return std::nullopt;
        }
        auto value = parser.release();
        if (!value.is_object()) {
            error = "not a JSON object";
            return std::nullopt;
        }
        return std::move(value.as_object());
    }

    std::string Render(const Request &request, const Worker &worker, boost::json::object base, std::string &out) {

        // Looked up one at a time: adding a key to an object can move the values it already holds,
        // so a reference into "euclid" is only good until the next key is added to it.
        auto &settings = ObjectAt(ObjectAt(base, "euclid"), "worker");

        // A file that already serves something else is somebody's worker, not a template.
        if (!request.force) {
            const auto ns = StringAt(settings, "namespace");
            if (!ns.empty() && ns != worker.nameSpace) {
                return worker.configFile.string() + " already serves namespace '" + ns + "', not '" + worker.nameSpace + "' (--force overwrites it)";
            }
            const auto account = StringAt(settings, "account-id");
            if (!account.empty() && !request.accountId.empty() && account != request.accountId) {
                return worker.configFile.string() + " already serves account " + account + ", not " + request.accountId + " (--force overwrites it)";
            }
        }

        const auto setIfGiven = [&settings](const char *key, const std::string &value) {
            if (!value.empty()) settings[key] = value;
        };
        setIfGiven("endpoint", request.endpoint);
        setIfGiven("region", request.region);
        setIfGiven("account-id", request.accountId);
        setIfGiven("ca-cert", request.caCert);
        setIfGiven("address", request.address);

        settings["namespace"] = worker.nameSpace;
        settings["data-dir"] = worker.dataDir.string();
        settings["http-port-min"] = worker.portMin;
        settings["http-port-max"] = worker.portMax;
        if (worker.memoryReserveMb) settings["memory-reserve-mb"] = *worker.memoryReserveMb;

        ObjectAt(ObjectAt(base, "euclid"), "logging")["prefix"] = worker.logPrefix;

        out = Core::PrettyPrint(boost::json::value(std::move(base)));
        return "";
    }

}// namespace Euclid::Worker::Setup
