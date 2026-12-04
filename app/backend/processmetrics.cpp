#include "processmetrics.h"

#include <QElapsedTimer>
#include <QThread>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <fstream>
#include <limits>
#include <set>
#include <sstream>

#if defined(Q_OS_DARWIN)
#include <libproc.h>
#include <mach/mach_time.h>
#include <sys/resource.h>
#elif defined(Q_OS_LINUX)
#include <dirent.h>
#include <unistd.h>
#elif defined(Q_OS_WIN)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef PSAPI_VERSION
#define PSAPI_VERSION 2
#endif
#include <windows.h>
#include <psapi.h>
#endif

namespace ProcessMetrics {
namespace {

bool startsWith(std::string_view text, std::string_view prefix)
{
    return text.size() >= prefix.size() && text.compare(0, prefix.size(), prefix) == 0;
}

std::string_view trimWs(std::string_view text)
{
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) {
        return {};
    }
    const auto last = text.find_last_not_of(" \t\r\n");
    return text.substr(first, last - first + 1);
}

std::optional<quint64> parseSizeWithUnit(std::string_view raw)
{
    const auto s = trimWs(raw);
    if (s.empty()) {
        return std::nullopt;
    }
    std::size_t idx = 0;
    while (idx < s.size() && s[idx] >= '0' && s[idx] <= '9') {
        ++idx;
    }
    if (idx == 0) {
        return std::nullopt;
    }
    quint64 val = 0;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + idx, val);
    if (ec != std::errc{} || ptr != s.data() + idx) {
        return std::nullopt;
    }
    const auto unit = trimWs(s.substr(idx));
    quint64 mul = 1;
    if (unit.empty() || unit == "B") {
        mul = 1;
    } else if (unit == "KiB" || unit == "kB" || unit == "KB") {
        mul = 1024ULL;
    } else if (unit == "MiB" || unit == "MB") {
        mul = 1024ULL * 1024ULL;
    } else if (unit == "GiB" || unit == "GB") {
        mul = 1024ULL * 1024ULL * 1024ULL;
    } else {
        return std::nullopt;
    }
    if (val > std::numeric_limits<quint64>::max() / mul) {
        return std::nullopt;
    }
    return val * mul;
}

std::optional<quint64> parseNsValue(std::string_view raw)
{
    const auto s = trimWs(raw);
    if (s.empty()) {
        return std::nullopt;
    }
    std::size_t idx = 0;
    while (idx < s.size() && s[idx] >= '0' && s[idx] <= '9') {
        ++idx;
    }
    if (idx == 0) {
        return std::nullopt;
    }
    quint64 val = 0;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + idx, val);
    if (ec != std::errc{} || ptr != s.data() + idx) {
        return std::nullopt;
    }
    const auto unit = trimWs(s.substr(idx));
    if (!unit.empty() && unit != "ns") {
        return std::nullopt;
    }
    return val;
}

double roundTenths(double v)
{
    return std::round(std::clamp(v, 0.0, 100.0) * 10.0) / 10.0;
}

qint64 steadyNowNs()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

#if defined(Q_OS_LINUX)
bool readSmallFile(const std::string& path, std::string& out, std::size_t maxBytes = 64 * 1024)
{
    std::ifstream file(path, std::ios::in | std::ios::binary);
    if (!file.is_open()) {
        return false;
    }
    out.clear();
    out.resize(maxBytes);
    file.read(out.data(), static_cast<std::streamsize>(maxBytes));
    out.resize(static_cast<std::size_t>(file.gcount()));
    return !out.empty();
}

std::vector<std::string> readLinuxPidFdinfo(qint64 pid)
{
    std::vector<std::string> out;
    const std::string dirPath = "/proc/" + std::to_string(pid) + "/fdinfo";
    DIR* dir = ::opendir(dirPath.c_str());
    if (!dir) {
        return out;
    }
    constexpr std::size_t kMaxFiles = 256;
    struct dirent* ent = nullptr;
    std::string content;
    while ((ent = ::readdir(dir)) != nullptr && out.size() < kMaxFiles) {
        if (ent->d_name[0] == '.') {
            continue;
        }
        const std::string filePath = dirPath + "/" + ent->d_name;
        if (readSmallFile(filePath, content, 16 * 1024) && content.find("drm-") != std::string::npos) {
            out.push_back(std::move(content));
        }
    }
    ::closedir(dir);
    return out;
}
#endif

} // namespace

