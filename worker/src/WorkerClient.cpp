// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// C++ includes
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <ranges>
#include <string_view>
#include <utility>
#include <vector>

// Boost includes
#include <boost/url.hpp>

#ifdef _WIN32
#include <io.h>
#include <thread>
#else
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <thread>
#include <sys/resource.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

// The process environment, which a child is given in full - see WorkerClient::start. Declared
// rather than taken from <unistd.h>, which only declares it on glibc with _GNU_SOURCE.
extern char **environ;
#endif

// Euclid includes
#include <WorkerClient.h>
#include <euclid/core/ApplicationLaunch.h>
#include <euclid/core/Configuration.h>
#include <euclid/core/Version.h>
#include <euclid/core/CryptoUtils.h>
#include <euclid/core/DateTimeUtils.h>
#include <euclid/core/LogStream.h>
#include <euclid/core/SystemUtils.h>
#ifdef _WIN32
// After everything else: it brings <windows.h>, which has to follow Boost.Asio's winsock headers.
#include <euclid/core/WindowsProcess.h>
#endif

namespace Euclid::Worker {

    namespace {

        // How long an instance asked to stop is given before it is killed:
        // euclid.worker.stop-grace-seconds, 20 by default.
        //
        // Long enough for an application to finish what it has started - euclid-spring's listener
        // container stops fetching and waits for its handlers, a Postgres transaction among them,
        // for a little less than this. Ten seconds cut those off on every scale-down. Not longer
        // than 30: stops run on the loop that renews this node's lease, and a tick plus the grace
        // has to stay inside the 45-second lease or the node loses everything it runs.
        std::chrono::seconds stopGrace() {
            constexpr long kDefault = 20;
            constexpr long kMax = 30;
            return std::chrono::seconds{std::clamp(Core::Configuration::instance().getOr<long>("euclid.worker.stop-grace-seconds", kDefault), 1L, kMax)};
        }

        std::string textField(const boost::json::value &value, const std::string &key) {
            if (!value.is_object()) return {};
            const auto *field = value.as_object().if_contains(key);
            return field != nullptr && field->is_string() ? std::string(field->as_string()) : std::string{};
        }

        // Reads lines from one of an instance's pipes until the instance closes it, recording each
        // as the manager records its own instances' - see Core::Launch::EmitOutput. Closes fd. A
        // CRT descriptor on Windows too (Core::WindowsProcess wraps the pipe handle in one), so the
        // only difference is the name of the call.
        //
        // Each line also goes to Core::ApplicationLogTap under origin, which is what this node's
        // log stream (see Worker::LogStreamer) serves a viewer from.
        void drainOutput(const int fd, const bool fromStderr, const std::string channel, const std::string fields,
                         const Core::Launch::OutputOrigin origin) {
            std::string line;
            // The level of the line before, which a stack frame or "Caused by:" carries on.
            std::optional<boost::log::trivial::severity_level> previous;
            char buffer[4096];
#ifdef _WIN32
            int got;
            while ((got = _read(fd, buffer, sizeof(buffer))) > 0) {
#else
            ssize_t got;
            while ((got = read(fd, buffer, sizeof(buffer))) > 0 || (got < 0 && errno == EINTR)) {
#endif
                for (decltype(got) i = 0; i < got; ++i) {
                    if (buffer[i] == '\n') {
                        if (!line.empty() && line.back() == '\r') line.pop_back();
                        Core::Launch::EmitOutput(channel, line, fromStderr, fields, previous, origin);
                        line.clear();
                    } else {
                        line += buffer[i];
                    }
                }
            }
            if (!line.empty()) Core::Launch::EmitOutput(channel, line, fromStderr, fields, previous, origin);
#ifdef _WIN32
            _close(fd);
#else
            close(fd);
#endif
        }

        double fractionField(const boost::json::value &value, const std::string &key) {
            if (!value.is_object()) return 0.0;
            const auto *field = value.as_object().if_contains(key);
            if (field == nullptr) return 0.0;
            try {
                return field->to_number<double>();
            } catch (const std::exception &) {
                return 0.0;
            }
        }

        long numberField(const boost::json::value &value, const std::string &key) {
            if (!value.is_object()) return 0;
            const auto *field = value.as_object().if_contains(key);
            if (field == nullptr) return 0;
            try {
                return field->to_number<long>();
            } catch (const std::exception &) {
                return 0;
            }
        }

        // The machine's installed memory, and how much of it is in use, in MiB - what the node
        // pages show as "64 GB / 128 GB". The machine's, not the unit's MemoryMax= nor what is
        // offered to applications (the registration's memoryMb): this is the hardware. Each only
        // when it can be read; "used" comes from the same MemAvailable arithmetic as the
        // system-memory-usage-percent series, so the cache does not count, and macOS has none.
        void addMachineMemory(boost::json::object &body) {
            const auto totalMb = Core::SystemUtils::ReadSystemMemoryTotalMb();
            if (!totalMb.has_value() || *totalMb <= 0) return;
            body["memoryTotalMb"] = *totalMb;
            if (const auto percent = Core::SystemUtils::ReadSystemMemoryUsagePercent(); percent.has_value()) {
                body["memoryUsedMb"] = std::lround(static_cast<double>(*totalMb) * *percent / 100.0);
            }
        }

    }// namespace

    Core::Launch::Interpreter RuntimeLookup() {
        return [](const std::string &key, const std::string &fallback) {
            const auto &configuration = Core::Configuration::instance();
            const auto legacy = key == "java" ? configuration.getOr<std::string>("euclid.worker.java", fallback) : fallback;
            return configuration.getOr<std::string>("euclid.worker.runtimes." + key, legacy);
        };
    }

    void CheckRuntimes() {

        const auto lookup = RuntimeLookup();
        const auto unusable = Core::Launch::UnusableRuntimes(lookup);

        // A warning rather than a refusal to start: a node that can run two of the three runtimes
        // an installation uses is still worth having, and which ones it is asked for is not its
        // decision. What it can say is which of them would fail, before one is asked for.
        for (const auto &[runtime, command, reason]: unusable) {
            log_warning << "Runtime " << runtime << " resolves to '" << command << "', which " << reason
                        << " - an application with this runtime placed here will exit 127."
                        << " Set euclid.worker.runtimes." << runtime << " to this host's path for it";
        }

        // And of the ones that are there, which version each actually is - asked of the interpreter
        // rather than read off its path, since the path says what somebody meant to install. One
        // line per runtime at info, so "which Java does this node run java21 with" is answered by
        // the log of the node that runs it. Each is asked once even where several runtimes share an
        // interpreter (java and java21, typically).
        std::map<std::string, std::optional<std::string> > versions;
        for (const auto &[runtime, command]: Core::Launch::ConfiguredRuntimes(lookup)) {

            if (std::ranges::any_of(unusable, [&](const auto &entry) { return entry.runtime == runtime; })) continue;

            auto found = versions.find(command);
            if (found == versions.end()) {
                // Generous for a JVM starting cold on a small host, and still short enough that an
                // interpreter that hangs costs the start a few seconds rather than the start itself.
                found = versions.emplace(command, Core::Launch::RuntimeVersion(command, std::chrono::seconds(10))).first;
            }

            if (found->second.has_value()) {
                log_info << "Runtime " << runtime << ": " << *found->second << ", command: " << command;
            } else {
                // There, executable, and still not answering: the wrong architecture's build, a
                // broken install, a wrapper script that fails. Worth a warning, because it is what
                // an application with this runtime will run into too.
                log_warning << "Runtime " << runtime << " resolves to '" << command << "', which exists but did not answer"
                            << " '--version' - an application with this runtime placed here will likely fail to start";
            }
        }
    }

