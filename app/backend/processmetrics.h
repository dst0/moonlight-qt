#pragma once

#include <QtGlobal>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ProcessMetrics {

struct SampleState
{
    bool hasCpuBaseline = false;
    quint64 prevCpuNs = 0;
    qint64 prevWallNs = 0;

    bool hasDrmBaseline = false;
    quint64 prevDrmEngineNs = 0;
    qint64 prevDrmWallNs = 0;
};

struct Snapshot
{
    bool valid = false;
    double cpuPercent = -1.0;   // Normalized 0..100 across logical CPUs, or -1 if unavailable
    qint64 ramBytes = -1;       // Resident / physical memory in bytes, or -1 if unavailable
    double gpuPercent = -1.0;   // Process GPU % if OS/driver exposes it, else -1
    qint64 vramBytes = -1;      // Process VRAM in bytes if OS/driver exposes it, else -1
};

struct DrmFdinfoSummary
{
    std::optional<quint64> vramBytes;
    std::optional<quint64> engineTimeNs;
};

/**
 * Sample CPU%, RAM, and (on Linux DRM) GPU%/VRAM for a single local process PID.
 */
Snapshot sampleProcess(qint64 pid, SampleState& state);

std::optional<quint64> parseProcStatTicks(std::string_view statText);
std::optional<quint64> parseProcStatusRssBytes(std::string_view statusText);
DrmFdinfoSummary parseLinuxDrmFdinfoEntries(const std::vector<std::string>& fdinfoContents);

} // namespace ProcessMetrics