std::optional<quint64> parseProcStatTicks(std::string_view statText)
{
    const auto rparen = statText.rfind(')');
    if (rparen == std::string_view::npos || rparen + 2 >= statText.size()) {
        return std::nullopt;
    }
    std::istringstream iss{std::string(statText.substr(rparen + 2))};
    std::string token;
    quint64 utime = 0;
    quint64 stime = 0;
    for (int i = 0; i <= 12; ++i) {
        if (!(iss >> token)) {
            return std::nullopt;
        }
        if (i == 11) {
            const auto [p, ec] = std::from_chars(token.data(), token.data() + token.size(), utime);
            if (ec != std::errc{}) {
                return std::nullopt;
            }
        } else if (i == 12) {
            const auto [p, ec] = std::from_chars(token.data(), token.data() + token.size(), stime);
            if (ec != std::errc{}) {
                return std::nullopt;
            }
        }
    }
    return utime + stime;
}

std::optional<quint64> parseProcStatusRssBytes(std::string_view statusText)
{
    std::size_t pos = 0;
    while (pos < statusText.size()) {
        const auto nl = statusText.find('\n', pos);
        const auto line = (nl == std::string_view::npos)
                              ? statusText.substr(pos)
                              : statusText.substr(pos, nl - pos);
        pos = (nl == std::string_view::npos) ? statusText.size() : nl + 1;
        if (startsWith(line, "VmRSS:")) {
            return parseSizeWithUnit(line.substr(6));
        }
    }
    return std::nullopt;
}

DrmFdinfoSummary parseLinuxDrmFdinfoEntries(const std::vector<std::string>& fdinfoContents)
{
    DrmFdinfoSummary out;
    std::set<std::string> seenClients;
    quint64 totalVram = 0;
    bool hasVram = false;
    quint64 totalEngineNs = 0;
    bool hasEngine = false;

    for (const std::string& content : fdinfoContents) {
        const std::string_view text(content);
        std::string drmDriver;
        std::string clientId;
        std::optional<quint64> residentVram;
        std::optional<quint64> memoryVram;
        quint64 engineNs = 0;
        bool hasEntryEngine = false;

        std::size_t pos = 0;
        while (pos < text.size()) {
            const auto nl = text.find('\n', pos);
            const auto line = (nl == std::string_view::npos)
                                  ? text.substr(pos)
                                  : text.substr(pos, nl - pos);
            pos = (nl == std::string_view::npos) ? text.size() : nl + 1;

            const auto colon = line.find(':');
            if (colon == std::string_view::npos) {
                continue;
            }
            const auto key = trimWs(line.substr(0, colon));
            const auto val = trimWs(line.substr(colon + 1));
            if (key == "drm-driver") {
                drmDriver = std::string(val);
            } else if (key == "drm-client-id") {
                clientId = std::string(val);
            } else if (key == "drm-resident-vram") {
                if (const auto parsed = parseSizeWithUnit(val); parsed) {
                    residentVram = residentVram.value_or(0) + *parsed;
                }
            } else if (key == "drm-memory-vram") {
                if (const auto parsed = parseSizeWithUnit(val); parsed) {
                    memoryVram = memoryVram.value_or(0) + *parsed;
                }
            } else if (startsWith(key, "drm-engine-") && !startsWith(key, "drm-engine-capacity-")) {
                if (const auto parsed = parseNsValue(val); parsed) {
                    engineNs += *parsed;
                    hasEntryEngine = true;
                }
            }
        }

        if (!clientId.empty()) {
            const std::string dedupKey = drmDriver + ":" + clientId;
            if (!seenClients.insert(dedupKey).second) {
                continue;
            }
        }
        const auto vram = residentVram.has_value() ? residentVram : memoryVram;
        if (vram.has_value()) {
            totalVram += *vram;
            hasVram = true;
        }
        if (hasEntryEngine) {
            totalEngineNs += engineNs;
            hasEngine = true;
        }
    }

    if (hasVram) {
        out.vramBytes = totalVram;
    }
    if (hasEngine) {
        out.engineTimeNs = totalEngineNs;
    }
    return out;
}