    WorkerClient::WorkerClient(Options options, CLI::Credentials::Entry credentials)
        : _options(std::move(options)), _credentials(std::move(credentials)),
          _client(_options.endpoint, _credentials, _options.caCertPath) {

        // A cgroup per instance - docs/resource-limits.md. Here rather than at the first start
        // because setting the tree up moves this process into a leaf of its own, and that is
        // better done once, before any instance exists, than in the middle of starting one.
        //
        // Never a reason not to start: without Delegate= on the unit, run by hand, on cgroup v1
        // or off Linux, instances run exactly as they did before, and this says why once.
        if (Core::Configuration::instance().getOr<bool>("euclid.worker.cgroups-active", true)) {
            _cgroups = Core::Cgroup::Tree::Setup();
            if (_cgroups.Enabled()) {
                log_info << "Application instances get a cgroup each, under " << _cgroups.Root()->string() << "/applications";
                // Whatever a previous run of this worker left: systemd kills a stopped unit's
                // processes, but an instance group it had no time to remove stays.
                _cgroups.Sweep([](const std::string &) { return false; });
            } else {
#ifdef __linux__
                log_warning << "Application instances run without cgroups of their own: " << _cgroups.Reason();
#else
                log_info << "Application instances run without cgroups of their own: " << _cgroups.Reason();
#endif
            }
        } else {
            log_info << "Application cgroups switched off (euclid.worker.cgroups-active)";
        }
    }

    std::filesystem::path WorkerClient::applicationDir(const std::string &runtimeName) const {
        return std::filesystem::path(_options.dataDir) / "applications" / runtimeName;
    }

    CLI::HttpResponse WorkerClient::post(const std::string &target, const std::string &action,
                                         const boost::json::value &body) const {
        try {
            return _client.Post(target, action, body);
        } catch (const std::exception &e) {
            log_warning << "Could not reach the master, action: " << action << ", error: " << e.what();
            return CLI::HttpResponse{.statusCode = 0, .body = {}};
        }
    }

    Core::Artifact::Call WorkerClient::artifactTransport() const {

        return [this](const std::string &action,
                      const std::vector<std::pair<std::string, std::string> > &headers,
                      const std::string &body) -> Core::ModuleClient::ModuleResponse {
            // Two shapes, because two of ESM's four object actions answer with bytes rather than
            // JSON - get-object and download-part - and the client has a separate call for each.
            // Which is which is ESM's contract, not something to infer from what came back.
            try {
            if (action == "get-object" || action == "download-part") {
                const auto response = _client.PostForBinary("esm", action, headers);

                // `data` on success and `errorBody` on failure - a successful response's body is
                // the object's bytes and there is nothing to parse it into. Carried across so that
                // ModuleResponse::describe() still has the module's own explanation to print,
                // which is the whole reason a refused call is diagnosable.
                return {.status = response.statusCode,
                        .body = response.statusCode / 100 == 2 ? response.data
                                                               : boost::json::serialize(response.errorBody)};
            }

            const auto response = _client.Post("esm", action, boost::json::parse(body.empty() ? "{}" : body), headers);
            return {.status = response.statusCode, .body = boost::json::serialize(response.body)};

            } catch (const std::exception &e) {
                // Status 0 - never got that far - which Core::Artifact reports as a failed fetch.
                // A slot that cannot be fetched does not start; it is not a reason for the worker
                // to die and orphan everything else it is running.
                log_warning << "Could not reach ESM, action: " << action << ", error: " << e.what();
                return {};
            }
        };
    }

    std::optional<std::chrono::seconds> WorkerClient::Register(const bool starting) {

        boost::json::object labels;
        for (const auto &[key, value]: _options.labels) labels[key] = value;

        // Found out again on every registration rather than once at start-up: a worker that
        // re-registers after losing the master may well have lost it because its address changed.
        auto address = _options.address;
        if (address.empty()) {
            if (const auto parsed = boost::urls::parse_uri(_options.endpoint); parsed) {
                const auto port = parsed->has_port() ? std::string(parsed->port()) : (parsed->scheme() == "http" ? "80" : "443");
                address = Core::SystemUtils::GetOutboundAddress(std::string(parsed->host_address()), port).value_or("");
            }
            if (address.empty()) log_warning << "Could not determine this node's address, endpoint: " << _options.endpoint;
        }

        // What this node offers applications: the host's memory, or the worker unit's MemoryMax=
        // when that is lower - the applications live inside it - less what this host keeps for
        // everything else (euclid.worker.memory-reserve-mb). The node knows that better than the
        // master: the local node shares its host with MongoDB and every euclid module. 0 when
        // nothing can be read, which the master's admission takes as "unknown" rather than as a
        // node with no room; a reserve that leaves nothing reports 1, which is "no room".
        long memoryMb = Core::SystemUtils::ReadSystemMemoryTotalMb().value_or(0);
        if (const auto &root = _cgroups.Root(); root.has_value()) {
            if (const auto usage = Core::Cgroup::ReadUsage(*root); usage.has_value() && usage->memoryMaxBytes > 0) {
                const auto unitMb = static_cast<long>(usage->memoryMaxBytes / (1024 * 1024));
                memoryMb = memoryMb > 0 ? std::min(memoryMb, unitMb) : unitMb;
            }
        }
        if (memoryMb > 0) {
            const auto reserveMb = Core::Configuration::instance().getOr<long>("euclid.worker.memory-reserve-mb", 1024);
            memoryMb = std::max(1L, memoryMb - std::max(0L, reserveMb));
        }

        boost::json::object body{
                {"node", _options.nodeName},
                {"address", address},
                {"labels", labels},
                {"cpuCount", static_cast<long>(std::max(1U, std::thread::hardware_concurrency()))},
                {"memoryMb", memoryMb},
                {"version", APP_VERSION},
                {"os", Core::SystemUtils::GetOperatingSystem()},
                {"arch", Core::SystemUtils::GetArchitecture()},
        };
        addMachineMemory(body);
        if (starting) body["starting"] = true;

        const auto response = post("eap", "register-node", body);
        if (response.statusCode / 100 != 2) {
            log_error << "Could not register this node, node: " << _options.nodeName
                      << ", status: " << response.statusCode << ", body: " << boost::json::serialize(response.body);
            return std::nullopt;
        }

        _address = address;

        const auto lease = numberField(response.body, "leaseSeconds");
        log_info << "Node registered, node: " << _options.nodeName << ", address: " << address << ", lease: " << lease << "s";
        return std::chrono::seconds{lease > 0 ? lease : 45};
    }

