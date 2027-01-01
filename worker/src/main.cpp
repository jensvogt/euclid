// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//
// euclid-wrk: runs applications euclid placed on this host.
//
// A euclid client, not a module. It reaches the gateway over signed HTTP, holds a role, and has no
// MongoDB credentials, no EMD, no Unix sockets anyone connects to, and nothing listening that the
// internet can reach. See docs/worker-nodes.md.
//
// It decides nothing. How many instances an application runs, and which node the next one goes on,
// are the master's - this reconciles toward what it is told, reports what it did, and stops its own
// work when its lease runs out.
//

// C++ includes
#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <set>
#include <sstream>
#include <thread>
#include <tuple>

#if defined(_WIN32)
#include <windows.h>
#endif

// Boost includes
#include <boost/program_options.hpp>
#include <boost/version.hpp>

// Euclid includes
#include <WorkerClient.h>
#include <WorkerLogStream.h>
#include <ServiceName.h>
#include <WorkerReconciler.h>
#include <WorkerSetup.h>
#include <euclid/cli/credentials/Credentials.h>
#include <euclid/core/Configuration.h>
#include <euclid/core/LogStream.h>
#include <euclid/core/SystemUtils.h>
#include <euclid/core/Version.h>
#if defined(_WIN32)
#include <WorkerService.h>
#endif

namespace po = boost::program_options;

namespace {

    std::atomic_bool g_shutdownRequested{false};

    void requestShutdown() { g_shutdownRequested = true; }

#if !defined(_WIN32)
    void onSignal(int) { requestShutdown(); }
#endif

    std::map<std::string, std::string> parseLabels(const std::vector<std::string> &values) {

        std::map<std::string, std::string> labels;
        for (const auto &value: values) {
            if (const auto equals = value.find('='); equals != std::string::npos) {
                labels.emplace(value.substr(0, equals), value.substr(equals + 1));
            } else {
                // A bare label is a label whose presence is the point - "gpu" rather than
                // "gpu=true" - and is kept as such rather than refused.
                labels.emplace(value, "true");
            }
        }
        return labels;
    }

    // Where artifacts, credentials and logs go when nothing says otherwise. Platform-specific
    // because the POSIX default is a path that does not exist on Windows and cannot be created
    // there - a worker started by hand with no --data-dir would fail on its first fetch, somewhere
    // well away from the thing that was actually wrong. The MSI passes --data-dir explicitly, the
    // same way it passes --config, so the service does not depend on this.
    //
    // On Linux everything the package installs is under /usr/local/euclid-wrk, the worker's own
    // tree beside the manager's /usr/local/euclid: bin, etc, logs and data, the last with a tmp/
    // that the unit points TMPDIR at.
    const char *defaultDataDir() {
#if defined(_WIN32)
        return R"(C:\Program Files\euclid-wrk\data)";
#else
        return "/usr/local/euclid-wrk/data";
#endif
    }

    // Where the log files go when euclid.logging.dir does not say. Beside the data directory on
    // Linux rather than inside it, so that throwing the data away - which loses nothing, see the
    // unit file - does not throw away the log that explains why somebody did.
    std::string defaultLogDir() {
#if defined(_WIN32)
        return std::string(defaultDataDir()) + R"(\log)";
#else
        return "/usr/local/euclid-wrk/logs";
#endif
    }

    // Everything main() parsed, in one place so the Windows service entry point can reach it.
    // serviceMain's own argc/argv are for extra start parameters (see StartService's
    // lpServiceArgVectors) and are normally empty, because the real command line is baked into the
    // service's binPath and delivered to this process's ordinary main(argc, argv).
    struct CliOptions {
        std::string configFile;

        // Which credentials file to read, when it must not be the invoking user's own.
        //
        // A worker is a euclid client and is logged in the way any other is (§3.2), which means its
        // token comes from the file "euclid-cli eam login" writes - $HOME/.euclid/credentials. That
        // works for a worker started by a person and does not work for a Windows service: a service
        // runs as Local System, whose USERPROFILE is C:\Windows\system32\config\systemprofile, so
        // the file an administrator just wrote at their own prompt is one the service never reads.
        //
        // So the path can be stated. The operator logs in as this node's principal and puts the
        // file where the service is told to look; nothing about the identity, the role or the audit
        // trail changes, only which directory it is read from. Empty means the ordinary
        // per-user location, which is what a worker run by hand should use.
        std::string credentialsFile;

        // Wait for the configuration file, and then the credentials it names, to exist rather than
        // fail without them - the local node's case, whose files the manager writes when it starts.
        bool waitForConfig{};

        Euclid::Worker::Options worker;

#if defined(_WIN32)
        bool install{};
        bool uninstall{};

        // Which of this host's worker services this is, or is to be installed or removed.
        std::string serviceName = Euclid::Worker::Service::Name;

        // Skips the Windows Service dispatch (StartServiceCtrlDispatcher) and runs the same loop as
        // an ordinary console process instead - for interactive and development use. Without this,
        // running the exe directly rather than through the SCM just fails
        // StartServiceCtrlDispatcher with ERROR_FAILED_SERVICE_CONTROLLER_CONNECT.
        bool foreground{};
#endif
    };

}// namespace

// ── --setup ───────────────────────────────────────────────
namespace {

