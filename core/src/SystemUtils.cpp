// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//
// Created by vogje01 on 12/11/2022.
//

#include <../include/euclid/core/SystemUtils.h>
#ifdef _WIN32
#include <windows.h>    // GetEnvironmentVariable, GetSystemTimes, GlobalMemoryStatusEx
#include <pdh.h>        // PdhOpenQuery/PdhAddEnglishCounter - the performance counter API
#include <pdhmsg.h>     // PDH_CSTATUS_VALID_DATA
#include <psapi.h>      // GetProcessMemoryInfo
#include <iphlpapi.h>   // GetAdaptersAddresses
#else
#include <unistd.h>     // getuid
#include <pwd.h>        // getpwuid_r
#include <sys/types.h>  // uid_t
#include <ifaddrs.h>    // getifaddrs
#include <net/if.h>     // IFF_UP
#include <netinet/in.h> // sockaddr_in, sockaddr_in6
#endif
#ifdef __APPLE__
#include <sys/sysctl.h> // sysctlbyname
#endif
#include <algorithm>
#include <cstdint>
#include <limits>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <ranges>
#include <set>
#include <sstream>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/udp.hpp>
#include <stdexcept>
#include <string>

namespace Euclid::Core {

    std::string SystemUtils::GetCurrentWorkingDir() {
        return boost::filesystem::current_path().string();
    }

    std::string SystemUtils::GetHomeDir() {

#ifdef _WIN32
        // Use WinAPI — handles unicode, no manual buffer management
        char buffer[MAX_PATH];
        DWORD len = GetEnvironmentVariableA("USERPROFILE", buffer, MAX_PATH);
        if (len == 0 || len > MAX_PATH) {
            // Fallback: HOMEDRIVE + HOMEPATH
            char drive[64], path[MAX_PATH];
            GetEnvironmentVariableA("HOMEDRIVE", drive, sizeof(drive));
            GetEnvironmentVariableA("HOMEPATH", path, sizeof(path));
            return std::string(drive) + std::string(path);
        }
        return std::string(buffer, len);

#else

        // Try $HOME environment variable first (single call, no race)
        if (const char *home = getenv("HOME"); home && *home != '\0') return {home};

        // 2. Fall back to passwd entry — use thread-safe getpwuid_r
        const uid_t uid = getuid();
        const long bufSize = sysconf(_SC_GETPW_R_SIZE_MAX);
        const std::size_t size = (bufSize > 0) ? static_cast<std::size_t>(bufSize) : 4096;

        std::string buf(size, '\0');
        passwd pwd{};
        passwd *result = nullptr;

        if (const int rc = getpwuid_r(uid, &pwd, buf.data(), buf.size(), &result); rc != 0) {
            throw std::runtime_error("getpwuid_r failed: " + std::string(strerror(rc)));
        }
        if (result == nullptr) throw std::runtime_error("No passwd entry for uid " + std::to_string(uid));

        return {result->pw_dir};
#endif
    }

    std::string SystemUtils::GetRootDir() {
        const boost::filesystem::path path;
        return path.root_directory().string();
    }

    std::string SystemUtils::GetHostName() {
        return boost::asio::ip::host_name();
    }

    std::string SystemUtils::GetOperatingSystem() {
#if defined(_WIN32)
        return "windows";
#elif defined(__APPLE__)
        return "macos";
#elif defined(__linux__)
        return "linux";
#else
        return "unknown";
#endif
    }

    std::optional<std::string> SystemUtils::GetOutboundAddress(const std::string &host, const std::string &port) {
        try {
            boost::asio::io_context ioc;
            boost::asio::ip::udp::resolver resolver(ioc);
            for (const auto &entry: resolver.resolve(host, port)) {
                boost::system::error_code ec;
                boost::asio::ip::udp::socket socket(ioc);
                socket.connect(entry.endpoint(), ec);
                if (ec) continue;
                const auto local = socket.local_endpoint(ec);
                if (!ec && !local.address().is_unspecified()) return local.address().to_string();
            }
        } catch (const std::exception &e) {
            log_debug << "Could not determine the outbound address, host: " << host << ", error: " << e.what();
        }
        return std::nullopt;
    }