    bool WorkerClient::Renew(std::vector<Reconciler::Assignment> &assigned,
                             std::chrono::system_clock::time_point &leaseExpiresAt) {

        // The machine's CPU times, read once: the host's percentage, the Windows load estimate
        // below and each instance's percentage are all deltas against them, and they only add up
        // if they cover the same interval.
        //
        // A percentage needs two readings, so the first renewal after a start only primes it.
        // Kept on this object rather than in a file-local: two workers in one process would
        // otherwise corrupt each other's baseline, which is why ReadCpuTimes() is stateless.
        const auto cpuTimes = Core::SystemUtils::ReadCpuTimes();
        std::optional<double> cpuUsage;
        if (cpuTimes.has_value()) {
            if (_previousCpuTimes.has_value()) cpuUsage = Core::SystemUtils::CpuUsagePercent(*_previousCpuTimes, *cpuTimes);
            _previousCpuTimes = cpuTimes;
        }

        // This machine's own one-minute load average, which only this machine can read. Sent with
        // the renewal because placement reads it - to break a tie, and to decide which node gives a
        // slot back when a pool shrinks - and because the renewal is already the one call this
        // worker makes every tick.
        const auto load = Core::SystemUtils::ReadLoadAverage();
        // Assigned rather than chosen by ?:, which has GCC's optimiser report the fields as maybe
        // uninitialized (-Wmaybe-uninitialized) though they are only read behind has_value().
        std::optional<Core::SystemUtils::ProcessorQueue> queue;
        if (!load.has_value()) queue = Core::SystemUtils::ReadProcessorQueueLength();

        boost::json::object body{{"node", _options.nodeName}};

        if (load.has_value()) {
            body["loadAverage"] = load->oneMinute;
        } else if (queue.has_value()) {
            // Windows keeps no load average, and sending zero made a Windows node look idle to
            // placement however busy it was - so it attracted work and was never the one asked to
            // give any back. Estimated instead, the way the kernel would have computed it, from
            // the figures Windows does keep - see InstantaneousLoad() and DampedLoad().
            //
            // Marked as estimated so the master uses it for placement and does not record it as a
            // load-average series: what Windows measures is the queue, and that is what the
            // monitoring series for a Windows host is.
            const auto now = std::chrono::steady_clock::now();
            const auto sample = Core::SystemUtils::InstantaneousLoad(queue->queueLength, cpuUsage.value_or(0.0), queue->cpuCount);
            _estimatedLoad = Core::SystemUtils::DampedLoad(_estimatedLoad, sample, now - _estimatedLoadAt);
            _estimatedLoadAt = now;
            body["loadAverage"] = *_estimatedLoad;
            body["loadEstimated"] = true;
        } else {
            // Nothing to read at all - macOS. Zero reads as idle at the far end, which is
            // optimistic; there is nothing better to say.
            body["loadAverage"] = 0.0;
        }

        // Installed and used memory, for the node record. Outside the monitoring switch below for
        // the reason the load average is: it is what the node pages show, not a monitoring series,
        // and the local node - whose host figures are switched off - is a node like any other there.
        addMachineMemory(body);

        // And this machine's own health, for the same reason and by the same route: the monitoring
        // module reads the host it runs on, which on every host but the manager's is nobody. Sent
        // with the renewal rather than pushed to EMO directly because emo:push-metrics is
        // unauthenticated by design - a module-to-module call over a Unix socket - and because the
        // master labels these with the node it authenticated, so a worker can report its own
        // figures and never claim to be another host.
        //
        // Switched off where something else already watches this machine, and on the local node,
        // which shares a host with the monitoring module that measures it directly. Deliberately
        // separate from the one-minute figure above: that one is placement's third tie-break, not
        // monitoring, and a node that stopped sending it would read as idle and attract work.
        //
        // Present only when there is something to read, so the master can tell "idle" from "this
        // platform has no reading" rather than recording a flat zero for a macOS worker.
        if (Core::Configuration::instance().getOr<bool>("euclid.worker.monitoring-active", true)) {

            if (load.has_value()) {
                body["loadAverage5m"] = load->fiveMinutes;
                body["loadAverage15m"] = load->fifteenMinutes;
                if (load->cpuCount > 0) body["cpuCount"] = load->cpuCount;
            }

            // Windows' own figure, recorded as the monitoring module records it for a Windows
            // host it runs on - see EmoServer's processor-queue series.
            if (queue.has_value()) {
                body["processorQueueLength"] = queue->queueLength;
                if (queue->cpuCount > 0) body["cpuCount"] = queue->cpuCount;
            }

            if (cpuUsage.has_value()) body["cpuUsage"] = *cpuUsage;

            if (const auto memory = Core::SystemUtils::ReadSystemMemoryUsagePercent(); memory.has_value()) {
                body["memoryUsage"] = *memory;
            }
        }

        // What each application instance here costs, by pid. A switch of its own, and on by default
        // even on the local node, whose host figures are switched off above: the monitoring module
        // measures that host, but nothing measures the applications on it except the worker that
        // started them.
        if (Core::Configuration::instance().getOr<bool>("euclid.worker.application-monitoring-active", true)) {
            if (auto usage = instanceUsage(cpuTimes); !usage.empty()) body["instanceUsage"] = std::move(usage);

            // And the whole of this worker's cgroup - every instance, and the worker - which is
            // the figure the OOM killer and any MemoryMax= on the unit go by. Readable without
            // Delegate=, so sent whether or not instances have groups of their own.
            if (const auto &root = _cgroups.Root(); root.has_value()) {
                if (const auto total = Core::Cgroup::ReadUsage(*root); total.has_value()) {
                    if (total->memoryBytes >= 0) body["cgroupMemoryMb"] = static_cast<double>(total->memoryBytes) / (1024.0 * 1024.0);
                    if (total->memoryPeakBytes >= 0) body["cgroupMemoryPeakMb"] = static_cast<double>(total->memoryPeakBytes) / (1024.0 * 1024.0);
                    if (total->memoryMaxBytes >= 0) body["cgroupMemoryMaxMb"] = static_cast<double>(total->memoryMaxBytes) / (1024.0 * 1024.0);
                    if (total->oomKills >= 0) body["cgroupOomKills"] = total->oomKills;
                }
            }
        }

        const auto response = post("eap", "renew-node", body);

        if (response.statusCode == 404) {
            // The master does not know this node. Worth distinguishing from a failure to reach it:
            // the answer is to register again, not to wait out the lease.
            log_warning << "This node is not registered with the master; registering again";
            std::ignore = Register();
            return false;
        }
        if (response.statusCode / 100 != 2) {
            // Not a reason to stop anything - that is what the lease is for. Logged at warning
            // because a worker that cannot renew is on a clock.
            log_warning << "Renewal failed, node: " << _options.nodeName << ", status: " << response.statusCode;
            return false;
        }

        assigned.clear();
        if (const auto *instances = response.body.is_object() ? response.body.as_object().if_contains("instances") : nullptr;
            instances != nullptr && instances->is_array()) {

            for (const auto &entry: instances->as_array()) {
                Reconciler::Assignment assignment;
                assignment.instanceId = textField(entry, "instanceId");
                assignment.runtimeName = textField(entry, "runtimeName");
                assignment.applicationId = textField(entry, "applicationId");
                assignment.revision = textField(entry, "revision");
                assignment.bucketErn = textField(entry, "bucketErn");
                assignment.artifactKey = textField(entry, "artifactKey");
                assignment.artifactSize = numberField(entry, "artifactSize");
                assignment.md5Sum = textField(entry, "md5Sum");
                assignment.runtime = textField(entry, "runtime");
                assignment.type = textField(entry, "type");
                assignment.command = textField(entry, "command");
                assignment.accountId = textField(entry, "accountId");
                assignment.nameSpace = textField(entry, "nameSpace");
                assignment.logLevel = textField(entry, "logLevel");
                assignment.memoryLimitMb = numberField(entry, "memoryLimitMb");
                assignment.cpuLimit = fractionField(entry, "cpuLimit");

                if (const auto *arguments = entry.is_object() ? entry.as_object().if_contains("arguments") : nullptr;
                    arguments != nullptr && arguments->is_array()) {
                    for (const auto &argument: arguments->as_array()) {
                        if (argument.is_string()) assignment.arguments.emplace_back(argument.as_string());
                    }
                }
                if (const auto *environment = entry.is_object() ? entry.as_object().if_contains("environment") : nullptr;
                    environment != nullptr && environment->is_object()) {
                    for (const auto &[name, value]: environment->as_object()) {
                        if (value.is_string()) assignment.environment[std::string(name)] = std::string(value.as_string());
                    }
                }
                // A JOB slot that has finished and is not running here: held, not started again.
                // On a running worker _completed has it already; this is for a worker that has
                // just started - or restarted between the job's end and the manager taking its
                // slot away - and would otherwise run a finished job a second time.
                if (!assignment.instanceId.empty() && Core::Launch::IsJob(assignment.type) && textField(entry, "state") == "COMPLETED"
                    && !_instances.contains(assignment.instanceId) && _completed.insert(assignment.instanceId).second) {
                    log_info << "Job " << assignment.instanceId << " of " << assignment.applicationId
                             << " has already completed; not running it again";
                }
                if (!assignment.instanceId.empty()) assigned.push_back(std::move(assignment));
            }
        }

        if (const auto expiry = textField(response.body, "leaseExpiresAt"); !expiry.empty()) {
            leaseExpiresAt = Core::DateTimeUtils::FromISO8601(expiry);
        }

        applyLogLevels(assigned);

        // A crash is only remembered for as long as the slot is ours: one re-placed elsewhere, or
        // removed, starts from nothing if it ever comes back.
        std::erase_if(_crashes, [&assigned](const auto &entry) {
            return std::ranges::none_of(assigned, [&entry](const Reconciler::Assignment &a) { return a.instanceId == entry.first; });
        });

        // A finished job is held until the master takes its slot away - see _completed.
        std::erase_if(_completed, [&assigned](const auto &instanceId) {
            return std::ranges::none_of(assigned, [&instanceId](const Reconciler::Assignment &a) { return a.instanceId == instanceId; });
        });

        // A slot given up on after repeated OOM kills is tried again once the master says
        // something that could change the outcome: a new revision, or a different limit.
        std::erase_if(_crashes, [&assigned](const auto &entry) {
            if (!entry.second.givenUp) return false;
            const auto found = std::ranges::find_if(assigned, [&entry](const Reconciler::Assignment &a) { return a.instanceId == entry.first; });
            if (found == assigned.end() || !Reconciler::OomHoldReleased(entry.second.heldRevision, entry.second.heldMemoryLimitMb, *found)) return false;
            log_info << "Instance " << entry.first << " was given up on after OOM kills; its "
                     << (found->revision != entry.second.heldRevision ? "revision" : "memory limit") << " changed, so it is tried again";
            return true;
        });

        // A port goes back once its slot is neither assigned here nor still running - the stop
        // that follows an unassignment is what frees it, not the renewal that announced it.
        std::erase_if(_ports, [this, &assigned](const auto &entry) {
            return !_instances.contains(entry.first)
                   && std::ranges::none_of(assigned, [&entry](const Reconciler::Assignment &a) { return a.instanceId == entry.first; });
        });

        log_debug << "Renewed, node: " << _options.nodeName << ", assigned: " << assigned.size();
        return true;
    }