    // The package's own tree: <root>\bin\euclid-wrk.exe on Windows, wherever the MSI put it, and
    // /usr/local/euclid-wrk elsewhere. --setup writes into <root>/etc and <root>/data.
    std::filesystem::path installRoot() {
#if defined(_WIN32)
        wchar_t exePath[MAX_PATH];
        if (const DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH); len > 0 && len < MAX_PATH) {
            if (const auto bin = std::filesystem::path(exePath).parent_path(); bin.filename() == "bin") return bin.parent_path();
        }
        return R"(C:\Program Files\euclid-wrk)";
#else
        return "/usr/local/euclid-wrk";
#endif
    }

    // A configuration file as a JSON object: std::nullopt if there is none, and an error if there
    // is one that does not parse - which is worth saying rather than overwriting, because a file
    // that does not parse is the commonest reason a worker does not start.
    std::optional<boost::json::object> readConfig(const std::filesystem::path &path, std::string &error) {

        error.clear();
        std::error_code ec;
        if (!std::filesystem::exists(path, ec)) return std::nullopt;

        std::ifstream in(path, std::ios::binary);
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (text.starts_with("\xEF\xBB\xBF")) text.erase(0, 3);

        boost::system::error_code parseError;
        auto value = boost::json::parse(text, parseError);
        if (parseError || !value.is_object()) {
            error = path.string() + " is not a valid JSON object" + (parseError ? ": " + parseError.message() : "");
            return std::nullopt;
        }
        return std::move(value.as_object());
    }

    // Written beside the file and renamed over it, so that a worker never reads half of one.
    std::string writeConfig(const std::filesystem::path &path, const std::string &text) {
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
        const auto temporary = std::filesystem::path(path).concat(".tmp");
        {
            std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
            out << text;
            if (!out) return "could not write " + temporary.string();
        }
        std::filesystem::rename(temporary, path, ec);
        if (ec) return "could not replace " + path.string() + ": " + ec.message();
        return "";
    }

    // euclid-wrk --setup: a worker per namespace on this host, configured and - on Windows -
    // registered. Everything is planned and rendered before anything is written, so a request that
    // fails leaves the host as it was.
    int RunSetup(const po::variables_map &vm, const CliOptions &cli) {

        namespace Setup = Euclid::Worker::Setup;

        Setup::Request request;
        request.namespaces = Setup::SplitList(cli.worker.nameSpace);
        request.endpoint = cli.worker.endpoint;
        request.region = cli.worker.region;
        request.accountId = cli.worker.accountId;
        request.caCert = cli.worker.caCertPath;
        request.address = cli.worker.address;
        request.force = vm.contains("force");
        if (vm.contains("ports")) {
            const auto range = Setup::ParsePortRange(vm["ports"].as<std::string>());
            if (!range) {
                std::cerr << "error: --ports takes a range such as 9000-9999" << std::endl;
                return 2;
            }
            std::tie(request.portMin, request.portMax) = *range;
        }
        if (vm.contains("memory-reserve-mb")) request.memoryReserveMb = vm["memory-reserve-mb"].as<long>();
        request.hostMemoryMb = Euclid::Core::SystemUtils::ReadSystemMemoryTotalMb();

        const bool dryRun = vm.contains("dry-run");
        const bool noStart = vm.contains("no-start");

        const auto root = installRoot();
        const auto etcDir = cli.configFile.empty() ? root / "etc" : std::filesystem::path(cli.configFile).parent_path();
        const auto dataDir = cli.worker.dataDir.empty() ? root / "data" : std::filesystem::path(cli.worker.dataDir);

        std::vector<Setup::Worker> workers;
        if (const auto error = Setup::Plan(request, etcDir, dataDir, workers); !error.empty()) {
            std::cerr << "error: " << error << std::endl;
            return 2;
        }

        // The package's configuration is the template for every worker that has no file yet, so
        // what an operator changed in it - runtimes, labels, the log directory - carries over.
        //
        // One that does not parse is never overwritten, not even with --force: what would replace it
        // is a configuration with none of that, and a worker that starts on it logs nowhere.
        std::string error;
        const auto templatePath = etcDir / (std::string(Euclid::Worker::Service::Name) + ".json");
        const auto base = readConfig(templatePath, error);
        if (!error.empty()) {
            std::cerr << "error: " << error << "\n       Fix it and run the setup again." << std::endl;
            return 1;
        }

        std::vector<std::string> rendered(workers.size());
        for (std::size_t i = 0; i < workers.size(); ++i) {
            auto existing = readConfig(workers[i].configFile, error);
            if (!error.empty()) {
                std::cerr << "error: " << error << "\n       Fix it or delete it, and run the setup again." << std::endl;
                return 1;
            }
            if (const auto reason = Setup::Render(request, workers[i], existing ? std::move(*existing) : base.value_or(boost::json::object{}), rendered[i]);
                !reason.empty()) {
                std::cerr << "error: " << reason << std::endl;
                return 1;
            }
        }

        // Where the workers will look for their credentials. A worker started with --wait-for-config
        // waits for that file before it does anything else, its log file included - so a host whose
        // credentials are missing runs services that look healthy and write nothing anywhere. Said
        // here, because this is the last thing that runs while somebody is looking.
        //
        // On Windows the services are given the path on their command line, which wins over the
        // configuration. Elsewhere it is the configuration's euclid.worker.credentials, or without
        // one the euclid-wrk account's own, in its home directory - the package's tree.
        std::set<std::string> credentialFiles;
#if defined(_WIN32)
        const auto credentials = cli.credentialsFile.empty() ? (etcDir / "credentials").string() : cli.credentialsFile;
        credentialFiles.insert(credentials);
#else
        for (const auto &text: rendered) {
            std::string path;
            boost::system::error_code parseError;
            const auto value = boost::json::parse(text, parseError);
            if (!parseError && value.is_object()) {
                if (const auto *setting = value.as_object().if_contains("euclid"); setting && setting->is_object()) {
                    if (const auto *worker = setting->as_object().if_contains("worker"); worker && worker->is_object()) {
                        if (const auto *file = worker->as_object().if_contains("credentials"); file && file->is_string()) path = file->as_string();
                    }
                }
            }
            credentialFiles.insert(path.empty() ? (root / ".euclid" / "credentials").string() : path);
        }
#endif
        const auto warnAboutCredentials = [&credentialFiles] {
            std::error_code ec;
            for (const auto &file: credentialFiles) {
                if (std::filesystem::exists(file, ec)) continue;
                std::cout << "warning: there are no credentials at " << file << " yet.\n"
                          << "         The workers wait for them, and write no log until they are there: log in as this\n"
                          << "         node's principal with 'euclid-cli eam login' and copy the credentials file there.\n";
            }
        };

        if (dryRun) {
            warnAboutCredentials();
            for (std::size_t i = 0; i < workers.size(); ++i) {
                std::cout << "# " << workers[i].serviceName << " (namespace " << workers[i].nameSpace << ", ports " << workers[i].portMin << "-"
                          << workers[i].portMax << ") -> " << workers[i].configFile.string() << "\n"
                          << rendered[i] << "\n";
            }
            return 0;
        }

        for (std::size_t i = 0; i < workers.size(); ++i) {
            if (const auto writeError = writeConfig(workers[i].configFile, rendered[i]); !writeError.empty()) {
                std::cerr << "error: " << writeError << std::endl;
                return 1;
            }
            std::cout << "Wrote " << workers[i].configFile.string() << " (" << workers[i].serviceName << ", namespace " << workers[i].nameSpace << ")\n";
        }

        int rc = 0;
#if defined(_WIN32)
        for (std::size_t i = 1; i < workers.size(); ++i) {
            const auto &worker = workers[i];
            std::error_code ec;
            std::filesystem::create_directories(worker.dataDir, ec);
            std::string startError;
            const auto installError = Euclid::Worker::Service::Install(worker.serviceName, worker.configFile.string(), credentials,
                                                                       worker.dataDir.string(), startError, !noStart);
            if (installError.ends_with("is already installed")) {
                std::cout << "Service '" << worker.serviceName << "' was already installed; restart it to pick up its configuration.\n";
            } else if (!installError.empty()) {
                std::cerr << "error: could not install the " << worker.serviceName << " service: " << installError << std::endl;
                rc = 1;
            } else if (!startError.empty()) {
                std::cout << "Service '" << worker.serviceName << "' installed, but it did not start: " << startError << "\n";
            } else {
                std::cout << "Service '" << worker.serviceName << "' installed" << (noStart ? "" : " and started") << ".\n";
            }
        }
        if (!noStart) {
            std::cout << "Restart " << Euclid::Worker::Service::Name << " for it to read its configuration: sc stop " << Euclid::Worker::Service::Name
                      << " & sc start " << Euclid::Worker::Service::Name << "\n";
        }
        std::cout << "Every worker reads its credentials from " << credentials << ".\n";
#else
        (void) noStart;
        std::cout << "Start them with:\n  systemctl enable --now " << Euclid::Worker::Service::Name;
        for (std::size_t i = 1; i < workers.size(); ++i) std::cout << " " << Euclid::Worker::Service::Name << "@" << workers[i].nameSpace;
        std::cout << "\nor restart the ones already running.\n";
#endif

        // What an earlier setup left that this one no longer names, said rather than removed: a
        // worker that is running applications is not this command's to take away.
        std::error_code ec;
        const std::string prefix = std::string(Euclid::Worker::Service::Name) + "-";
        for (const auto &entry: std::filesystem::directory_iterator(etcDir, ec)) {
            const auto name = entry.path().filename().string();
            if (!name.starts_with(prefix) || entry.path().extension() != ".json") continue;
            if (std::ranges::any_of(workers, [&](const auto &worker) { return worker.configFile.filename() == entry.path().filename(); })) continue;
            std::cout << "Not touched: " << entry.path().string() << " - remove its worker yourself if it is no longer wanted.\n";
        }

        warnAboutCredentials();
        return rc;
    }

    // RunSetup, with what it said also appended to <root>/log/euclid-wrk-setup.log (logs/ on Linux),
    // when that directory is there. Under the MSI nobody sees a custom action's console, and the
    // installer's own log says only that it failed - this file is where the reason is.
    int RunSetupLogged(const po::variables_map &vm, const CliOptions &cli) {

        std::ostringstream out;
        std::ostringstream err;
        auto *const coutBuffer = std::cout.rdbuf(out.rdbuf());
        auto *const cerrBuffer = std::cerr.rdbuf(err.rdbuf());
        int rc;
        try {
            rc = RunSetup(vm, cli);
        } catch (const std::exception &e) {
            std::cerr << "error: " << e.what() << std::endl;
            rc = 1;
        }
        std::cout.rdbuf(coutBuffer);
        std::cerr.rdbuf(cerrBuffer);
        std::cout << out.str() << std::flush;
        std::cerr << err.str() << std::flush;

        if (vm.contains("dry-run")) return rc;
#if defined(_WIN32)
        const auto logDir = installRoot() / "log";
#else
        const auto logDir = installRoot() / "logs";
#endif
        std::error_code ec;
        if (std::filesystem::is_directory(logDir, ec)) {
            std::ofstream log(logDir / "euclid-wrk-setup.log", std::ios::binary | std::ios::app);
            const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
            char stamp[32]{};
            std::tm local{};
#if defined(_WIN32)
            localtime_s(&local, &now);
#else
            localtime_r(&now, &local);
#endif
            std::strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M:%S", &local);
            log << "-- " << stamp << " euclid-wrk " << APP_VERSION << " --setup, exit " << rc << "\n" << out.str() << err.str();
        }
        return rc;
    }

}// namespace