    std::vector<std::string> SystemUtils::GetLocalAddresses() {

        std::vector<boost::asio::ip::address> addresses;

        // One place for what both platforms hand back as a sockaddr, so the two listings below only
        // have to say how they walk their interfaces.
        const auto add = [&addresses](const sockaddr *socketAddress) {
            if (socketAddress == nullptr) return;
            if (socketAddress->sa_family == AF_INET) {
                boost::asio::ip::address_v4::bytes_type bytes;
                std::memcpy(bytes.data(), &reinterpret_cast<const sockaddr_in *>(socketAddress)->sin_addr, bytes.size());
                addresses.emplace_back(boost::asio::ip::make_address_v4(bytes));
            } else if (socketAddress->sa_family == AF_INET6) {
                boost::asio::ip::address_v6::bytes_type bytes;
                std::memcpy(bytes.data(), &reinterpret_cast<const sockaddr_in6 *>(socketAddress)->sin6_addr, bytes.size());
                addresses.emplace_back(boost::asio::ip::make_address_v6(bytes));
            }
        };

#ifdef _WIN32
        // Sized by asking: the first call fails with the size it needs. Asked twice more at most,
        // since an adapter can appear between the two calls.
        ULONG size = 16 * 1024;
        std::vector<unsigned char> buffer;
        ULONG result = ERROR_BUFFER_OVERFLOW;
        for (int attempt = 0; attempt < 3 && result == ERROR_BUFFER_OVERFLOW; ++attempt) {
            buffer.resize(size);
            result = GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                          nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES *>(buffer.data()), &size);
        }
        if (result != NO_ERROR) {
            log_debug << "Could not list the network adapters, error: " << result;
            return {};
        }
        for (auto *adapter = reinterpret_cast<IP_ADAPTER_ADDRESSES *>(buffer.data()); adapter != nullptr; adapter = adapter->Next) {
            if (adapter->OperStatus != IfOperStatusUp) continue;
            for (auto *unicast = adapter->FirstUnicastAddress; unicast != nullptr; unicast = unicast->Next) {
                add(unicast->Address.lpSockaddr);
            }
        }
#else
        ifaddrs *interfaces = nullptr;
        if (getifaddrs(&interfaces) != 0) {
            log_debug << "Could not list the network interfaces, error: " << std::strerror(errno);
            return {};
        }
        for (const auto *entry = interfaces; entry != nullptr; entry = entry->ifa_next) {
            if ((entry->ifa_flags & IFF_UP) == 0) continue;
            add(entry->ifa_addr);
        }
        freeifaddrs(interfaces);
#endif

        std::erase_if(addresses, [](const boost::asio::ip::address &address) {
            return address.is_loopback() || address.is_unspecified() || (address.is_v6() && address.to_v6().is_link_local());
        });