    boost::json::array WorkerClient::instanceUsage(const std::optional<Core::SystemUtils::CpuTimes> &systemTimes) {

        // Every instance's process group in one pass over /proc - see ReadProcessGroupUsage(). On
        // Windows each process is read through its own handle instead, which is all there is to
        // read there; elsewhere both come back empty and nothing is sent.
#ifdef _WIN32
        std::map<int, Core::SystemUtils::ProcessUsage> usageByPid;
        for (const auto &instance: _instances | std::views::values) {
            if (const auto usage = Core::SystemUtils::ReadProcessUsage(instance.processHandle); usage.has_value()) {
                usageByPid[instance.pid] = *usage;
            }
        }
#else
        std::vector<int> groups;
        for (const auto &instance: _instances | std::views::values) {
            if (instance.pid > 0) groups.push_back(instance.pid);
        }
        const auto usageByPid = Core::SystemUtils::ReadProcessGroupUsage(groups);
#endif

        boost::json::array reported;
        // This reading's cpu.stat period counters, kept with the CPU baseline below.
        std::map<std::string, std::pair<long long, long long> > throttleCounters;
        for (auto &[instanceId, instance]: _instances) {
            const auto found = usageByPid.find(instance.pid);
            if (found == usageByPid.end()) continue;
            const auto &usage = found->second;

            boost::json::object entry{{"instanceId", instanceId},
                                      {"pid", instance.pid},
                                      {"memoryRealMb", usage.realMb},
                                      {"memoryVirtualMb", usage.virtualMb},
                                      {"memoryPercent", usage.percentOfTotal}};

            // Descriptors held, for sizing euclid.worker.max-open-files from rather than guessing.
            if (const auto openFiles = Core::Launch::CountOpenFiles(instance.pid); openFiles.has_value()) entry["openFiles"] = *openFiles;

            // The instance's cgroup, which sees what a pid cannot: page cache charged to it, the
            // most it has ever held, and whether the OOM killer has been in. An empty group with
            // a live process means the child never joined it - said once, and then not read.
            if (!instance.cgroup.empty()) {
                if (const auto group = Core::Cgroup::ReadUsage(instance.cgroup); group.has_value() && group->populated) {
                    if (group->memoryBytes >= 0) entry["cgroupMemoryMb"] = static_cast<double>(group->memoryBytes) / (1024.0 * 1024.0);
                    if (group->memoryPeakBytes >= 0) entry["cgroupMemoryPeakMb"] = static_cast<double>(group->memoryPeakBytes) / (1024.0 * 1024.0);
                    if (group->oomKills >= 0) entry["oomKills"] = group->oomKills;
                    if (group->memoryMaxBytes >= 0) entry["cgroupMemoryMaxMb"] = static_cast<double>(group->memoryMaxBytes) / (1024.0 * 1024.0);
                    if (group->tasks >= 0) entry["tasks"] = group->tasks;
                    if (group->tasksLimitHits >= 0) entry["tasksLimitHits"] = group->tasksLimitHits;
                    if (group->cpuLimit > 0.0) {
                        entry["cgroupCpuLimit"] = group->cpuLimit;
                        // Only under a limit: without one nothing is ever throttled, and a series of
                        // zeros for every unlimited instance says nothing.
                        if (const auto previous = _previousInstanceCpu.find(instanceId);
                            previous != _previousInstanceCpu.end() && previous->second.pid == instance.pid) {
                            if (const auto throttled = Core::Cgroup::ThrottledPercent(previous->second.cpuPeriods, previous->second.cpuThrottledPeriods,
                                                                                      group->cpuPeriods, group->cpuThrottledPeriods);
                                throttled.has_value()) {
                                entry["cpuThrottledPercent"] = *throttled;
                            }
                        }
                        throttleCounters[instanceId] = {group->cpuPeriods, group->cpuThrottledPeriods};
                    }
                } else {
                    log_warning << "Instance " << instanceId << ", pid " << instance.pid << ", is not in its cgroup "
                                << instance.cgroup.string() << "; nothing is read from it";
                    std::ignore = Core::Cgroup::Tree::RemoveInstance(instance.cgroup);
                    instance.cgroup.clear();
                }
            }

            // A percentage only against a previous reading of the same process: a restarted slot
            // keeps its instance id and starts its counters again from zero, so its first tick
            // only primes, as the very first tick after a start does.
            if (systemTimes.has_value()) {
                if (const auto previous = _previousInstanceCpu.find(instanceId);
                    previous != _previousInstanceCpu.end() && previous->second.pid == instance.pid) {
                    if (const auto percent = Core::SystemUtils::ProcessCpuUsagePercent(
                                previous->second.processTime, usage.cpuTime, previous->second.systemTimes, *systemTimes);
                        percent.has_value()) {
                        entry["cpuUsage"] = *percent;
                    }
                }
                const auto counters = throttleCounters.find(instanceId);
                _previousInstanceCpu[instanceId] = InstanceCpu{.pid = instance.pid, .processTime = usage.cpuTime, .systemTimes = *systemTimes,
                                                               .cpuPeriods = counters != throttleCounters.end() ? counters->second.first : -1,
                                                               .cpuThrottledPeriods = counters != throttleCounters.end() ? counters->second.second : -1};
            }
            reported.push_back(std::move(entry));
        }

        // Baselines of instances no longer here go with them, so the map is only ever as large as
        // what this worker runs.
        std::erase_if(_previousInstanceCpu, [this](const auto &entry) { return !_instances.contains(entry.first); });
        return reported;
    }

    std::optional<std::chrono::system_clock::time_point>
    WorkerClient::writeCredentials(const Reconciler::Assignment &assignment) const {

        // Asked for, never minted. A worker holding the signing secret could mint this itself for
        // any principal in the installation; main() refuses to start if it finds that secret in
        // the configuration. docs/worker-nodes.md §3.2.
        const auto issuedAt = std::chrono::system_clock::now();

        const auto response = post("eap", "issue-instance-credentials",
                                   boost::json::value{{"node", _options.nodeName},
                                                              {"instanceId", assignment.instanceId},
                                                              {"runtimeName", assignment.runtimeName}});
        if (response.statusCode / 100 != 2) {
            log_error << "Could not get credentials for instance " << assignment.instanceId
                      << ", status: " << response.statusCode << ", body: " << boost::json::serialize(response.body);
            return std::nullopt;
        }

        // The endpoint in the blob is the gateway as the master reaches it - "localhost", most
        // likely - which from here is this machine. Replaced with the one this worker reaches it
        // on, which is the one an application on this host can.
        auto credentials = response.body;
        if (credentials.is_object()) credentials.as_object()["endpoint"] = _options.endpoint;

        // The same file, the same name and the same mode as the manager writes for its own
        // applications - one function writes both.
        if (!Core::Launch::WriteCredentials(applicationDir(assignment.runtimeName) / Core::Launch::CredentialsFileName, credentials)) {
            return std::nullopt;
        }

        // Halfway through their life, which is the rule the manager follows too. Derived from the
        // blob's own expiry rather than a configured TTL: the TTL is the master's setting, and a
        // copy of it here would only be a second place for the two to disagree.
        //
        // A blob with no readable expiry falls back to asking again on the next tick. Noisy, and
        // the alternative is an instance whose token quietly expires - which looks like the
        // application being broken rather than its credentials being stale.
        const auto expiresAt = Core::Launch::CredentialsExpiry(response.body);
        if (!expiresAt.has_value()) {
            log_warning << "Credentials for instance " << assignment.instanceId << " carry no readable expiry; will ask again next tick";
            return issuedAt;
        }
        if (*expiresAt <= issuedAt) {
            log_warning << "Credentials for instance " << assignment.instanceId << " are already expired";
        }
        return Core::Launch::RefreshAt(*expiresAt, issuedAt);
    }

