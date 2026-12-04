#include "clientgpumetrics.h"

#include <QtGlobal>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>

namespace ClientGpuMetrics {
namespace {

constexpr qint64 kEmitIntervalNs = 1'500'000'000LL;

std::atomic<quint64> g_GpuWorkNs{0};
std::atomic<qint64> g_VramBytes{-1};
std::atomic<qint64> g_LastEmitNs{0};
std::atomic<quint64> g_LastReportedWorkNs{0};

qint64 steadyNowNs()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

} // namespace

bool isEnabled()
{
    static const bool enabled = (qEnvironmentVariableIntValue("MOONLIGHT_METRICS_PIPE") == 1);
    return enabled;
}

void recordGpuWorkNs(quint64 ns)
{
    if (!isEnabled() || ns == 0) {
        return;
    }
    g_GpuWorkNs.fetch_add(ns, std::memory_order_relaxed);
}

void setVramBytes(quint64 bytes)
{
    if (!isEnabled()) {
        return;
    }
    g_VramBytes.store(static_cast<qint64>(bytes), std::memory_order_relaxed);
}

void maybeEmitStdoutReport()
{
    if (!isEnabled()) {
        return;
    }

    const qint64 now = steadyNowNs();
    qint64 expected = g_LastEmitNs.load(std::memory_order_relaxed);
    if (expected == 0) {
        g_LastEmitNs.compare_exchange_strong(expected, now, std::memory_order_relaxed);
        return;
    }
    if (now - expected < kEmitIntervalNs) {
        return;
    }
    if (!g_LastEmitNs.compare_exchange_strong(expected, now, std::memory_order_acq_rel)) {
        return;
    }

    const quint64 curWork = g_GpuWorkNs.load(std::memory_order_relaxed);
    const quint64 prevWork = g_LastReportedWorkNs.exchange(curWork, std::memory_order_relaxed);
    const quint64 deltaWork = (curWork >= prevWork) ? (curWork - prevWork) : 0ULL;
    const double deltaWall = static_cast<double>(std::max<qint64>(now - expected, 1));
    const double rawPct = (static_cast<double>(deltaWork) / deltaWall) * 100.0;
    const long long tenths = std::clamp(std::llround(rawPct * 10.0), 0LL, 1000LL);
    const qint64 vram = g_VramBytes.load(std::memory_order_relaxed);

    if (vram >= 0) {
        std::fprintf(stdout, "\nSDS_CLIENT_GPU {\"gpu_percent\":%lld.%lld,\"vram_bytes\":%lld}\n",
                     tenths / 10, tenths % 10, static_cast<long long>(vram));
    } else {
        std::fprintf(stdout, "\nSDS_CLIENT_GPU {\"gpu_percent\":%lld.%lld,\"vram_bytes\":-1}\n",
                     tenths / 10, tenths % 10);
    }
    std::fflush(stdout);
}

} // namespace ClientGpuMetrics