        // IPv4 first, because that is what a person types into a URL and what reads first in a
        // certificate's list of names; and each address once, since an interface may carry the
        // same one under several adapters.
        std::ranges::stable_sort(addresses, [](const auto &a, const auto &b) { return a.is_v4() && !b.is_v4(); });
        std::vector<std::string> names;
        for (const auto &address: addresses) {
            if (auto text = address.to_string(); std::ranges::find(names, text) == names.end()) names.push_back(std::move(text));
        }
        return names;
    }

    std::string SystemUtils::GetArchitecture() {
#if defined(__x86_64__) || defined(_M_X64)
        return "x86_64";
#elif defined(__aarch64__) || defined(_M_ARM64)
        return "aarch64";
#elif defined(__arm__) || defined(_M_ARM)
        return "arm";
#elif defined(__i386__) || defined(_M_IX86)
        return "x86";
#elif defined(__riscv) && __riscv_xlen == 64
        return "riscv64";
#else
        return "unknown";
#endif
    }

    //
    // int SystemUtils::GetRandomPort() {
    //     return RandomUtils::NextInt(RANDOM_PORT_MIN, RANDOM_PORT_MAX);
    // }

    int SystemUtils::GetPid() {
#ifdef WIN32
        return _getpid();
#else
        return getpid();
#endif
    }

    std::string SystemUtils::QuoteCommandLineArg(const std::string &arg) {

        // The CommandLineToArgvW convention: only quote when quoting is needed, and double up the
        // backslashes that immediately precede either a literal quote or the closing quote, so the
        // child's own argv parser recovers exactly the bytes that went in.
        if (!arg.empty() && arg.find_first_of(" \t\n\v\"") == std::string::npos) {
            return arg;
        }

        std::string result = "\"";
        for (auto it = arg.begin();; ++it) {

            unsigned backslashes = 0;
            while (it != arg.end() && *it == '\\') {
                ++it;
                ++backslashes;
            }

            if (it == arg.end()) {
                // Before the closing quote, so doubled: otherwise the last one escapes that quote
                // and runs this argument into the next. This is the case a Windows path ending in
                // a separator hits.
                result.append(backslashes * 2, '\\');
                break;
            }

            if (*it == '"') {
                // 2n+1 so the child reads n backslashes and a literal quote, rather than n-ish
                // backslashes and a quote that closes the argument.
                result.append(backslashes * 2 + 1, '\\');
                result.push_back('"');
            } else {
                // Not touching a quote, so left exactly as written - doubling these
                // unconditionally would change every Windows path that needed quoting for a space.
                result.append(backslashes, '\\');
                result.push_back(*it);
            }
        }
        result.push_back('"');
        return result;
    }

    std::string SystemUtils::GetInstanceTempDir(const std::string &baseDir) {
        const std::string path = baseDir + "/" + std::to_string(GetPid());
        boost::system::error_code ec;
        boost::filesystem::create_directories(path, ec);
        if (ec) log_warning << "Could not create instance temp dir, path: " << path << ", error: " << ec.message();
        return path;
    }

    int SystemUtils::GetNextFreePort() {
        sockaddr_in sin{};
        constexpr int port = 0;

        const int s = socket(AF_INET, SOCK_STREAM, 0);
        if (s == -1) return -1;

        sin.sin_port = htons(port);
        sin.sin_addr.s_addr = 0;
        sin.sin_addr.s_addr = INADDR_ANY;
        sin.sin_family = AF_INET;

        if (bind(s, reinterpret_cast<sockaddr *>(&sin), sizeof(sockaddr_in)) == -1) {
            if (errno == EADDRINUSE)
                log_error << "Port in use";
            return -1;
        }
        socklen_t len = sizeof(sin);
        if (getsockname(s, reinterpret_cast<sockaddr *>(&sin), &len) != -1) {
#ifdef _WIN32
            closesocket(s);
#else
            shutdown(s, SHUT_RDWR);
            close(s);
#endif
            return ntohs(sin.sin_port);
        }
        return -1;
    }

    int SystemUtils::GetNumberOfCores() {
        return static_cast<int>(boost::thread::hardware_concurrency());
    }

    std::optional<double> SystemUtils::ReadSystemMemoryUsagePercent() {
#ifdef __linux__
        std::ifstream meminfo("/proc/meminfo");
        if (!meminfo.is_open()) return std::nullopt;

        unsigned long long totalKb = 0;
        unsigned long long availableKb = 0;
        std::string line;
        while (std::getline(meminfo, line)) {
            std::istringstream iss(line);
            std::string label;
            unsigned long long value = 0;
            iss >> label >> value;
            if (!iss) continue;
            if (label == "MemTotal:") totalKb = value;
            else if (label == "MemAvailable:") availableKb = value;
            // Both are near the top of the file; nothing after them is needed.
            if (totalKb > 0 && availableKb > 0) break;
        }

        // MemAvailable has been in /proc/meminfo since Linux 3.14. Without it there is no honest
        // answer here - MemFree counts the page cache as used, which reads as a machine at 90%
        // when it is idle - so this reports nothing rather than something misleading.
        if (totalKb == 0 || availableKb == 0) return std::nullopt;

        const auto used = totalKb > availableKb ? totalKb - availableKb : 0;
        return 100.0 * static_cast<double>(used) / static_cast<double>(totalKb);
#elif defined(_WIN32)
        // The same two figures the Memory counter set reports - "\Memory\Available Bytes" against
        // the machine's installed physical memory - read through GlobalMemoryStatusEx rather than
        // PDH because that is where PDH itself gets them, and this way there is no query to open.
        //
        // ullAvailPhys is Windows' MemAvailable: what can be handed out without paging, standby
        // pages included. Subtracting it is the same arithmetic as the Linux branch above, and it
        // is right for the same reason - the cache is not "used".
        MEMORYSTATUSEX status{};
        status.dwLength = sizeof(status);
        if (!GlobalMemoryStatusEx(&status) || status.ullTotalPhys == 0) return std::nullopt;

        const auto used = status.ullTotalPhys > status.ullAvailPhys ? status.ullTotalPhys - status.ullAvailPhys : 0;
        return 100.0 * static_cast<double>(used) / static_cast<double>(status.ullTotalPhys);
#else
        return std::nullopt;
#endif
    }

    std::optional<long> SystemUtils::ReadSystemMemoryTotalMb() {
#ifdef __linux__
        std::ifstream meminfo("/proc/meminfo");
        std::string label;
        unsigned long long value = 0;
        while (meminfo >> label >> value) {
            if (label == "MemTotal:") return value > 0 ? std::optional<long>(static_cast<long>(value / 1024)) : std::nullopt;
            meminfo.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
        }
        return std::nullopt;
#elif defined(_WIN32)
        MEMORYSTATUSEX status{};
        status.dwLength = sizeof(status);
        if (!GlobalMemoryStatusEx(&status) || status.ullTotalPhys == 0) return std::nullopt;
        return static_cast<long>(status.ullTotalPhys / (1024ULL * 1024ULL));
#elif defined(__APPLE__)
        std::uint64_t bytes = 0;
        std::size_t size = sizeof(bytes);
        if (sysctlbyname("hw.memsize", &bytes, &size, nullptr, 0) != 0 || bytes == 0) return std::nullopt;
        return static_cast<long>(bytes / (1024ULL * 1024ULL));
#else
        return std::nullopt;
#endif
    }

    std::optional<double> SystemUtils::CpuUsagePercent(const CpuTimes &previous, const CpuTimes &current) {

        // Unsigned, and the counters only go up - but a reading taken across a suspend, or from a
        // host whose /proc was re-read after a counter wrap, can come back lower. Subtracting then
        // would give an enormous positive number rather than a negative one, so it is refused
        // rather than reported.
        if (current.total <= previous.total || current.idle < previous.idle) return std::nullopt;

        const auto totalDelta = current.total - previous.total;
        const auto idleDelta = current.idle - previous.idle;
        if (idleDelta > totalDelta) return std::nullopt;

        return 100.0 * static_cast<double>(totalDelta - idleDelta) / static_cast<double>(totalDelta);
    }

    std::optional<SystemUtils::CpuTimes> SystemUtils::ReadCpuTimes() {
#ifdef __linux__
        std::ifstream stat("/proc/stat");
        if (!stat.is_open()) return std::nullopt;

        std::string line;
        if (!std::getline(stat, line)) return std::nullopt;

        std::istringstream iss(line);
        std::string label;
        unsigned long long user, nice, system, idle, iowait, irq, softirq, steal;
        iss >> label >> user >> nice >> system >> idle >> iowait >> irq >> softirq >> steal;
        if (!iss || label != "cpu") return std::nullopt;

        CpuTimes times;
        times.idle = idle + iowait;
        times.total = user + nice + system + idle + iowait + irq + softirq + steal;
        return times;
#elif defined(_WIN32)
        // GetSystemTimes rather than a PDH "% Processor Time" query, although both answer the same
        // question: these are the cumulative counters that PDH computes that percentage from, and
        // cumulative is what this function has to return. A PDH query reports usage since its own
        // previous collect, and there are two independent callers here polling on their own
        // schedules (EmoServer and HttpActionServer, each keeping its own previous reading) - one
        // shared query would hand each of them the other's interval. See the header.
        FILETIME idleTime{}, kernelTime{}, userTime{};
        if (!GetSystemTimes(&idleTime, &kernelTime, &userTime)) return std::nullopt;

        // 100-nanosecond intervals since boot, split across two 32-bit halves. Not jiffies, but
        // nothing downstream cares: every caller takes a ratio of two deltas.
        const auto ticks = [](const FILETIME &fileTime) {
            return static_cast<unsigned long long>(fileTime.dwHighDateTime) << 32 | fileTime.dwLowDateTime;
        };

        CpuTimes times;
        times.idle = ticks(idleTime);
        // Kernel time already includes idle time on Windows, so this is the whole of it - adding
        // idle again would inflate the denominator and read as a machine half as busy as it is.
        times.total = ticks(kernelTime) + ticks(userTime);
        return times;
#else
        return std::nullopt;
#endif
    }

    std::optional<SystemUtils::LoadAverage> SystemUtils::ReadLoadAverage() {
#ifdef __linux__
        std::ifstream loadavg("/proc/loadavg");
        if (!loadavg.is_open()) return std::nullopt;

        // "0.45 0.62 0.71 2/1483 29174" - the three averages, then running/total tasks and the
        // last pid. Only the first three are read; the rest are a different question.
        LoadAverage load;
        loadavg >> load.oneMinute >> load.fiveMinutes >> load.fifteenMinutes;
        if (!loadavg) return std::nullopt;

        // Reported with the averages rather than left to the caller, because a load average means
        // nothing without it - see LoadAverage. Zero rather than one when the count is unknown, so
        // a caller dividing by it has something obviously wrong to notice rather than a figure
        // that looks plausible and is out by the width of the machine.
        const auto processors = sysconf(_SC_NPROCESSORS_ONLN);
        load.cpuCount = processors > 0 ? static_cast<long>(processors) : 0;

        return load;
#else
        return std::nullopt;
#endif
    }

    std::optional<SystemUtils::ProcessorQueue> SystemUtils::ReadProcessorQueueLength() {
#ifdef _WIN32
        // The one figure here that genuinely needs PDH: the kernel exposes no call for it, and
        // "\System\Processor Queue Length" is the counter Windows keeps instead of a load average.
        PDH_HQUERY query = nullptr;
        if (PdhOpenQueryA(nullptr, 0, &query) != ERROR_SUCCESS) return std::nullopt;

        // Every path out of here closes the query, including the failures below. A leaked PDH query
        // is a leaked handle on a collector that runs once a minute forever.
        struct QueryGuard {
            PDH_HQUERY handle;
            ~QueryGuard() {
                if (handle) PdhCloseQuery(handle);
            }
        } guard{query};

        // The English name, via PdhAddEnglishCounter rather than PdhAddCounter: counter paths are
        // localised, so "\System\Processor Queue Length" does not exist on a German or Japanese
        // Windows and PdhAddCounter would fail there with PDH_CSTATUS_NO_COUNTER. The English
        // variant looks up the counter by index and works whatever the display language is.
        PDH_HCOUNTER counter = nullptr;
        if (PdhAddEnglishCounterA(query, "\\System\\Processor Queue Length", 0, &counter) != ERROR_SUCCESS) return std::nullopt;

        // One collect is enough, unlike a rate counter: this is an instantaneous count of threads
        // waiting, so there is no interval to divide by and nothing to prime.
        if (PdhCollectQueryData(query) != ERROR_SUCCESS) return std::nullopt;

        PDH_FMT_COUNTERVALUE value{};
        if (PdhGetFormattedCounterValue(counter, PDH_FMT_DOUBLE, nullptr, &value) != ERROR_SUCCESS) return std::nullopt;
        if (value.CStatus != PDH_CSTATUS_VALID_DATA && value.CStatus != PDH_CSTATUS_NEW_DATA) return std::nullopt;

        ProcessorQueue queue;
        queue.queueLength = value.doubleValue;

        // GetActiveProcessorCount over all groups rather than GetNumberOfCores(): a host with more
        // than 64 processors is split into groups, and the per-group figure would make a busy
        // machine read as a desperate one. Zero when unknown, same as ReadLoadAverage().
        const auto processors = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
        queue.cpuCount = processors > 0 ? static_cast<long>(processors) : 0;

        return queue;
#else
        return std::nullopt;
#endif
    }

    double SystemUtils::InstantaneousLoad(const double queueLength, const double cpuUsagePercent, const long cpuCount) {
        const auto busy = std::clamp(cpuUsagePercent, 0.0, 100.0) / 100.0 * static_cast<double>(std::max(0L, cpuCount));
        return std::max(0.0, queueLength) + busy;
    }

    double SystemUtils::DampedLoad(const std::optional<double> previous, const double instantaneous,
                                   const std::chrono::duration<double> elapsed) {
        if (!previous.has_value() || elapsed.count() <= 0.0) return previous.value_or(instantaneous);

        // The kernel's EXP_1 is exp(-5s/60s) applied every five seconds; this is the same curve
        // evaluated at whatever interval actually passed.
        const auto decay = std::exp(-elapsed.count() / 60.0);
        return *previous * decay + instantaneous * (1.0 - decay);
    }

    std::optional<SystemUtils::MemoryUsage> SystemUtils::ReadMemoryUsage() {
#ifdef __linux__
        std::ifstream status("/proc/self/status");
        if (!status.is_open()) return std::nullopt;

        unsigned long long vmRssKb = 0, vmSizeKb = 0;
        bool haveRss = false, haveSize = false;
        std::string line;
        while ((!haveRss || !haveSize) && std::getline(status, line)) {
            std::istringstream iss(line);
            std::string label;
            unsigned long long value;
            iss >> label >> value;
            if (label == "VmRSS:") {
                vmRssKb = value;
                haveRss = true;
            } else if (label == "VmSize:") {
                vmSizeKb = value;
                haveSize = true;
            }
        }
        if (!haveRss || !haveSize) return std::nullopt;

        std::ifstream meminfo("/proc/meminfo");
        if (!meminfo.is_open()) return std::nullopt;

        unsigned long long memTotalKb = 0;
        while (std::getline(meminfo, line)) {
            std::istringstream iss(line);
            std::string label;
            unsigned long long value;
            iss >> label >> value;
            if (label == "MemTotal:") {
                memTotalKb = value;
                break;
            }
        }
        if (memTotalKb == 0) return std::nullopt;

        MemoryUsage usage;
        usage.realMb = static_cast<double>(vmRssKb) / 1024.0;
        usage.virtualMb = static_cast<double>(vmSizeKb) / 1024.0;
        usage.percentOfTotal = 100.0 * static_cast<double>(vmRssKb) / static_cast<double>(memTotalKb);
        return usage;
#elif defined(_WIN32)
        // The Process counter set's two sizes for this process, from GetProcessMemoryInfo rather
        // than a per-process PDH query - a PDH instance path is "\Process(euclid-mon#2)\...", where
        // the "#2" is assigned by enumeration order and moves when another instance of the same
        // module exits. A pool that scales would silently start reporting a sibling's memory.
        PROCESS_MEMORY_COUNTERS_EX counters{};
        counters.cb = sizeof(counters);
        if (!GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&counters), sizeof(counters))) {
            return std::nullopt;
        }

        MEMORYSTATUSEX status{};
        status.dwLength = sizeof(status);
        if (!GlobalMemoryStatusEx(&status) || status.ullTotalPhys == 0) return std::nullopt;

        MemoryUsage usage;
        // WorkingSetSize is "\Process\Working Set", the resident pages - VmRSS, and the same figure
        // the task manager's "memory" column shows.
        usage.realMb = static_cast<double>(counters.WorkingSetSize) / (1024.0 * 1024.0);
        // PrivateUsage is "\Process\Private Bytes", the commit charge. Reported as the virtual
        // figure deliberately: Windows' literal VmSize equivalent counts every reservation the
        // address space holds, which on a 64-bit process is a number in the terabytes and says
        // nothing about the process. Committed memory is what VmSize is watched for.
        usage.virtualMb = static_cast<double>(counters.PrivateUsage) / (1024.0 * 1024.0);
        usage.percentOfTotal = 100.0 * static_cast<double>(counters.WorkingSetSize) / static_cast<double>(status.ullTotalPhys);
        return usage;