    void WorkerClient::RefreshCredentials() {

        const auto now = std::chrono::system_clock::now();

        for (auto &[instanceId, instance]: _instances) {

            if (instance.credentialsRefreshAt.time_since_epoch().count() != 0 && now < instance.credentialsRefreshAt) {
                continue;
            }

            if (const auto next = writeCredentials(instance.assignment); next.has_value()) {
                instance.credentialsRefreshAt = *next;
                log_debug << "Credentials refreshed for instance " << instanceId;
            } else {
                // Not fatal and not a reason to stop the instance: it is still holding a token
                // with at least half its life left, which is the whole point of refreshing at the
                // half-way mark rather than at the end. Tried again on the next tick.
                log_warning << "Could not refresh credentials for instance " << instanceId << "; will try again";
            }
        }
    }

    bool WorkerClient::start(const Reconciler::Assignment &assignment) {

        const auto directory = applicationDir(assignment.runtimeName);
        std::error_code ec;
        std::filesystem::create_directories(directory, ec);

        const auto target = directory / std::filesystem::path(assignment.artifactKey).filename();

        // Fetched only when the copy on disk is not the object byte for byte, which is the reason
        // a restart is cheap and a redeploy is not missed. The manager's rule, against the md5 and
        // size the master sends from ESM's row - see Core::Launch::ArtifactIsCurrent.
        if (!Core::Launch::ArtifactIsCurrent(target, assignment.md5Sum, assignment.artifactSize)) {
            const Core::Artifact::Request fetch{.bucketErn = assignment.bucketErn,
                                                .key = assignment.artifactKey,
                                                .size = assignment.artifactSize,
                                                .accountId = _credentials.accountId,
                                                .nameSpace = _credentials.nameSpace,
                                                .region = _credentials.region};

            if (!Core::Artifact::Download(fetch, target, artifactTransport())) {
                log_error << "Could not fetch the artifact for instance " << assignment.instanceId;
                return false;
            }
        }

        Core::Launch::PrepareArtifact(target, assignment.runtime, assignment.command);

        const auto credentialsRefreshAt = writeCredentials(assignment);
        if (!credentialsRefreshAt.has_value()) return false;

        // Everything about the process is decided here, the same on both platforms; only starting
        // it differs, below.
        //
        // Built before any fork: the child should do nothing but exec, and reading the
        // configuration takes a lock the parent may have been holding when it forked. Absolute,
        // because the child starts in the application's directory, and a worker started with a
        // relative --data-dir would otherwise exec a path that no longer leads anywhere.
        //
        // Where this node keeps each interpreter is RuntimeLookup()'s to answer - the same answer
        // CheckRuntimes() reported on at startup.
        const auto &configuration = Core::Configuration::instance();

        // The instance's cgroup and its memory limit, before the command line: whether the limit
        // really holds decides whether a JVM is told to size its heap from it - see below.
        // cgroup.procs is opened here so the child has one write to make and nothing to look up;
        // close-on-exec, so the application never holds it.
        std::filesystem::path cgroup;
        int cgroupProcs = -1;
        long enforcedMemoryLimitMb = 0;
        if (const auto group = _cgroups.CreateInstance(assignment.runtimeName, assignment.instanceId); group.has_value()) {
            cgroupProcs = Core::Cgroup::OpenProcs(*group);
            if (cgroupProcs >= 0) {
                cgroup = *group;
            } else {
                log_warning << "Could not open the cgroup of instance " << assignment.instanceId << " (" << group->string()
                            << "): " << strerror(errno) << "; it runs without one";
                Core::Cgroup::Tree::RemoveInstance(*group);
            }
        }
        // Every return between here and the fork gives the group back.
        const auto dropCgroup = [&cgroup, &cgroupProcs] {
#ifndef _WIN32
            if (cgroupProcs >= 0) close(cgroupProcs);
#endif
            cgroupProcs = -1;
            if (!cgroup.empty()) Core::Cgroup::Tree::RemoveInstance(cgroup);
            cgroup.clear();
        };

        // The memory limit, on the group before the process joins it, so nothing it allocates is
        // ever outside it. Not enforced is said, every start, rather than run past quietly: a
        // limit an operator set and believes in is worse than none when it is not there.
        if (assignment.memoryLimitMb > 0) {
            if (cgroup.empty()) {
                log_warning << "Instance " << assignment.instanceId << " of " << assignment.applicationId << " has a memory limit of "
                            << assignment.memoryLimitMb << " MiB that this node cannot enforce: "
                            << (_cgroups.Enabled() ? "its cgroup could not be made" : _cgroups.Reason()) << "; it runs unlimited";
            } else {
                const auto highPercent = static_cast<int>(configuration.getOr<long>("euclid.worker.memory-high-percent", 90));
                if (const auto error = Core::Cgroup::ApplyMemoryLimit(cgroup, assignment.memoryLimitMb * 1024LL * 1024LL, highPercent)) {
                    log_warning << "Could not set the memory limit of instance " << assignment.instanceId << " to "
                                << assignment.memoryLimitMb << " MiB (" << *error << "); it runs unlimited";
                } else {
                    enforcedMemoryLimitMb = assignment.memoryLimitMb;
                    log_debug << "Memory limit of instance " << assignment.instanceId << ": " << assignment.memoryLimitMb << " MiB";
                }
            }
        }

        // The CPU limit, the same way and for the same reason - though over it an instance is only
        // throttled, so a failure here costs speed, not a process.
        if (assignment.cpuLimit > 0.0) {
            if (cgroup.empty()) {
                log_warning << "Instance " << assignment.instanceId << " of " << assignment.applicationId << " has a CPU limit of "
                            << assignment.cpuLimit << " cores that this node cannot enforce: "
                            << (_cgroups.Enabled() ? "its cgroup could not be made" : _cgroups.Reason()) << "; it runs unlimited";
            } else if (const auto error = Core::Cgroup::ApplyCpuLimit(cgroup, assignment.cpuLimit)) {
                log_warning << "Could not set the CPU limit of instance " << assignment.instanceId << " to "
                            << assignment.cpuLimit << " cores (" << *error << "); it runs unlimited";
            } else {
                log_debug << "CPU limit of instance " << assignment.instanceId << ": " << assignment.cpuLimit << " cores";
            }
        }

        // A ceiling on tasks - processes and threads - for every instance alike: a thread leak
        // ends as one instance refused new threads rather than a node that cannot fork. The
        // cgroup's pids.max rather than RLIMIT_NPROC, which counts every process of the user,
        // and every instance here is the same user. docs/resource-limits.md step 7.
        if (const auto maxTasks = configuration.getOr<long>("euclid.worker.max-tasks", 8192); maxTasks > 0 && !cgroup.empty()) {
            if (const auto error = Core::Cgroup::ApplyTaskLimit(cgroup, maxTasks)) {
                log_warning << "Could not set the task limit of instance " << assignment.instanceId << " (" << *error << ")";
            }
        }

        // A JVM under a limit sizes its heap from it, but to a quarter by default - a 2 GiB limit
        // would be a 512 MiB heap. Given a share worth having instead, unless the deployment
        // sizes the heap itself, and only when the limit really holds: without one, the JVM reads
        // the whole host. Said at info, every time, because a flag nobody asked for that changes a
        // process's memory is the kind of help that otherwise costs somebody an afternoon.
        // docs/resource-limits.md §6.
        std::vector<std::string> interpreterOptions;
        if (const auto heap = Core::Launch::JavaHeapOption(assignment.runtime, assignment.command, assignment.environment,
                                                           enforcedMemoryLimitMb, configuration.getOr<long>("euclid.worker.java-max-ram-percent", 75));
            heap.has_value()) {
            interpreterOptions.push_back(*heap);
            log_info << "Instance " << assignment.instanceId << " of " << assignment.applicationId << ": started with " << *heap
                     << " under its memory limit of " << enforcedMemoryLimitMb << " MiB (euclid.worker.java-max-ram-percent)";
        } else if (enforcedMemoryLimitMb > 0 && Core::Launch::IsJavaRuntime(assignment.runtime) && assignment.command.empty()) {
            log_debug << "Instance " << assignment.instanceId << ": the deployment sizes the JVM heap itself, so no heap option is added";
        }

        const auto artifactPath = std::filesystem::absolute(target, ec);
        const auto commandLine = Core::Launch::CommandLine(
                assignment.runtime, assignment.command, (ec ? target : artifactPath).string(), assignment.arguments,
                RuntimeLookup(), interpreterOptions);
        const auto workingDir = directory.string();
        // Absolute for the same reason: the application reads it after the chdir.
        const auto credentialsPath = std::filesystem::absolute(directory / Core::Launch::CredentialsFileName, ec).string();

        // The environment: the definition's half as the master sent it, then this host's half -
        // the gateway as this worker reaches it, the certificate this worker was told to trust for
        // it, and the credentials file - exactly as the manager assembles it for its own.
        auto environment = assignment.environment;
        std::string caCertPath;
        if (!_options.caCertPath.empty() && std::filesystem::exists(_options.caCertPath, ec)) {
            caCertPath = std::filesystem::absolute(_options.caCertPath, ec).string();
        }
        Core::Launch::AddHostEnvironment(environment, _options.endpoint, caCertPath, credentialsPath);
        environment["EUCLID_INSTANCE_ID"] = assignment.instanceId;

        // A port of its own for the instance's HTTP listener, from the range this node set aside,
        // under the name the manager uses for its own instances. None configured, none given - as
        // on the manager - and then the gateway has nothing to route to here.
        const auto httpPort = Core::Launch::PickHttpPort(_ports, assignment.instanceId,
                                                         configuration.getOr<long>("euclid.worker.http-port-min", 0),
                                                         configuration.getOr<long>("euclid.worker.http-port-max", 0));
        if (httpPort > 0) {
            _ports[assignment.instanceId] = httpPort;
            environment["EUCLID_HTTP_PORT"] = std::to_string(httpPort);
        } else if (configuration.getOr<long>("euclid.worker.http-port-min", 0) > 0) {
            log_warning << "No free HTTP port for instance " << assignment.instanceId << " in euclid.worker.http-port-min/max";
        }

        const auto channel = Core::Launch::OutputChannel(assignment.runtimeName);
        const auto fields = Core::Launch::OutputFields(assignment.runtimeName, assignment.nameSpace, assignment.accountId);
        const Core::Launch::OutputOrigin origin{.runtimeName = assignment.runtimeName, .instanceId = assignment.instanceId};

        Instance instance{.assignment = assignment, .httpPort = httpPort,
                          .executable = commandLine.front(), .credentialsRefreshAt = *credentialsRefreshAt};

#ifdef _WIN32
        // The manager's own Windows spawn - see Core::WindowsProcess: the two pipe ends and nothing
        // else inherited, started suspended into a job that dies with this worker, a stop event
        // named in EUCLID_STOP_EVENT, and this environment layered over the worker's. The job is
        // what makes a killed worker safe: its instances go with it, rather than running on while
        // the master re-places the same slots elsewhere once the lease runs out.
        const auto spawned = Core::WindowsProcess::Spawn(assignment.runtimeName, commandLine, environment, workingDir);
        if (!spawned.has_value()) {
            dropCgroup();
            return false;
        }

        instance.pid = static_cast<int>(spawned->pid);
        instance.processHandle = spawned->process;
        instance.stopEvent = spawned->stopEvent;
        std::thread(drainOutput, spawned->stdoutFd, false, channel, fields, origin).detach();
        std::thread(drainOutput, spawned->stderrFd, true, channel, fields, origin).detach();
#else
        // Inherited, then overridden, as the manager's spawn does - but assembled here, before the
        // fork, so the child has nothing to allocate: setenv() in a child of a multi-threaded
        // process can deadlock on a lock some other thread held at the moment of the fork.
        std::vector<std::string> environmentStrings;
        for (char **entry = environ; entry != nullptr && *entry != nullptr; ++entry) {
            const std::string_view pair(*entry);
            if (!environment.contains(std::string(pair.substr(0, pair.find('='))))) environmentStrings.emplace_back(pair);
        }
        for (const auto &[name, value]: environment) environmentStrings.push_back(name + "=" + value);

        std::vector<char *> envp;
        for (auto &pair: environmentStrings) envp.push_back(pair.data());
        envp.push_back(nullptr);

        std::vector<char *> argv;
        for (const auto &argument: commandLine) argv.push_back(const_cast<char *>(argument.c_str()));
        argv.push_back(nullptr);

        // The instance's stdout and stderr, captured and re-emitted on the application's channel as
        // the manager does for its own - rather than inherited, which wrote them raw into the
        // worker's own output, on no channel, unsanitised, at no severity, and under a Windows
        // service nowhere at all. Close-on-exec on every end, so no later child inherits a pipe
        // and holds it open past this instance's exit; dup2() clears it on the two the child keeps.
        int outPipe[2] = {-1, -1};
        int errPipe[2] = {-1, -1};
        if (pipe(outPipe) != 0 || pipe(errPipe) != 0) {
            log_error << "Could not create output pipes for instance " << assignment.instanceId << ": " << strerror(errno);
            for (const int fd: {outPipe[0], outPipe[1], errPipe[0], errPipe[1]}) {
                if (fd >= 0) close(fd);
            }
            dropCgroup();
            return false;
        }
        for (const int fd: {outPipe[0], outPipe[1], errPipe[0], errPipe[1]}) fcntl(fd, F_SETFD, FD_CLOEXEC);

        // The open-file limit, decided here so the child has one call to make. Per process, which
        // is what RLIMIT_NOFILE is: a descriptor leak in one instance ends with that instance
        // refused, not with the node's worker. Soft and hard alike, so the application cannot
        // raise it again. Never above this process's own hard limit - asking for more fails.
        struct rlimit openFiles{};
        bool limitOpenFiles = false;
        if (struct rlimit current{}; getrlimit(RLIMIT_NOFILE, &current) == 0) {
            const auto hard = current.rlim_max == RLIM_INFINITY ? 0LL : static_cast<long long>(current.rlim_max);
            if (const auto wanted = Core::Launch::OpenFileLimit(configuration.getOr<long>("euclid.worker.max-open-files", 65536), hard);
                wanted > 0) {
                openFiles.rlim_cur = openFiles.rlim_max = static_cast<rlim_t>(wanted);
                limitOpenFiles = true;
            }
        }

        const auto pid = fork();
        if (pid < 0) {
            log_error << "Could not fork for instance " << assignment.instanceId << ": " << strerror(errno);
            for (const int fd: {outPipe[0], outPipe[1], errPipe[0], errPipe[1]}) close(fd);
            dropCgroup();
            return false;
        }

        if (pid == 0) {
            // The child. Its own process group, so stopping it does not depend on the worker's own
            // signal disposition and a kill reaches whatever it started.
            setpgid(0, 0);

            // Into its cgroup before anything else runs, so everything it ever allocates and
            // everything it starts is counted there. A failure is not fatal - the instance runs as
            // it would have without one - and the parent notices the group staying empty.
            std::ignore = Core::Cgroup::JoinFromChild(cgroupProcs);

            // setrlimit is async-signal-safe; a failure leaves the inherited limit, which is what
            // the instance had before there was one.
            if (limitOpenFiles) std::ignore = setrlimit(RLIMIT_NOFILE, &openFiles);

            dup2(outPipe[1], STDOUT_FILENO);
            dup2(errPipe[1], STDERR_FILENO);

            // The application's own directory, as the manager starts its applications in: the one
            // place under ProtectSystem=strict an application can write a relative path to.
            if (chdir(workingDir.c_str()) != 0) _exit(126);

            // Swapped in rather than built: execvp searches the PATH of the environment it finds
            // here, which is the one the application is meant to have.
            environ = envp.data();
            execvp(argv.front(), argv.data());

            // Only reachable when exec failed. _exit rather than exit: this is a forked child of a
            // process holding log sinks and sockets, and running their destructors here would
            // flush and close things the parent still owns.
            _exit(127);
        }

        // The parent keeps the read ends and drains them until the child closes its side - which
        // it does on exit, so the threads end with the instance. Detached, and given copies of
        // everything they use, so nothing they touch belongs to this object.
        close(outPipe[1]);
        close(errPipe[1]);
        if (cgroupProcs >= 0) close(cgroupProcs);
        std::thread(drainOutput, outPipe[0], false, channel, fields, origin).detach();
        std::thread(drainOutput, errPipe[0], true, channel, fields, origin).detach();

        instance.pid = static_cast<int>(pid);
        instance.cgroup = std::move(cgroup);
#endif

        instance.startedAt = std::chrono::system_clock::now();
        const auto startedPid = instance.pid;
        const auto startedAt = instance.startedAt;
        _instances[assignment.instanceId] = std::move(instance);

        log_info << "Started instance " << assignment.instanceId << ", application: " << assignment.applicationId
                 << ", pid: " << startedPid << ", port: " << httpPort << ", command: " << commandLine.front();

        report(assignment, startedPid, httpPort, "RUNNING", startedAt);
        return true;
    }

