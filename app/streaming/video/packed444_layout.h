#pragma once

/**
 * @brief Coded frame geometry for Layout A1 packed 10-bit YCoCg-R 4:4:4 inside P010.
 *
 * Regions are aligned on 64-pixel HEVC CTU boundaries so Y, Co, and Cg planes
 * never share a CTU across tile seams:
 * - Region 0 (Y):  (0, 0) .. (logicalW - 1, logicalH - 1)
 * - Region 1 (Co): (0, tileH) .. (logicalW - 1, tileH + logicalH - 1)
 * - Region 2 (Cg): left half [0, splitX) at (tileW + x, y),
 *                  right half [splitX, logicalW) at (tileW + x - splitX, tileH + y)
 */
struct PackedYCoCgRLayout
{
    int logicalW = 0;
    int logicalH = 0;
    int tileW = 0;
    int tileH = 0;
    int splitX = 0;
    int halfW = 0;
    int encW = 0;
    int encH = 0;
    bool valid = false;
};

/**
 * @brief Computes Layout A1 packed YCoCg-R P010 dimensions for a logical stream size.
 */
PackedYCoCgRLayout computePackedYCoCgRA1Layout(int logicalW,
                                               int logicalH,
                                               int maxEncW = 8192,
                                               int maxEncH = 4352);

/**
 * @brief Recomputes Layout A1 packed YCoCg-R P010 geometry when a host reports an
 *        updated actual stream resolution (e.g. via <sdsStreamWidth>/<sdsStreamHeight>),
 *        disabling packed 4:4:4 cleanly if the reported resolution exceeds bounds.
 */
bool reconcilePackedYCoCgRA1ForReportedResolution(bool& inOutUsePackedYCoCgRA1,
                                                  PackedYCoCgRLayout& inOutLayout,
                                                  int reportedLogicalW,
                                                  int reportedLogicalH,
                                                  int maxPackedW = 8192,
                                                  int maxPackedH = 4352);