Snapshot sampleProcess(qint64 pid, SampleState& state)
{
    Snapshot snap;
    if (pid <= 0) {
        return snap;
    }

    const qint64 nowNs = steadyNowNs();
    const int cpuCount = std::max(1, QThread::idealThreadCount());
    std::optional<quint64> cpuNsNow;

#if defined(Q_OS_DARWIN)
    rusage_info_v4 ru{};
    if (proc_pid_rusage(static_cast<int>(pid), RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t*>(&ru)) == 0) {
        snap.valid = true;
        snap.ramBytes = static_cast<qint64>(ru.ri_phys_footprint);
        mach_timebase_info_data_t tb{};
        if (mach_timebase_info(&tb) == KERN_SUCCESS && tb.denom != 0) {
            const quint64 rawTicks = ru.ri_user_time + ru.ri_system_time;
            cpuNsNow = static_cast<quint64>((static_cast<unsigned __int128>(rawTicks) * tb.numer) / tb.denom);
        }
    }
#elif defined(Q_OS_LINUX)
    {
        std::string statusText;
        if (readSmallFile("/proc/" + std::to_string(pid) + "/status", statusText, 16 * 1024)) {
            if (const auto rss = parseProcStatusRssBytes(statusText); rss) {
                snap.ramBytes = static_cast<qint64>(*rss);
                snap.valid = true;
            }
        }
        std::string statText;
        if (readSmallFile("/proc/" + std::to_string(pid) + "/stat", statText, 4096)) {
            if (const auto ticks = parseProcStatTicks(statText); ticks) {
                const long clkTck = ::sysconf(_SC_CLK_TCK);
                if (clkTck > 0) {
                    cpuNsNow = static_cast<quint64>((static_cast<double>(*ticks) * 1'000'000'000.0) / static_cast<double>(clkTck));
                    snap.valid = true;
                }
            }
        }
        const auto fdinfos = readLinuxPidFdinfo(pid);
        if (!fdinfos.empty()) {
            const auto drm = parseLinuxDrmFdinfoEntries(fdinfos);
            if (drm.vramBytes.has_value()) {
                snap.vramBytes = static_cast<qint64>(*drm.vramBytes);
            }
            if (drm.engineTimeNs.has_value()) {
                if (state.hasDrmBaseline && *drm.engineTimeNs >= state.prevDrmEngineNs && nowNs > state.prevDrmWallNs) {
                    const double deltaEngine = static_cast<double>(*drm.engineTimeNs - state.prevDrmEngineNs);
                    const double deltaWall = static_cast<double>(nowNs - state.prevDrmWallNs);
                    snap.gpuPercent = roundTenths((deltaEngine / deltaWall) * 100.0);
                }
                state.prevDrmEngineNs = *drm.engineTimeNs;
                state.prevDrmWallNs = nowNs;
                state.hasDrmBaseline = true;
            }
        }
    }
#elif defined(Q_OS_WIN)
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (proc) {
        FILETIME createT{}, exitT{}, kernelT{}, userT{};
        if (GetProcessTimes(proc, &createT, &exitT, &kernelT, &userT)) {
            ULARGE_INTEGER k{}, u{};
            k.LowPart = kernelT.dwLowDateTime;
            k.HighPart = kernelT.dwHighDateTime;
            u.LowPart = userT.dwLowDateTime;
            u.HighPart = userT.dwHighDateTime;
            cpuNsNow = (k.QuadPart + u.QuadPart) * 100ULL;
            snap.valid = true;
        }
        PROCESS_MEMORY_COUNTERS_EX pmc{};
        pmc.cb = sizeof(pmc);
        if (GetProcessMemoryInfo(proc, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
            snap.ramBytes = static_cast<qint64>(pmc.WorkingSetSize);
            snap.valid = true;
        }
        CloseHandle(proc);
    }
#endif

    if (cpuNsNow.has_value()) {
        if (state.hasCpuBaseline && *cpuNsNow >= state.prevCpuNs && nowNs > state.prevWallNs) {
            const double deltaCpu = static_cast<double>(*cpuNsNow - state.prevCpuNs);
            const double deltaWall = static_cast<double>(nowNs - state.prevWallNs);
            if (deltaWall >= 50'000'000.0) {
                snap.cpuPercent = roundTenths((deltaCpu / (deltaWall * static_cast<double>(cpuCount))) * 100.0);
            }
        }
        state.prevCpuNs = *cpuNsNow;
        state.prevWallNs = nowNs;
        state.hasCpuBaseline = true;
    }

    return snap;
}

} // namespace ProcessMetrics