    void WorkerClient::askToStop(const Instance &instance) {
#ifdef _WIN32
        // The stop event - SIGTERM's counterpart, see Core::WindowsProcess::RequestStop. A JVM does
        // not watch it, so in practice an application there is ended by the kill once the grace
        // period is over, as one the manager runs on Windows is.
        Core::WindowsProcess::RequestStop(static_cast<HANDLE>(instance.stopEvent));
#else
        // The group, not the process: a JVM that started helpers would otherwise leave them behind,
        // and they would go on consuming the queue this instance was reading.
        if (instance.pid > 0) kill(-instance.pid, SIGTERM);
#endif
    }

    void WorkerClient::stop(const Reconciler::Running &running, const std::chrono::steady_clock::time_point deadline) {

        const auto found = _instances.find(running.instanceId);
        if (found == _instances.end()) return;

        askToStop(found->second);

#ifdef _WIN32
        if (const auto process = static_cast<HANDLE>(found->second.processHandle); process) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
            if (WaitForSingleObject(process, static_cast<DWORD>(std::max<long long>(0, left.count()))) != WAIT_OBJECT_0) {
                log_warning << "Instance " << running.instanceId << " did not stop, killing pid " << found->second.pid;
                Core::WindowsProcess::Kill(process);
                WaitForSingleObject(process, 5000);
            }
            CloseHandle(process);
        }
        if (found->second.stopEvent) CloseHandle(static_cast<HANDLE>(found->second.stopEvent));
#else
        if (const auto pid = found->second.pid; pid > 0) {
            bool exited = false;
            while (!exited && std::chrono::steady_clock::now() < deadline) {
                exited = waitpid(pid, nullptr, WNOHANG) != 0;
                if (!exited) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            if (!exited && waitpid(pid, nullptr, WNOHANG) == 0) {
                log_warning << "Instance " << running.instanceId << " did not stop, killing pid " << pid;
                kill(-pid, SIGKILL);
                std::ignore = waitpid(pid, nullptr, 0);
            }
        }
#endif

        std::ignore = releaseCgroup(found->second, false).said;

        log_info << "Stopped instance " << running.instanceId;
        report(found->second.assignment, -1, 0, "STOPPED", {}, "stopped on request");
        _instances.erase(found);
    }

