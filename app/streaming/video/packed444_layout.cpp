#include "packed444_layout.h"

namespace {

constexpr int kCtuAlignment = 64;
constexpr int kDefaultMaxEncW = 8192;
constexpr int kDefaultMaxEncH = 4352;
constexpr int kMaxSafeDimension = 65536;

int alignUp64(int value)
{
    return ((value + kCtuAlignment - 1) / kCtuAlignment) * kCtuAlignment;
}

} // namespace

PackedYCoCgRLayout computePackedYCoCgRA1Layout(int logicalW, int logicalH, int maxEncW, int maxEncH)
{
    PackedYCoCgRLayout layout;
    layout.logicalW = logicalW;
    layout.logicalH = logicalH;

    if (logicalW <= 0 || logicalH <= 0 ||
        logicalW > kMaxSafeDimension || logicalH > kMaxSafeDimension ||
        maxEncW < kCtuAlignment || maxEncH < kCtuAlignment) {
        return layout;
    }

    layout.tileW = alignUp64(logicalW);
    layout.splitX = (logicalW + 1) / 2;
    layout.halfW = alignUp64(layout.splitX);
    layout.tileH = alignUp64(logicalH);
    layout.encW = layout.tileW + layout.halfW;
    layout.encH = 2 * layout.tileH;
    layout.valid = (logicalW >= kCtuAlignment &&
                    logicalH >= kCtuAlignment &&
                    layout.encW <= maxEncW &&
                    layout.encH <= maxEncH);
    return layout;
}

bool reconcilePackedYCoCgRA1ForReportedResolution(bool& inOutUsePackedYCoCgRA1,
                                                  PackedYCoCgRLayout& inOutLayout,
                                                  int reportedLogicalW,
                                                  int reportedLogicalH,
                                                  int maxPackedW,
                                                  int maxPackedH)
{
    if (!inOutUsePackedYCoCgRA1) {
        return false;
    }
    const int maxW = (maxPackedW > 0) ? maxPackedW : kDefaultMaxEncW;
    const int maxH = (maxPackedH > 0) ? maxPackedH : kDefaultMaxEncH;
    inOutLayout = computePackedYCoCgRA1Layout(reportedLogicalW, reportedLogicalH, maxW, maxH);
    if (!inOutLayout.valid) {
        inOutUsePackedYCoCgRA1 = false;
        return false;
    }
    return true;
}
