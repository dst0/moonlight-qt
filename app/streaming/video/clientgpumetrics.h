#pragma once

#include <QtGlobal>

namespace ClientGpuMetrics {

/**
 * Returns true only inside a child stream process launched by StreamSessionManager
 * with MOONLIGHT_METRICS_PIPE=1.
 */
bool isEnabled();

/**
 * Accumulate completed GPU command-buffer duration in nanoseconds.
 */
void recordGpuWorkNs(quint64 ns);

/**
 * Update latest GPU device memory footprint in bytes (e.g. Metal currentAllocatedSize).
 */
void setVramBytes(quint64 bytes);

/**
 * Emit a bounded single-line telemetry sample to stdout at most once per 1500 ms.
 */
void maybeEmitStdoutReport();

} // namespace ClientGpuMetrics