    void WorkerClient::report(const Reconciler::Assignment &assignment, const int pid, const int httpPort,
                              const std::string &state, const std::chrono::system_clock::time_point startedAt,
                              const std::string &exit) const {

        boost::json::object body{{"node", _options.nodeName},
                                 {"instanceId", assignment.instanceId},
                                 {"runtimeName", assignment.runtimeName},
                                 // The address this node registered with rather than its host name: the
                                 // gateway connects to this, and a host name a worker knows itself by is
                                 // not one the master's DNS need know.
                                 {"host", _address.empty() ? Core::SystemUtils::GetHostName() : _address},
                                 {"pid", pid},
                                 {"httpPort", httpPort},
                                 {"state", state}};

        // When the process started, so the master can say how long it has been up. The slot's own
        // creation date is not that: a slot outlives every process it runs - a redeploy, a worker
        // restart, a crash - and reading uptime off it showed a pool restarted three hours ago as
        // up for eleven. Sent only with a start; any other report means there is no process.
        if (startedAt.time_since_epoch().count() != 0) body["startedAt"] = Core::DateTimeUtils::ToISO8601(startedAt);

        // How it ended, for a job's run history. Left out rather than sent empty, so a master
        // that predates it sees the report it always did.
        if (!exit.empty()) body["exit"] = exit;

        const auto response = post("eap", "report-node-instance", body);

        // Advisory. A report that could not be written costs the master one tick of accuracy, and
        // the process is running - or stopped - either way. A 409 is the one worth saying out loud:
        // it means this slot is no longer ours, which the next renewal will say too.
        if (response.statusCode == 409) {
            log_warning << "The master says instance " << assignment.instanceId << " is not ours any more";
        } else if (response.statusCode / 100 != 2) {
            log_debug << "Could not report instance " << assignment.instanceId << ", status: " << response.statusCode;
        }
    }

    void WorkerClient::Apply(const Reconciler::Plan &plan) {

        if (plan.leaseLost) {
            // Said at warning, and said as what it is. An operator looking at a worker that shut
            // down needs to know whether it was told to or whether it lost contact, and those have
            // very different answers.
            log_warning << "Lease expired without a renewal; stopping everything this node runs. "
                        << "The master will place this work elsewhere.";
        }

        // Stops first. A revision change is a stop and a start of the same slot, and starting the
        // replacement before the old one is gone would have two processes on one slot for as long
        // as the stop takes - which is the thing this whole design is about.
        //
        // Asked all at once, then one grace period shared between them, as StopAll() does: one after
        // another, each with a grace of its own, a scale-down of three would hold this loop for
        // three grace periods - long enough for the lease to run out.
        for (const auto &running: plan.stop) {
            if (const auto found = _instances.find(running.instanceId); found != _instances.end()) askToStop(found->second);
        }
        const auto deadline = std::chrono::steady_clock::now() + stopGrace();
        for (const auto &running: plan.stop) stop(running, deadline);
        for (const auto &assignment: plan.start) std::ignore = start(assignment);
    }

    void WorkerClient::applyLogLevels(const std::vector<Reconciler::Assignment> &assigned) {

        // What each application on this node should be held at now. One entry per application,
        // however many of its instances are here: the channel is the application's, not the slot's.
        std::map<std::string, std::string> wanted;
        for (const auto &assignment: assigned) wanted[Core::Launch::OutputChannel(assignment.runtimeName)] = assignment.logLevel;

        for (const auto &[channel, level]: wanted) {
            const auto applied = _channelLevels.find(channel);
            if (applied != _channelLevels.end() && applied->second == level) continue;

            // New here and asking for nothing in particular: the configuration already applies.
            if (applied == _channelLevels.end() && level.empty()) {
                _channelLevels[channel] = level;
                continue;
            }

            if (level.empty()) {
                Core::LogStream::ClearChannelSeverity(channel);
            } else if (!Core::LogStream::SetChannelSeverity(channel, level)) {
                // The master validated it when it was set, so this is a level name the two sides
                // disagree about - worth a line, and the channel is left as it was.
                log_warning << "Could not apply log level '" << level << "' to " << channel;
                continue;
            }
            log_info << "Log level for " << channel << ": " << (level.empty() ? "(configuration)" : level);
            _channelLevels[channel] = level;
        }

        // An application no longer on this node goes back under the configuration, so its level
        // does not linger and apply to whatever is placed here next under that name.
        for (auto it = _channelLevels.begin(); it != _channelLevels.end();) {
            if (wanted.contains(it->first)) {
                ++it;
                continue;
            }
            Core::LogStream::ClearChannelSeverity(it->first);
            it = _channelLevels.erase(it);
        }
    }