#else
        return std::nullopt;
#endif
    }

    std::map<int, SystemUtils::ProcessUsage> SystemUtils::ReadProcessGroupUsage([[maybe_unused]] const std::vector<int> &groups) {

        std::map<int, ProcessUsage> usage;
#ifdef __linux__
        if (groups.empty()) return usage;

        const std::set<int> wanted(groups.begin(), groups.end());
        const auto pageSize = sysconf(_SC_PAGESIZE);

        std::error_code ec;
        for (const auto &entry: std::filesystem::directory_iterator("/proc", ec)) {
            const auto name = entry.path().filename().string();
            if (name.empty() || !std::ranges::all_of(name, [](const char c) { return c >= '0' && c <= '9'; })) continue;

            // A process can exit between the listing and the read; it is simply not counted.
            std::ifstream statFile(entry.path() / "stat");
            std::string line;
            if (!statFile.is_open() || !std::getline(statFile, line)) continue;

            // "pid (comm) state ppid pgrp ..." - the command name is in parentheses and may itself
            // contain spaces and parentheses, so the fields are counted from the last ')' rather
            // than from the start of the line.
            const auto close = line.rfind(')');
            if (close == std::string::npos) continue;
            std::istringstream fields(line.substr(close + 1));

            // Fields 3 to 17 of proc(5): state ppid pgrp session tty_nr tpgid flags minflt cminflt
            // majflt cmajflt utime stime cutime cstime.
            std::string state;
            long long ppid = 0, pgrp = 0, skip = 0;
            unsigned long long utime = 0, stime = 0;
            long long cutime = 0, cstime = 0;
            fields >> state >> ppid >> pgrp;
            if (!fields || !wanted.contains(static_cast<int>(pgrp))) continue;
            for (int i = 0; i < 8; ++i) fields >> skip;// session .. cmajflt
            fields >> utime >> stime >> cutime >> cstime;
            if (!fields) continue;

            // The sizes from statm rather than from stat's own vsize and rss fields. stat's rss is
            // the kernel's cheap reading of a per-CPU counter and can lag far behind: a process
            // forked a moment ago reads 0 there while status and statm say 872 kB. statm sums the
            // counter exactly, as status does, and is one line of two numbers to parse - size and
            // resident, both in pages.
            std::ifstream statmFile(entry.path() / "statm");
            unsigned long long sizePages = 0, residentPages = 0;
            if (!(statmFile >> sizePages >> residentPages)) continue;

            auto &group = usage[static_cast<int>(pgrp)];
            group.cpuTime += utime + stime + static_cast<unsigned long long>(std::max(0LL, cutime) + std::max(0LL, cstime));
            group.realMb += static_cast<double>(residentPages) * static_cast<double>(pageSize) / (1024.0 * 1024.0);
            group.virtualMb += static_cast<double>(sizePages) * static_cast<double>(pageSize) / (1024.0 * 1024.0);
        }

        // MemTotal once for all of them, for the percentage - see ReadMemoryUsage().
        if (!usage.empty()) {
            std::ifstream meminfo("/proc/meminfo");
            std::string line;
            unsigned long long memTotalKb = 0;
            while (std::getline(meminfo, line)) {
                std::istringstream iss(line);
                std::string label;
                unsigned long long value = 0;
                iss >> label >> value;
                if (label == "MemTotal:") {
                    memTotalKb = value;
                    break;
                }
            }
            if (memTotalKb > 0) {
                for (auto &group: usage | std::views::values) {
                    group.percentOfTotal = 100.0 * group.realMb * 1024.0 / static_cast<double>(memTotalKb);
                }
            }
        }
#endif
        return usage;
    }

    std::optional<SystemUtils::ProcessUsage> SystemUtils::ReadProcessUsage(void *processHandle) {
#ifdef _WIN32
        if (processHandle == nullptr) return std::nullopt;
        const auto handle = static_cast<HANDLE>(processHandle);

        // The same 100-nanosecond unit GetSystemTimes() counts in, which is what ReadCpuTimes()
        // returns on Windows - so the ratio ProcessCpuUsagePercent() takes is unit-free.
        FILETIME created{}, exited{}, kernelTime{}, userTime{};
        if (!GetProcessTimes(handle, &created, &exited, &kernelTime, &userTime)) return std::nullopt;
        const auto ticks = [](const FILETIME &fileTime) {
            return static_cast<unsigned long long>(fileTime.dwHighDateTime) << 32 | fileTime.dwLowDateTime;
        };

        // The same two sizes ReadMemoryUsage() reports for this process, for the same reasons.
        PROCESS_MEMORY_COUNTERS_EX counters{};
        counters.cb = sizeof(counters);
        if (!GetProcessMemoryInfo(handle, reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&counters), sizeof(counters))) return std::nullopt;

        MEMORYSTATUSEX status{};
        status.dwLength = sizeof(status);
        if (!GlobalMemoryStatusEx(&status) || status.ullTotalPhys == 0) return std::nullopt;

        ProcessUsage usage;
        usage.cpuTime = ticks(kernelTime) + ticks(userTime);
        usage.realMb = static_cast<double>(counters.WorkingSetSize) / (1024.0 * 1024.0);
        usage.virtualMb = static_cast<double>(counters.PrivateUsage) / (1024.0 * 1024.0);
        usage.percentOfTotal = 100.0 * static_cast<double>(counters.WorkingSetSize) / static_cast<double>(status.ullTotalPhys);
        return usage;