// ── Windows Service dispatch ──────────────────────────────
#if defined(_WIN32)
static const CliOptions *g_serviceCliOpts = nullptr;
static SERVICE_STATUS_HANDLE g_serviceStatusHandle = nullptr;
static SERVICE_STATUS g_serviceStatus{};
static DWORD g_serviceCheckpoint = 0;

static void updateServiceStatus(const DWORD state, const DWORD exitCode = NO_ERROR, const DWORD waitHint = 0, const DWORD specificExitCode = 0) {
    if (!g_serviceStatusHandle) return;
    g_serviceStatus.dwCurrentState = state;
    g_serviceStatus.dwWin32ExitCode = exitCode;
    // Only read by the SCM when dwWin32ExitCode says to look here, and it has to be zero otherwise
    // - a leftover value in this field makes a clean stop look like a failure.
    g_serviceStatus.dwServiceSpecificExitCode = (exitCode == ERROR_SERVICE_SPECIFIC_ERROR) ? specificExitCode : 0;
    g_serviceStatus.dwWaitHint = waitHint;
    g_serviceStatus.dwCheckPoint = (state == SERVICE_START_PENDING || state == SERVICE_STOP_PENDING) ? ++g_serviceCheckpoint : 0;
    SetServiceStatus(g_serviceStatusHandle, &g_serviceStatus);
}