    void WorkerClient::Reap() {

        const auto now = std::chrono::system_clock::now();

        for (auto it = _instances.begin(); it != _instances.end();) {

            std::string how;

            // Whether it ended of its own accord and said it went well, which is the only thing
            // that separates a finished job from a failed one - see the JOB branch below.
            bool succeeded = false;

            // Whether the kernel's OOM killer ended it - told to the master as OOM_KILLED rather
            // than CRASHED, and counted towards giving the slot up. docs/resource-limits.md §5.
            bool oomKilled = false;
#ifdef _WIN32
            const auto process = static_cast<HANDLE>(it->second.processHandle);
            const auto exitCode = Core::WindowsProcess::ExitCode(process);
            if (!exitCode.has_value()) {
                ++it;
                continue;
            }
            how = "exit code " + std::to_string(*exitCode);
            succeeded = *exitCode == 0;
            CloseHandle(process);
            if (it->second.stopEvent) CloseHandle(static_cast<HANDLE>(it->second.stopEvent));
#else
            int status = 0;
            if (it->second.pid <= 0 || waitpid(it->second.pid, &status, WNOHANG) != it->second.pid) {
                ++it;
                continue;
            }

            // How it ended, in the words an operator would use: an exit code, or the signal that
            // took it. 127 is the child's own _exit after an exec that failed - a missing
            // interpreter, most often - which is worth naming, since nothing else will.
            if (WIFEXITED(status)) {
                how = "exit code " + std::to_string(WEXITSTATUS(status));
                succeeded = WEXITSTATUS(status) == 0;
                if (WEXITSTATUS(status) == 127) how += " (" + it->second.executable + " could not be executed)";
                if (WEXITSTATUS(status) == 126) how += " (could not enter the application directory)";
            } else if (WIFSIGNALED(status)) {
                how = "signal " + std::to_string(WTERMSIG(status));
            } else {
                how = "status " + std::to_string(status);
            }
            const auto released = releaseCgroup(it->second, WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
            how += released.said;
            oomKilled = released.oomKilled;
#endif

            const auto ranFor = std::chrono::duration_cast<std::chrono::seconds>(now - it->second.startedAt);

            // A job that finished, which is the one exit that is not a fault. Reported COMPLETED
            // and given no entry in _crashes, so there is no backoff; held in _completed instead,
            // so nothing starts it again while the master, which sees the terminal state, gets
            // round to taking the slot away. Only a clean exit counts - a job killed by a signal, or exiting non-zero, failed and
            // is handled below exactly as a process is.
            if (Core::Launch::IsJob(it->second.assignment.type) && succeeded) {

                log_info << "Job " << it->first << " finished, application: " << it->second.assignment.applicationId
                         << ", " << how << ", ran for " << ranFor.count() << "s";

                report(it->second.assignment, -1, 0, "COMPLETED", {}, how);
                _crashes.erase(it->first);
                _completed.insert(it->first);
                it = _instances.erase(it);
                continue;
            }

            const auto previous = _crashes.contains(it->first) ? _crashes.at(it->first).delay : std::chrono::seconds{0};
            const auto delay = Reconciler::RestartDelay(previous, ranFor);

            // OOM kills in a row. Not reset by the backoff's one-minute "stable" rule: a JVM whose
            // limit is too low can take several minutes to grow into it, and would then be
            // restarted for ever. An hour of running is what makes the next kill a new problem.
            const auto previousOomKills = _crashes.contains(it->first) ? _crashes.at(it->first).oomKills : 0;
            const auto oomKills = !oomKilled ? 0 : ranFor >= std::chrono::hours{1} ? 1 : previousOomKills + 1;
            const auto limit = static_cast<int>(Core::Configuration::instance().getOr<long>("euclid.worker.oom-kill-limit", 3));

            Crash crash{.delay = delay, .notBefore = now + delay, .oomKills = oomKills};
            if (oomKilled && Reconciler::GiveUpAfterOomKills(oomKills, limit)) {
                crash.givenUp = true;
                crash.heldRevision = it->second.assignment.revision;
                crash.heldMemoryLimitMb = it->second.assignment.memoryLimitMb;
                crash.notBefore = std::chrono::system_clock::time_point::max();
                log_error << "Instance " << it->first << " of " << it->second.assignment.applicationId << " was killed by the OOM killer "
                          << oomKills << " times in a row and will not be restarted on this node: "
                          << (it->second.assignment.memoryLimitMb > 0
                                      ? "its memory limit of " + std::to_string(it->second.assignment.memoryLimitMb) + " MiB is too low for it"
                                      : std::string("it has no memory limit, so the host keeps running out"))
                          << ". It is tried again when its limit or its revision changes - eap set-application-limits, "
                             "update-application, redeploy-application or restart-application";
            } else {
                log_warning << "Instance " << it->first << " exited on its own, application: " << it->second.assignment.applicationId
                            << ", " << how << ", ran for " << ranFor.count() << "s; restarting in " << delay.count() << "s";
            }
            _crashes[it->first] = crash;

            report(it->second.assignment, -1, 0, oomKilled ? "OOM_KILLED" : "CRASHED", {}, how);
            it = _instances.erase(it);
        }

        // Groups RemoveInstance() could not take when their instance ended - something the
        // instance started outlived it by a moment - go once they are empty. Cheap: one directory
        // per application here.
        _cgroups.Sweep([this](const std::string &instanceId) { return _instances.contains(instanceId); });
    }

    WorkerClient::Released WorkerClient::releaseCgroup(Instance &instance, const bool killedBySignal) const {

        if (instance.cgroup.empty()) return {};

        Released released;
        auto &said = released.said;
        // Read before the group goes, since its counters go with it. memory.events counts a kill
        // in this group whether the group's own ceiling caused it or the whole host ran out and
        // the kernel picked a process here - either way, an operator reading "signal 9" alone
        // would take it for a crash or for euclid's own kill.
        if (killedBySignal) {
            if (const auto usage = Core::Cgroup::ReadUsage(instance.cgroup); usage.has_value() && usage->oomKills > 0) {
                released.oomKilled = true;
                said = " - the kernel's OOM killer (" + std::to_string(usage->oomKills) + " kill" + (usage->oomKills == 1 ? "" : "s")
                       + " in this instance's cgroup)";
                if (usage->memoryMaxBytes < 0) {
                    said += ", with no memory limit on the instance: the host ran out of memory";
                } else {
                    said += ", over its memory limit of " + std::to_string(usage->memoryMaxBytes / (1024 * 1024)) + " MiB";
                }
            }
        }

        // A task limit that was hit is the likeliest reason a JVM died of "unable to create native
        // thread", and nothing else says so - worth naming whatever the exit was.
        if (const auto usage = Core::Cgroup::ReadUsage(instance.cgroup); usage.has_value() && usage->tasksLimitHits > 0) {
            said += " - it was refused a new thread or process " + std::to_string(usage->tasksLimitHits)
                    + " time" + (usage->tasksLimitHits == 1 ? "" : "s") + " by its task limit of " + std::to_string(usage->tasksMax)
                    + " (euclid.worker.max-tasks)";
        }

        std::ignore = Core::Cgroup::Tree::RemoveInstance(instance.cgroup);
        instance.cgroup.clear();
        return released;
    }

    std::map<std::string, std::chrono::system_clock::time_point> WorkerClient::HoldOff() const {
        std::map<std::string, std::chrono::system_clock::time_point> holdOff;
        for (const auto &[instanceId, crash]: _crashes) holdOff[instanceId] = crash.notBefore;
        for (const auto &instanceId: _completed) holdOff[instanceId] = std::chrono::system_clock::time_point::max();
        return holdOff;
    }

    std::vector<Reconciler::Running> WorkerClient::Running() const {

        std::vector<Reconciler::Running> running;
        running.reserve(_instances.size());

        for (const auto &[instanceId, instance]: _instances) {
            running.push_back(Reconciler::Running{.instanceId = instanceId,
                                                  .runtimeName = instance.assignment.runtimeName,
                                                  .revision = instance.assignment.revision});
        }
        return running;
    }

    void WorkerClient::StopAll() {

        // Everybody asked first, then one grace period shared between them: stopped one after
        // another, a node with five instances that ignore the request - every JVM on Windows -
        // would take five grace periods to stop, well past what a service is given to stop in.
        for (const auto &[instanceId, instance]: _instances) askToStop(instance);

        const auto deadline = std::chrono::steady_clock::now() + stopGrace();
        for (const auto &running: Running()) stop(running, deadline);
    }

}// namespace Euclid::Worker