#else
        (void) processHandle;
        return std::nullopt;
#endif
    }

    std::optional<unsigned long long> SystemUtils::ReadProcessCpuTime() {
#ifdef __linux__
        std::ifstream statFile("/proc/self/stat");
        std::string line;
        if (!statFile.is_open() || !std::getline(statFile, line)) return std::nullopt;

        // Counted from the last ')' for the reason ReadProcessGroupUsage() gives: the command name
        // may contain spaces. Fields 3 to 15 of proc(5), the last two being utime and stime.
        const auto close = line.rfind(')');
        if (close == std::string::npos) return std::nullopt;
        std::istringstream fields(line.substr(close + 1));

        std::string state;
        long long skip = 0;
        unsigned long long utime = 0, stime = 0;
        fields >> state;
        for (int i = 0; i < 10; ++i) fields >> skip;// ppid .. cmajflt
        fields >> utime >> stime;
        if (!fields) return std::nullopt;
        return utime + stime;
#elif defined(_WIN32)
        FILETIME created{}, exited{}, kernelTime{}, userTime{};
        if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernelTime, &userTime)) return std::nullopt;
        const auto ticks = [](const FILETIME &fileTime) {
            return static_cast<unsigned long long>(fileTime.dwHighDateTime) << 32 | fileTime.dwLowDateTime;
        };
        return ticks(kernelTime) + ticks(userTime);