static DWORD WINAPI serviceCtrlHandlerEx(const DWORD ctrl, DWORD, LPVOID, LPVOID) {
    switch (ctrl) {
        case SERVICE_CONTROL_STOP:
        case SERVICE_CONTROL_SHUTDOWN:
            // Thirty seconds, because a worker asked to stop does not just exit: it stops the
            // instances it is running and reports them, so the master knows they are gone rather
            // than having to wait out a lease. See the tail of RunWorker.
            updateServiceStatus(SERVICE_STOP_PENDING, NO_ERROR, 30000);
            requestShutdown();
            return NO_ERROR;
        case SERVICE_CONTROL_INTERROGATE:
            return NO_ERROR;
        default:
            return ERROR_CALL_NOT_IMPLEMENTED;
    }
}

// Windows has no SIGTERM delivery across processes, so a console control handler is the worker's
// equivalent of the signal handlers below - Ctrl+C, Ctrl+Break, the console window closing, or a
// system shutdown all funnel through here. Only used in --foreground; under the SCM it is
// serviceCtrlHandlerEx that gets told.
static BOOL WINAPI consoleHandler(const DWORD ctrlType) {
    switch (ctrlType) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
        case CTRL_CLOSE_EVENT:
        case CTRL_SHUTDOWN_EVENT:
            requestShutdown();
            return TRUE;
        default:
            return FALSE;
    }
}
#endif

// ── The worker ────────────────────────────────────────────
// reportServiceStatus is false for an ordinary console run and true under the SCM, which is the
// only thing that changes: the loop, the lease and the stop are identical either way. A service
// that took a different path through its own startup than the one a developer runs is a service
// whose failures are only reproducible in production.
// Waits until a file exists, for as long as nobody asks this process to stop. Said once, not once a
// second: the wait is the expected state for as long as the manager has not started yet.
static bool waitFor(const std::filesystem::path &path, const std::string &what) {

    std::error_code ec;
    if (std::filesystem::exists(path, ec)) return true;

    std::cerr << "waiting for " << what << " at " << path.string() << std::endl;
    while (!g_shutdownRequested) {
        if (std::filesystem::exists(path, ec)) return true;
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    return false;
}

static int RunWorker(const CliOptions &options, const bool reportServiceStatus) {

#if defined(_WIN32)
    // Running, under the SCM, from the moment this process is willing to wait for what it needs -
    // the configuration, the credentials, a master to register with - rather than only once it has
    // all three. That is what lets an installer start the service on a host with no credentials yet:
    // left in START_PENDING for as long as nobody has logged in, the installer's start would time
    // out and roll the whole install back, and Windows would log the service as hung on starting.
    //
    // Only with --wait-for-config, which is the switch that says waiting is the intended state.
    // Without it a missing file is a failed start, as it always was. Either way the errors that are
    // not waits - a configuration that will not load, a signing secret that must not be here, no
    // endpoint - still end the service with a service-specific exit code, which is where they are
    // read from.
    bool reportedRunning = false;
    if (reportServiceStatus && options.waitForConfig) {
        updateServiceStatus(SERVICE_RUNNING);
        reportedRunning = true;
    }
#endif

    // The local node's case: its configuration and credentials are written by the manager on the
    // same host when EAP starts (docs/worker-nodes.md §13.3), which on a boot or a first install is
    // after this process does. Without waiting it would fail, be restarted, and fail again until
    // they appear - burying the one line that says why under a restart loop's worth of them.
    if (options.waitForConfig && !options.configFile.empty() && !waitFor(options.configFile, "the configuration")) return 0;

    // The credentials too, before the configuration is read, when the command line names them - as
    // the Windows service does. A service an installer started is waiting from the moment of the
    // install, with the package's configuration file on disk: read now, its placeholder endpoint
    // would be the one this process kept, and the operator's edit to it would need a restart
    // nobody would think to do. Read after the credentials arrive, the configuration is whatever
    // the operator made of it by the time they copied the credentials in - which is the last step
    // of setting a worker up. A credentials path that only the configuration names is waited for
    // below, once it is known.
    if (options.waitForConfig && !options.credentialsFile.empty() && !waitFor(options.credentialsFile, "the credentials")) return 0;

    if (!options.configFile.empty()) {
        try {
            Euclid::Core::Configuration::instance().load(options.configFile);
        } catch (const std::exception &e) {
            std::cerr << "error: could not load the configuration: " << e.what() << std::endl;
            return 1;
        }
    }

    // A worker must not hold the installation's signing secret, and this is what makes that a
    // guarantee rather than a convention - docs/worker-nodes.md §10 step 6: "It is not optional,
    // and a worker must refuse to start without it."
    //
    // Anything holding euclid.modules.eam.jwt-secret can mint a bearer token for any principal in
    // the installation - including admin - offline, with no call to EAM and nothing in any audit
    // trail. A worker runs on a host the control plane does not own, and often one an operator
    // trusts less than the manager's. Distributing the secret there would make every worker host a
    // full compromise of the installation, and no amount of care elsewhere would get that back.
    //
    // Refused on the key's *presence*, whatever its value, because the realistic way it arrives is
    // somebody copying the manager's configuration file onto a worker host - and that file holds
    // far more than this. The check is cheap and the failure it prevents is unrecoverable.
    //
    // There is nothing to configure instead: a worker asks the master for each instance's
    // credentials through eap:issue-instance-credentials, and the master mints them.
    if (Euclid::Core::Configuration::instance().has("euclid.modules.eam.jwt-secret")) {
        std::cerr << "error: this configuration contains euclid.modules.eam.jwt-secret.\n"
                  << "       A worker must never hold the installation's signing secret: anything holding it\n"
                  << "       can mint a token for any principal, including admin, offline and unaudited.\n"
                  << "       Remove the key - a worker asks the master for each instance's credentials.\n"
                  << "       This usually means the manager's configuration file was copied here; it holds\n"
                  << "       more than this one secret, so check the rest of it too." << std::endl;
        return 1;
    }

    // What every other euclid process does on startup, and what this one did not: without it the
    // configuration's whole logging block was inert. euclid.logging.level was never applied, so a
    // worker configured for "info" logged at the library's own default and filled the journal with
    // debug lines; euclid.logging.dir and .prefix named a directory nothing ever wrote to - the
    // package creates /usr/local/euclid-wrk/logs and chowns it, and it stayed empty; and the records
    // carried no process channel, so a worker could not be turned down through
    // euclid.logging.channels the way a module can.
    //
    // After the configuration is loaded, because every one of these reads it.
    Euclid::Core::LogStream::Initialize();

    // "wrk", matching the binary and the log prefix, so euclid.logging.channels.wrk turns this
    // process down without touching the applications it runs - those carry app.<application>.
    Euclid::Core::LogStream::SetProcessChannel("wrk");
    Euclid::Core::LogStream::ApplyConfiguration("");

    // A file as well as the console, when the configuration asks for one. The console goes to the
    // journal under systemd, which is where a worker's log is usually read; the file is for a host
    // where it is not, and for keeping more than the journal's retention.
    if (const auto &configuration = Euclid::Core::Configuration::instance();
        configuration.getOr<bool>("euclid.logging.file-active", false)) {
        Euclid::Core::LogStream::AddFile(configuration.getOr<std::string>("euclid.logging.dir", defaultLogDir()),
                                         configuration.getOr<std::string>("euclid.logging.prefix", "euclid-wrk"),
                                         Euclid::Core::LogStream::FileSizeFromConfiguration(), Euclid::Core::LogStream::FileCountFromConfiguration());
    }

    // And a file per application this node runs, <dir>/<applicationId>.log, when asked for: the
    // worker's own file carries every instance's output interleaved with its own, and rotates on
    // their combined volume - so a quiet application's lines were gone within hours.
    if (const auto &configuration = Euclid::Core::Configuration::instance();
        configuration.getOr<bool>("euclid.logging.application-files", false)) {
        Euclid::Core::LogStream::EnableApplicationFiles(configuration.getOr<std::string>("euclid.logging.dir", defaultLogDir()),
                                                        Euclid::Core::LogStream::FileSizeFromConfiguration(),
                                                        Euclid::Core::LogStream::FileCountFromConfiguration());
    }

    // The first line the log gets, as the manager's is: which build this is. Here, as soon as there
    // is a log to write it to, rather than with the "running" line below - a worker that cannot
    // reach its master retries registering for as long as it takes, and the version is what one
    // looks for first when a node behaves differently from the others.
    log_info << "Starting euclid-wrk " << APP_VERSION << ", pid: " << Euclid::Core::SystemUtils::GetPid()
             << ", boost: " << BOOST_LIB_VERSION;

    // Said now rather than when an application needs one: this node's interpreters are its own to
    // configure, and being told the wrong path for one is otherwise reported as an application's
    // exit 127, on whichever host it was placed, however long after the file was written.
    Euclid::Worker::CheckRuntimes();

    // The credentials this worker signs with, from the same file euclid-cli writes. A worker is a
    // euclid client and is logged in the way any other is: there is no separate worker identity
    // mechanism, which is what keeps its role, its grants and its audit trail ordinary.
    //
    // Crucially *not* the signing secret. A worker holding HttpActionServer::JwtSecret() could mint
    // a token for any principal in the installation, including admin, offline and unloggably - so
    // it asks the master for each instance's credentials instead. worker-nodes.md §3.2.
    //
    // Read from a named file when one was given, for the service case - see CliOptions.
    const auto credentialsFile = !options.credentialsFile.empty()
                                         ? options.credentialsFile
                                         : Euclid::Core::Configuration::instance().getOr<std::string>("euclid.worker.credentials", "");
    if (options.waitForConfig && !credentialsFile.empty() && !waitFor(credentialsFile, "the credentials")) return 0;

    auto credentials = credentialsFile.empty()
                                     ? Euclid::CLI::Credentials::Load()
                                     : Euclid::CLI::Credentials::Load(credentialsFile);

    // A login's token, or an access key - which is what the local node is given rather than a login,
    // and is enough: everything a worker sends goes to EAP or ESM, and those are signed with the key.
    // Only EAM's own actions need the token, and a worker calls none of them.
    const bool canSign = credentials.has_value() && !credentials->accessKeyId.empty() && !credentials->secretAccessKey.empty();
    if (!credentials.has_value() || (credentials->token.empty() && !canSign)) {
        std::cerr << "error: not logged in - run 'euclid-cli eam login' as this node's principal first";
        if (!credentialsFile.empty()) std::cerr << "\n       and put the credentials file at " << credentialsFile;
        std::cerr << std::endl;
        return 1;
    }

    Euclid::Worker::Options workerOptions = options.worker;
    if (workerOptions.endpoint.empty()) {
        workerOptions.endpoint = Euclid::Core::Configuration::instance().getOr<std::string>("euclid.worker.endpoint", "");
    }
    if (workerOptions.endpoint.empty()) {
        std::cerr << "error: --endpoint is required (or euclid.worker.endpoint in the configuration)" << std::endl;
        return 1;
    }
    // The node's name and labels from the configuration too, under whatever the command line said:
    // a node's identity belongs in the file an upgrade leaves alone, not in a unit file or a
    // launchd job that it replaces. A label given on the command line wins over one of the same
    // key in the file.
    if (workerOptions.nodeName.empty()) {
        workerOptions.nodeName = Euclid::Core::Configuration::instance().getOr<std::string>("euclid.worker.node", "");
    }
    if (workerOptions.nodeName.empty()) workerOptions.nodeName = Euclid::Core::SystemUtils::GetHostName();
    // What this node serves: the credentials' region, account and namespace unless told otherwise.
    // Put into the credentials rather than sent beside them, because the scope a request names is
    // what the master checks the grants against - so a worker cannot claim one it may not work in.
    const auto scope = [](std::string &option, const char *setting, std::string &credential) {
        if (option.empty()) option = Euclid::Core::Configuration::instance().getOr<std::string>(setting, "");
        if (option.empty()) option = credential;
        else credential = option;
    };
    scope(workerOptions.region, "euclid.worker.region", credentials->region);
    scope(workerOptions.accountId, "euclid.worker.account-id", credentials->accountId);
    if (workerOptions.nameSpace.empty()) {
        workerOptions.nameSpace = Euclid::Core::Configuration::instance().getOr<std::string>("euclid.worker.namespace", "");
    }
    if (workerOptions.nameSpace == "*") credentials->nameSpace.clear();
    else if (!workerOptions.nameSpace.empty()) credentials->nameSpace = workerOptions.nameSpace;
    workerOptions.nameSpace = credentials->nameSpace;

    if (Euclid::Core::Configuration::instance().has("euclid.worker.labels")) {
        try {
            for (const auto &[key, value]: Euclid::Core::Configuration::instance().getObject("euclid.worker.labels")) {
                if (const auto *text = std::get_if<std::string>(&value)) workerOptions.labels.try_emplace(key, *text);
                else if (const auto *flag = std::get_if<bool>(&value)) workerOptions.labels.try_emplace(key, *flag ? "true" : "false");
            }
        } catch (const std::exception &e) {
            std::cerr << "error: euclid.worker.labels has to be an object of key/value strings: " << e.what() << std::endl;
            return 1;
        }
    }
    // From the configuration as well as the command line, for the reason the unit file gives for the
    // endpoint: a master with a self-signed certificate is the ordinary case on a LAN, and trusting
    // it should not need an edit to a unit file that the next package upgrade overwrites.
    if (workerOptions.caCertPath.empty()) {
        workerOptions.caCertPath = Euclid::Core::Configuration::instance().getOr<std::string>("euclid.worker.ca-cert", "");
    }
    if (workerOptions.address.empty()) {
        workerOptions.address = Euclid::Core::Configuration::instance().getOr<std::string>("euclid.worker.address", "");
    }
    // From the configuration too, and only then the built-in default: where a worker keeps its
    // data is the operator's to decide, and the unit file or launchd job is not the place to say
    // so, since an upgrade overwrites it. The packages' configurations name the default anyway.
    if (workerOptions.dataDir.empty()) {
        workerOptions.dataDir = Euclid::Core::Configuration::instance().getOr<std::string>("euclid.worker.data-dir", defaultDataDir());
    }
    if (!workerOptions.caCertPath.empty() && !std::filesystem::exists(workerOptions.caCertPath)) {
        std::cerr << "error: CA certificate '" << workerOptions.caCertPath << "' does not exist" << std::endl;
        return 1;
    }

    Euclid::Worker::WorkerClient worker(workerOptions, *credentials);

    // Retried rather than fatal, for the same reason the configuration is waited for above: on a
    // boot or a restart of the pair the master is seconds away from listening, and the gateway
    // binds its port after the manager's own start - so a worker that gives up on the first refusal
    // is restarted by systemd, refused again, and leaves behind a pair of alarming lines and a
    // rotated log file for each attempt. The local node needed three starts to catch the gateway,
    // and the two that failed are what anybody tailing the log sees.
    //
    // Backed off rather than retried every second, because a master that is genuinely unreachable
    // is worth saying so about at a readable rate: Register() already logs each refusal itself, and
    // at one attempt a second that is two lines a second for as long as it stays down.
    constexpr auto registerBackoffMax = std::chrono::seconds{30};
    // starting: this process runs nothing yet - see WorkerClient::Register().
    for (auto backoff = std::chrono::seconds{1}; !worker.Register(true).has_value();
         backoff = std::min(backoff * 2, registerBackoffMax)) {

        if (g_shutdownRequested) return 0;

        log_warning << "Could not register with the master, retrying in " << backoff.count() << "s";

        // A second at a time, so a stop asked for mid-wait is answered then rather than after the
        // whole backoff - the same reason the tick below is slept this way.
        for (auto slept = std::chrono::seconds{0}; slept < backoff && !g_shutdownRequested; ++slept) {
            std::this_thread::sleep_for(std::chrono::seconds{1});
        }

        if (g_shutdownRequested) return 0;
    }

    log_info << "euclid-wrk " << APP_VERSION << " running, node: " << workerOptions.nodeName
             << ", region: " << workerOptions.region << ", account: " << workerOptions.accountId
             << ", namespace: " << (workerOptions.nameSpace.empty() ? "(all)" : workerOptions.nameSpace)
             << ", endpoint: " << workerOptions.endpoint << ", tick: " << workerOptions.tick.count() << "s";

#if defined(_WIN32)
    // After Register(), not before: the SCM takes SERVICE_RUNNING as "this started successfully",
    // and a worker that cannot reach its master has not. Reported here rather than at the top of
    // the loop so a failed registration is a failed start, which is what shows up in services.msc
    // and in the event log - unless --wait-for-config already said it was running, see the top.
    if (reportServiceStatus && !reportedRunning) updateServiceStatus(SERVICE_RUNNING);
#else
    (void) reportServiceStatus;
#endif

    // What the worker knows between ticks. The lease deadline is the master's figure held locally
    // and compared against a local clock, and it is deliberately not re-asked when a renewal
    // fails: the deadline a worker acts on has to be one it already has, or a worker that cannot
    // reach the master could never learn that it must stop.
    Euclid::Worker::Reconciler::State state;

    // Live application logs, on a connection and a thread of their own - see LogStreamer. After
    // Register(), so the gateway already knows this node when it says who it is.
    Euclid::Worker::LogStreamer logStreamer(workerOptions.endpoint, *credentials, workerOptions.caCertPath, workerOptions.nodeName);
    logStreamer.Start();

    while (!g_shutdownRequested) {

        state.renewed = worker.Renew(state.assigned, state.leaseExpiresAt);

        // What exited since the last tick is given up first, so the decision below sees only what
        // is alive - and holds a crashed slot off rather than restarting it on the spot.
        worker.Reap();
        state.running = worker.Running();
        state.holdOff = worker.HoldOff();

        const auto plan = Euclid::Worker::Reconciler::Decide(state, std::chrono::system_clock::now());
        worker.Apply(plan);

        // Credentials are replaced halfway through their life, on every tick, for the reason the
        // manager does the same for the applications it runs: an instance started an hour ago is
        // holding a token that is about to expire, and rewriting the file is the only thing that
        // can replace it without restarting the process.
        //
        // After Apply, so an instance started on this tick is not asked twice; and not gated on
        // the renewal having succeeded, because an expiring token is a problem whether or not the
        // master answered the last poll - and if it cannot be reached, this fails harmlessly and
        // is tried again next tick with half a lifetime still in hand.
        worker.RefreshCredentials();

        if (plan.leaseLost) {
            // Everything has been stopped. The worker stays up and keeps trying to renew rather
            // than exiting: the master will have re-placed this work, and when contact comes back
            // the next renewal says what - if anything - this node should be running now. Exiting
            // would need something outside to restart it to find that out.
            state.assigned.clear();
        }

        // Interruptible, in whole seconds: a worker asked to stop should not take a tick to
        // notice. Nothing here is sensitive to the granularity - the tick is ten seconds against
        // a forty-five second lease.
        for (auto slept = std::chrono::seconds{0}; slept < workerOptions.tick && !g_shutdownRequested; ++slept) {
            std::this_thread::sleep_for(std::chrono::seconds{1});
        }
    }

    // Asked to stop, which is not the same as having lost the lease: the master has not re-placed
    // this work, so the instances are stopped and reported rather than abandoned. An operator
    // draining a node first is what avoids the gap this leaves.
    log_info << "euclid-wrk stopping, node: " << workerOptions.nodeName;
    logStreamer.Stop();
    worker.StopAll();
    return 0;
}

// RunWorker with whatever escapes it said and turned into an exit code. Without this an exception
// reaches std::terminate, which on Windows is a fast-fail: no message on the console, nothing in
// the log, and only an "Application Error" event with code 0xc0000409 to say it happened at all.
static int RunWorkerReporting(const CliOptions &options, const bool reportServiceStatus) {
    try {
        return RunWorker(options, reportServiceStatus);
    } catch (const std::exception &e) {
        std::cerr << "error: " << e.what() << std::endl;
        log_error << "euclid-wrk stopped by an unexpected error: " << e.what();
        return 1;
    }
}

#if defined(_WIN32)
static void WINAPI serviceMain(DWORD, LPSTR *) {
    g_serviceStatus.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_serviceStatus.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN;

    g_serviceStatusHandle = RegisterServiceCtrlHandlerExA(g_serviceCliOpts->serviceName.c_str(), serviceCtrlHandlerEx, nullptr);
    if (!g_serviceStatusHandle) return;// nothing to report to - the SCM already logged the failure

    updateServiceStatus(SERVICE_START_PENDING, NO_ERROR, 30000);
    const int rc = RunWorkerReporting(*g_serviceCliOpts, true);

    // rc goes into dwServiceSpecificExitCode, or the event log reports every failure as "terminated
    // with the following service-specific error: The operation completed successfully" - which is
    // what an unset field formats to, and which says nothing about what went wrong. The early exits
    // worth recognising there are exactly the ones that happen before there is a log file: a
    // configuration that will not load, a jwt-secret that must not be here, no credentials, no
    // endpoint, a master that cannot be reached. All of them return 1 and write to a stderr no
    // service has.
    updateServiceStatus(SERVICE_STOPPED,
                        rc == 0 ? static_cast<DWORD>(NO_ERROR) : static_cast<DWORD>(ERROR_SERVICE_SPECIFIC_ERROR),
                        0,
                        static_cast<DWORD>(rc));
}
#endif

// ── Entry point ───────────────────────────────────────────
int main(const int argc, char **argv) {

    po::options_description options("euclid-wrk options");
    options.add_options()
            ("help,h", "show this help")
            ("version,v", "show the version and exit")
            ("endpoint,e", po::value<std::string>(), "gateway to reach euclid through, e.g. https://euclid.example:5566")
            ("node,n", po::value<std::string>(), "what this node calls itself; defaults to the host name")
            ("region", po::value<std::string>(), "region this node serves; defaults to the one its credentials name")
            ("account-id", po::value<std::string>(), "account this node serves; defaults to the one its credentials name")
            ("namespace", po::value<std::string>(), "namespace this node serves, or '*' for all of the account's; defaults to the one its credentials name. With --setup, a comma-separated list: one worker each")
            ("label,l", po::value<std::vector<std::string> >()->composing(), "a placement label, key=value; repeatable")
            ("data-dir,d", po::value<std::string>(), (std::string("where artifacts, credentials and logs go; defaults to ") + defaultDataDir()).c_str())
            ("tick,t", po::value<long>()->default_value(10), "seconds between renewals")
            ("ca-cert", po::value<std::string>()->default_value(""), "a CA certificate to trust in addition to the system store")
            ("address,a", po::value<std::string>(), "IP address to report for this node; defaults to the one the master is reached from")
            ("credentials", po::value<std::string>()->default_value(""), "credentials file to read instead of the invoking user's own")
            ("wait-for-config", "wait for the configuration file and the credentials it names to exist, rather than fail")
            ("config,c", po::value<std::string>()->default_value(""), "configuration file");

    po::options_description setupOptions("setup options");
    setupOptions.add_options()
            ("setup", "write a configuration per --namespace (and on Windows register a service for each further one), then exit")
            ("ports", po::value<std::string>(), "with --setup: the port range the workers split between them; default 9000-9999")
            ("memory-reserve-mb", po::value<long>(), "with --setup: euclid.worker.memory-reserve-mb for every worker; by default shared out when there are several")
            ("force", "with --setup: overwrite configurations that serve another namespace or account")
            ("no-start", "with --setup: register the services without starting them")
            ("dry-run", "with --setup: print what would be written and change nothing");
    options.add(setupOptions);

#if defined(_WIN32)
    options.add_options()
            ("install", "register this executable as a Windows service and exit")
            ("uninstall", "stop and remove the Windows service and exit")
            ("service-name", po::value<std::string>()->default_value(Euclid::Worker::Service::Name), "the Windows service to install, remove or run as; 'euclid-wrk-<name>' for a further worker on this host")
            ("foreground", "run as an ordinary console process instead of under the Service Control Manager");
#endif

    po::variables_map vm;
    try {
        po::store(po::command_line_parser(argc, argv).options(options).run(), vm);
        po::notify(vm);
    } catch (const po::error &ex) {
        std::cerr << "error: " << ex.what() << "\n\n"
                  << options << std::endl;
        return 2;
    }

    if (vm.contains("help")) {
        std::cout << options << std::endl;
        return 0;
    }

    // The same string this reports to the master on register-node, so "eap list-nodes" saying a
    // node is on one version can be checked against the binary on that host - which is the question
    // worth asking when workers on different machines are upgraded at different times.
    if (vm.contains("version")) {
        std::cout << "euclid-wrk version " << APP_VERSION << std::endl;
        return 0;
    }

    CliOptions cliOptions;
    cliOptions.configFile = vm["config"].as<std::string>();
    cliOptions.credentialsFile = vm["credentials"].as<std::string>();
    cliOptions.waitForConfig = vm.contains("wait-for-config");
    if (vm.contains("endpoint")) cliOptions.worker.endpoint = vm["endpoint"].as<std::string>();
    if (vm.contains("node")) cliOptions.worker.nodeName = vm["node"].as<std::string>();
    if (vm.contains("region")) cliOptions.worker.region = vm["region"].as<std::string>();
    if (vm.contains("account-id")) cliOptions.worker.accountId = vm["account-id"].as<std::string>();
    if (vm.contains("namespace")) cliOptions.worker.nameSpace = vm["namespace"].as<std::string>();
    if (vm.contains("data-dir")) cliOptions.worker.dataDir = vm["data-dir"].as<std::string>();
    cliOptions.worker.tick = std::chrono::seconds{std::max(1L, vm["tick"].as<long>())};
    cliOptions.worker.caCertPath = vm["ca-cert"].as<std::string>();
    if (vm.contains("address")) cliOptions.worker.address = vm["address"].as<std::string>();
    if (vm.contains("label")) cliOptions.worker.labels = parseLabels(vm["label"].as<std::vector<std::string> >());

    if (vm.contains("setup")) {
#if defined(_WIN32)
        if (vm.contains("install") || vm.contains("uninstall")) {
            std::cerr << "error: --setup registers the services itself and cannot be combined with --install or --uninstall" << std::endl;
            return 2;
        }
#endif
        return RunSetupLogged(vm, cliOptions);
    }

#if defined(_WIN32)
    cliOptions.install = vm.contains("install");
    cliOptions.uninstall = vm.contains("uninstall");
    cliOptions.foreground = vm.contains("foreground");

    if (cliOptions.install && cliOptions.uninstall) {
        std::cerr << "error: --install and --uninstall are mutually exclusive" << std::endl;
        return 2;
    }

    cliOptions.serviceName = vm["service-name"].as<std::string>();
    if (const std::string reason = Euclid::Worker::Service::InvalidNameReason(cliOptions.serviceName); !reason.empty()) {
        std::cerr << "error: " << reason << std::endl;
        return 2;
    }

    if (cliOptions.install) {
        // Without a configuration of its own a further worker would be the same node as the first
        // one, renewing the same lease and running the same applications a second time.
        if (cliOptions.configFile.empty() && cliOptions.serviceName != Euclid::Worker::Service::Name) {
            std::cerr << "error: --install --service-name " << cliOptions.serviceName << " needs a --config of its own" << std::endl;
            return 2;
        }
        std::string startError;
        if (const std::string error = Euclid::Worker::Service::Install(cliOptions.serviceName, cliOptions.configFile, cliOptions.credentialsFile,
                                                                       cliOptions.worker.dataDir, startError);
            !error.empty()) {
            std::cerr << "Failed to install the " << cliOptions.serviceName << " service: " << error << "\n";
            return 1;
        }
        if (!startError.empty()) {
            std::cout << "Service '" << cliOptions.serviceName << "' installed (start type: automatic), but it did not start: " << startError << "\n"
                      << "Start it with 'sc start " << cliOptions.serviceName << "' or from services.msc.\n";
            return 0;
        }
        std::cout << "Service '" << cliOptions.serviceName << "' installed and started (start type: automatic).\n"
                     "Until it has credentials it waits for them: log in as this node's principal\n"
                     "with 'euclid-cli eam login'";
        if (!cliOptions.credentialsFile.empty()) std::cout << " and copy the file to\n  " << cliOptions.credentialsFile;
        std::cout << ".\nIt picks them up within a second; nothing has to be restarted.\n";
        return 0;
    }

    if (cliOptions.uninstall) {
        if (const std::string error = Euclid::Worker::Service::Uninstall(cliOptions.serviceName); !error.empty()) {
            std::cerr << "Failed to remove the " << cliOptions.serviceName << " service: " << error << "\n";
            return 1;
        }
        std::cout << "Service '" << cliOptions.serviceName << "' stopped and removed.\n";
        return 0;
    }

    SetConsoleCtrlHandler(consoleHandler, TRUE);

    if (!cliOptions.foreground) {
        // Populated before StartServiceCtrlDispatcherA, since serviceMain has no other way to
        // reach the options this process was actually invoked with.
        g_serviceCliOpts = &cliOptions;

        SERVICE_TABLE_ENTRYA table[] = {
                {cliOptions.serviceName.data(), serviceMain},
                {nullptr, nullptr}
        };
        if (!StartServiceCtrlDispatcherA(table)) {
            if (GetLastError() == ERROR_FAILED_SERVICE_CONTROLLER_CONNECT) {
                std::cerr << "euclid-wrk is not running under the Service Control Manager.\n"
                             "Use --foreground to run it as an ordinary console process, or start\n"
                             "the installed service instead: sc start euclid-wrk\n";
            } else {
                std::cerr << "StartServiceCtrlDispatcher failed (error " << GetLastError() << ")\n";
            }
            return 1;
        }
        return 0;
    }
#else
    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);
#endif

    return RunWorkerReporting(cliOptions, false);
}