#else
        return std::nullopt;
#endif
    }

    std::optional<double> SystemUtils::ProcessCpuUsagePercent(const unsigned long long previousProcessTime,
                                                              const unsigned long long currentProcessTime,
                                                              const CpuTimes &previousSystem, const CpuTimes &currentSystem) {

        // Refused rather than reported when either counter went backwards, for the reason
        // CpuUsagePercent() gives - and here there is one more way for it to happen: a process
        // that left the group, or a group summed across a pid being reused, takes its time with it.
        if (currentSystem.total <= previousSystem.total || currentProcessTime < previousProcessTime) return std::nullopt;

        const auto systemDelta = currentSystem.total - previousSystem.total;
        const auto processDelta = currentProcessTime - previousProcessTime;

        // Both deltas cover the same wall-clock interval only approximately - the two are read
        // a moment apart - so a process keeping the whole machine busy can come out a hair over
        // 100. Clamped, since more than all of the machine is not a reading anyone can act on.
        return std::min(100.0, 100.0 * static_cast<double>(processDelta) / static_cast<double>(systemDelta));
    }

    std::string SystemUtils::GetEnvironmentVariableValue(const std::string &name) {
#ifdef _WIN32
        // A first call with no buffer returns the size needed, including the terminating null.
        // The value can change between the two calls, so retry while it keeps growing.
        DWORD size = GetEnvironmentVariableA(name.c_str(), nullptr, 0);
        while (size > 0) {
            std::string value(size, '\0');
            const DWORD written = GetEnvironmentVariableA(name.c_str(), value.data(), size);
            if (written == 0) break;
            if (written < size) {
                value.resize(written);
                return value;
            }
            size = written;
        }
        log_trace << "Environment variable not found, name: " << name << ", error: " << GetLastError();
        return {};
#else
        if (getenv(name.c_str()) == nullptr) {
            log_debug << "Environment variable not found, name: " << name;
            return {};
        }
        return {getenv(name.c_str())};
#endif
    }

    bool SystemUtils::HasEnvironmentVariable(const std::string &name) {
        return !GetEnvironmentVariableValue(name).empty();
    }

} // namespace Euclid::Core