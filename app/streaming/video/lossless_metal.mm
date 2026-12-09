#include "lossless_metal.h"

#include "lossless_hash.h"
#include "path.h"
#include "streaming/streamutils.h"
#include "streaming/video/clientgpumetrics.h"

#import <Cocoa/Cocoa.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <dispatch/dispatch.h>

#include <QElapsedTimer>
#include <QFile>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <memory>
#include <vector>

namespace {

void recordCompletedCmdMetrics(id<MTLCommandBuffer> completedCmd)
{
    if (!ClientGpuMetrics::isEnabled() || !completedCmd || completedCmd.status != MTLCommandBufferStatusCompleted) {
        return;
    }
    const double dt = completedCmd.GPUEndTime - completedCmd.GPUStartTime;
    if (dt > 0.0) {
        ClientGpuMetrics::recordGpuWorkNs(static_cast<quint64>(dt * 1e9));
    }
    if (id<MTLDevice> dev = completedCmd.device) {
        ClientGpuMetrics::setVramBytes(static_cast<quint64>([dev currentAllocatedSize]));
    }
    ClientGpuMetrics::maybeEmitStdoutReport();
}

struct alignas(16) MetalCopyRectParam
{
    std::uint32_t src_x;
    std::uint32_t src_y;
    std::uint32_t dst_x;
    std::uint32_t dst_y;
    std::uint32_t w;
    std::uint32_t h;
    std::uint32_t pad0;
    std::uint32_t pad1;
};

struct alignas(16) MetalDecodeParams
{
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t stride;
    std::uint32_t copy_rect_count;
    std::uint32_t dirty_tile_count;
    std::uint32_t pad0;
    std::uint32_t pad1;
    std::uint32_t pad2;
    MetalCopyRectParam copy_rects[sds::lossless::MAX_COPY_RECTS];
};

struct alignas(16) MetalDirtyTileDesc
{
    std::uint32_t tile_x;
    std::uint32_t tile_y;
    std::uint32_t tile_w;
    std::uint32_t tile_h;
    std::uint32_t mode;
    std::uint32_t payload_offset;
    std::uint32_t payload_len;
    std::uint32_t pad0;
};

struct alignas(16) BufVideoParams
{
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t stride_px;
    std::uint32_t pad;
};

QByteArray loadMetalShaderSource()
{
    // Built-in copy only: a shader planted in a user-writable folder must never run.
    QByteArray src = Path::readBuiltinDataFile(QStringLiteral("sds_lossless.metal"));
    if (!src.isEmpty()) {
        return src;
    }
#ifdef QT_TESTCASE_BUILDDIR
    QFile diskFile(QStringLiteral(QT_TESTCASE_BUILDDIR) + QStringLiteral("/../../moonlight-qt/app/shaders/sds_lossless.metal"));
    if (diskFile.open(QIODevice::ReadOnly)) {
        return diskFile.readAll();
    }
#endif
#ifdef QT_TESTCASE_SOURCEDIR
    QFile srcFile(QStringLiteral(QT_TESTCASE_SOURCEDIR) + QStringLiteral("/../../app/shaders/sds_lossless.metal"));
    if (srcFile.open(QIODevice::ReadOnly)) {
        return srcFile.readAll();
    }
#endif
#ifdef QT_TESTCASE_BUILDDIR
    // Unit-test binaries only (they embed no shader): the app never reads a shader path from
    // the environment.
    const QString srcRoot = qEnvironmentVariable("SDS_SOURCE_ROOT");
    if (!srcRoot.isEmpty()) {
        QFile envFile(srcRoot + QStringLiteral("/app/shaders/sds_lossless.metal"));
        if (envFile.open(QIODevice::ReadOnly)) {
            return envFile.readAll();
        }
    }
#endif
    return {};
}

} // namespace

struct LosslessMetalRenderer::Impl
{
    static constexpr int kInFlight = 3;

    struct FrameRes
    {
        id<MTLBuffer> packetBuf = nil;
        id<MTLBuffer> tileDescBuf = nil;
        id<MTLBuffer> paramsBuf = nil;
        id<MTLBuffer> errFlagBuf = nil;
        id<MTLBuffer> segCrcBuf = nil;
        id<MTLBuffer> dirtyRowsBuf = nil;
        std::size_t capPacketBytes = 0;
        std::size_t capTileDescBytes = 0;
        std::size_t capRowCrcBytes = 0;
        std::size_t capDirtyRowsBytes = 0;

        void releaseAll()
        {
            [packetBuf release]; packetBuf = nil;
            [tileDescBuf release]; tileDescBuf = nil;
            [paramsBuf release]; paramsBuf = nil;
            [errFlagBuf release]; errFlagBuf = nil;
            [segCrcBuf release]; segCrcBuf = nil;
            [dirtyRowsBuf release]; dirtyRowsBuf = nil;
            capPacketBytes = 0;
            capTileDescBytes = 0;
            capRowCrcBytes = 0;
            capDirtyRowsBytes = 0;
        }
    };

    LosslessMetalRenderer* owner = nullptr;

    id<MTLDevice> device = nil;
    id<MTLCommandQueue> queue = nil;
    id<MTLLibrary> library = nil;
    SDL_MetalView metalView = nullptr;
    CAMetalLayer* metalLayer = nil;

    id<MTLComputePipelineState> psoCopyRects = nil;
    id<MTLComputePipelineState> psoDecodeTiles = nil;
    id<MTLComputePipelineState> psoCrc32c = nil;

    id<MTLRenderPipelineState> psoVideoBufNearest = nil;
    id<MTLRenderPipelineState> psoVideoBufLinear = nil;
    id<MTLRenderPipelineState> psoOverlay = nil;

    // Decode and render command buffers are submitted sequentially on the same MTLCommandQueue
    // with Metal's default tracked hazard tracking. Every GPU-visible state of prevBgra/currBgra
    // is therefore a complete frame, and in-place decode of frame n+1 is ordered strictly after
    // any prior render pass reading frame n. The only trade-off is that a corrupt frame detected
    // asynchronously may stay visible for one refresh before keyframe recovery replaces it.
    id<MTLBuffer> prevBgra = nil;
    id<MTLBuffer> currBgra = nil;
    id<MTLBuffer> segCrcStateBuf = nil;
    id<MTLBuffer> crcTableBuf = nil;
    id<MTLBuffer> quadVertsBuf = nil;

    FrameRes ring[kInFlight] {};
    dispatch_semaphore_t inflightSem = nullptr;
    std::size_t ringIdx = 0;
    id<MTLCommandBuffer> lastCmd = nil;
    std::mutex decodeMutex;

    id<MTLTexture> overlayTex[Overlay::OverlayMax] {};
    SDL_Rect overlayRect[Overlay::OverlayMax] {};

    std::size_t capFrameBytes = 0;
    // Negotiated stream size (0 = headless self-test without one). Every frame that reaches
    // the decode ring must have exactly this size.
    int expectedWidth = 0;
    int expectedHeight = 0;
    std::size_t capSegStateBytes = 0;
    int curWidth = 0;
    int curHeight = 0;
    bool hasPrev = false;
    bool crcStateValid = false;
    bool unifiedMem = false;

    std::atomic_bool stopFlag {false};
    std::atomic<std::uint32_t> asyncFaults {0};
    std::atomic<std::uint64_t> faultGen {0};
    std::uint64_t observedFaultGen = 0;
    std::uint64_t frameSeq = 0;
    std::atomic<std::uint64_t> lastHashUsAtomic {0};

    ~Impl()
    {
        stopFlag.store(true, std::memory_order_release);
        drainInFlight();
        for (int i = 0; i < Overlay::OverlayMax; ++i) {
            [overlayTex[i] release];
            overlayTex[i] = nil;
        }
        for (int i = 0; i < kInFlight; ++i) {
            ring[i].releaseAll();
        }
        if (inflightSem) {
            dispatch_release(inflightSem);
            inflightSem = nullptr;
        }
        [prevBgra release];
        [currBgra release];
        [segCrcStateBuf release];
        [crcTableBuf release];
        [quadVertsBuf release];
        [psoOverlay release];
        [psoVideoBufLinear release];
        [psoVideoBufNearest release];
        [psoCrc32c release];
        [psoDecodeTiles release];
        [psoCopyRects release];
        [library release];
        [queue release];
        if (metalView) {
            SDL_Metal_DestroyView(metalView);
            metalView = nullptr;
        }
        [device release];
    }

    void drainInFlight()
    {
        if (inflightSem) {
            for (int i = 0; i < kInFlight; ++i) {
                dispatch_semaphore_wait(inflightSem, DISPATCH_TIME_FOREVER);
            }
            for (int i = 0; i < kInFlight; ++i) {
                dispatch_semaphore_signal(inflightSem);
            }
        }
        if (lastCmd) {
            [lastCmd waitUntilCompleted];
            [lastCmd release];
            lastCmd = nil;
        }
    }

    bool init(bool headless, SDL_Window* window, bool enableVsync)
    {
        @autoreleasepool {
            device = MTLCreateSystemDefaultDevice();
            if (!device) {
                return false;
            }
            if ([device respondsToSelector:@selector(hasUnifiedMemory)]) {
                unifiedMem = [device hasUnifiedMemory];
            }
            queue = [device newCommandQueue];
            if (!queue) {
                return false;
            }
            inflightSem = dispatch_semaphore_create(kInFlight);
            if (!inflightSem) {
                return false;
            }

            const QByteArray shaderSrc = loadMetalShaderSource();
            if (shaderSrc.isEmpty()) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "LosslessMetalRenderer: failed to load sds_lossless.metal");
                return false;
            }
            NSError* err = nil;
            NSString* srcNs = [[NSString alloc] initWithBytes:shaderSrc.constData()
                                                       length:shaderSrc.size()
                                                     encoding:NSUTF8StringEncoding];
            library = [device newLibraryWithSource:srcNs options:nil error:&err];
            [srcNs release];
            if (!library) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "LosslessMetalRenderer: Metal compile error: %s",
                             err ? err.localizedDescription.UTF8String : "unknown");
                return false;
            }

            auto makeCompute = [&](NSString* name) -> id<MTLComputePipelineState> {
                id<MTLFunction> fn = [library newFunctionWithName:name];
                if (!fn) return nil;
                NSError* perr = nil;
                id<MTLComputePipelineState> pso = [device newComputePipelineStateWithFunction:fn error:&perr];
                [fn release];
                return pso;
            };
            psoCopyRects = makeCompute(@"cs_copy_rects");
            psoDecodeTiles = makeCompute(@"cs_decode_tiles");
            psoCrc32c = makeCompute(@"cs_crc32c_segments");
            if (!psoCopyRects || !psoDecodeTiles || !psoCrc32c) {
                return false;
            }

            std::array<std::uint32_t, 256> tbl {};
            for (std::uint32_t i = 0; i < 256; ++i) {
                std::uint32_t c = i;
                for (int k = 0; k < 8; ++k) {
                    c = (c & 1u) ? ((c >> 1) ^ 0x82F63B78u) : (c >> 1);
                }
                tbl[i] = c;
            }
            crcTableBuf = [device newBufferWithBytes:tbl.data()
                                              length:sizeof(tbl)
                                             options:MTLResourceStorageModeShared];
            if (!crcTableBuf) {
                return false;
            }
            for (int i = 0; i < kInFlight; ++i) {
                ring[i].paramsBuf = [device newBufferWithLength:sizeof(MetalDecodeParams)
                                                        options:MTLResourceStorageModeShared];
                ring[i].errFlagBuf = [device newBufferWithLength:sizeof(std::uint32_t)
                                                         options:MTLResourceStorageModeShared];
                if (!ring[i].paramsBuf || !ring[i].errFlagBuf) {
                    return false;
                }
            }

            if (headless) {
                return true;
            }

            metalView = SDL_Metal_CreateView(window);
            if (!metalView) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "LosslessMetalRenderer: SDL_Metal_CreateView failed: %s", SDL_GetError());
                return false;
            }
            metalLayer = (CAMetalLayer*)SDL_Metal_GetLayer(metalView);
            metalLayer.device = device;
            metalLayer.pixelFormat = MTLPixelFormatBGRA8Unorm;
            metalLayer.framebufferOnly = YES;
            metalLayer.displaySyncEnabled = enableVsync;
            metalLayer.maximumDrawableCount = 2;
            if (CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB)) {
                metalLayer.colorspace = srgb;
                CGColorSpaceRelease(srgb);
            }

            auto makeRender = [&](NSString* fragName, bool blend) -> id<MTLRenderPipelineState> {
                id<MTLFunction> vfn = [library newFunctionWithName:@"vs_quad"];
                id<MTLFunction> ffn = [library newFunctionWithName:fragName];
                if (!vfn || !ffn) {
                    [vfn release];
                    [ffn release];
                    return nil;
                }
                MTLRenderPipelineDescriptor* desc = [[MTLRenderPipelineDescriptor alloc] init];
                desc.vertexFunction = vfn;
                desc.fragmentFunction = ffn;
                desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
                if (blend) {
                    desc.colorAttachments[0].blendingEnabled = YES;
                    desc.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
                    desc.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
                    desc.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
                    desc.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
                    desc.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
                    desc.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
                }
                NSError* rerr = nil;
                id<MTLRenderPipelineState> rpso = [device newRenderPipelineStateWithDescriptor:desc error:&rerr];
                [desc release];
                [vfn release];
                [ffn release];
                return rpso;
            };
            psoVideoBufNearest = makeRender(@"fs_video_buf_nearest", false);
            psoVideoBufLinear = makeRender(@"fs_video_buf_linear", false);
            psoOverlay = makeRender(@"fs_overlay", true);
            quadVertsBuf = [device newBufferWithLength:sizeof(float) * 16
                                               options:MTLResourceStorageModeShared];
            return psoVideoBufNearest && psoVideoBufLinear && psoOverlay && quadVertsBuf;
        }
    }

    bool ensureFrameBuffersOnly(int width, int height)
    {
        const std::size_t frameBytes = static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4u;
        if (frameBytes > capFrameBytes) {
            [prevBgra release];
            [currBgra release];
            prevBgra = [device newBufferWithLength:frameBytes options:MTLResourceStorageModeShared];
            currBgra = [device newBufferWithLength:frameBytes options:MTLResourceStorageModeShared];
            if (!prevBgra || !currBgra) {
                capFrameBytes = 0;
                hasPrev = false;
                crcStateValid = false;
                return false;
            }
            capFrameBytes = frameBytes;
        }
        return true;
    }

    bool ensureSegCrcState(int height, int segsX)
    {
        const std::size_t segBytes = static_cast<std::size_t>(height) * static_cast<std::size_t>(std::max(segsX, 1)) * sizeof(std::uint32_t);
        if (segBytes > capSegStateBytes) {
            [segCrcStateBuf release];
            segCrcStateBuf = [device newBufferWithLength:segBytes options:MTLResourceStorageModeShared];
            if (!segCrcStateBuf) {
                capSegStateBytes = 0;
                crcStateValid = false;
                return false;
            }
            capSegStateBytes = segBytes;
            crcStateValid = false;
        }
        return true;
    }

    bool ensureRingRes(FrameRes& res, int height, int segsX, std::size_t packetBytes, std::size_t dirtyTileCount)
    {
        if (packetBytes > res.capPacketBytes) {
            [res.packetBuf release];
            res.packetBuf = [device newBufferWithLength:packetBytes options:MTLResourceStorageModeShared];
            if (!res.packetBuf) {
                res.capPacketBytes = 0;
                return false;
            }
            res.capPacketBytes = packetBytes;
        }
        const std::size_t neededDescs = std::max<std::size_t>(dirtyTileCount, 1) * sizeof(MetalDirtyTileDesc);
        if (neededDescs > res.capTileDescBytes) {
            [res.tileDescBuf release];
            res.tileDescBuf = [device newBufferWithLength:neededDescs options:MTLResourceStorageModeShared];
            if (!res.tileDescBuf) {
                res.capTileDescBytes = 0;
                return false;
            }
            res.capTileDescBytes = neededDescs;
        }
        const std::size_t rowBytes = static_cast<std::size_t>(height) * static_cast<std::size_t>(std::max(segsX, 1)) * sizeof(std::uint32_t);
        if (rowBytes > res.capRowCrcBytes) {
            [res.segCrcBuf release];
            res.segCrcBuf = [device newBufferWithLength:rowBytes options:MTLResourceStorageModeShared];
            if (!res.segCrcBuf) {
                res.capRowCrcBytes = 0;
                return false;
            }
            res.capRowCrcBytes = rowBytes;
        }
        const std::size_t neededDirtyRows = static_cast<std::size_t>(std::max(height, 1));
        if (neededDirtyRows > res.capDirtyRowsBytes) {
            [res.dirtyRowsBuf release];
            res.dirtyRowsBuf = [device newBufferWithLength:neededDirtyRows options:MTLResourceStorageModeShared];
            if (!res.dirtyRowsBuf) {
                res.capDirtyRowsBytes = 0;
                return false;
            }
            res.capDirtyRowsBytes = neededDirtyRows;
        }
        return true;
    }

    static bool evaluateCompletedFrame(id<MTLCommandBuffer> completedCmd,
                                     const FrameRes& res,
                                     id<MTLBuffer> dstBuf,
                                     int w,
                                     int h,
                                     int stride,
                                     bool verifyHash,
                                     sds::lossless::hash_algo_e hashAlgo,
                                     const std::array<std::uint8_t, 32>& expectedHash,
                                     bool& outCmdOk,
                                     bool& outHashOk,
                                     std::uint32_t* outCombinedCrc,
                                     std::uint64_t& outHashUs)
    {
        outHashUs = 0;
        if ([completedCmd status] != MTLCommandBufferStatusCompleted ||
            *static_cast<const std::uint32_t*>([res.errFlagBuf contents]) != 0u) {
            outCmdOk = false;
            outHashOk = false;
            return false;
        }
        outCmdOk = true;
        outHashOk = true;
        if (!verifyHash || hashAlgo == sds::lossless::hash_algo_e::none) {
            return true;
        }

        QElapsedTimer htimer;
        htimer.start();
        if (hashAlgo == sds::lossless::hash_algo_e::crc32c) {
            const auto* segCrcs = static_cast<const std::uint32_t*>([res.segCrcBuf contents]);
            const std::uint32_t combined = sds::lossless::crc32c_combine_row_segments(segCrcs, w, h, 256);
            if (outCombinedCrc) {
                *outCombinedCrc = combined;
            }
            const std::uint32_t expected =
                static_cast<std::uint32_t>(expectedHash[0]) |
                (static_cast<std::uint32_t>(expectedHash[1]) << 8) |
                (static_cast<std::uint32_t>(expectedHash[2]) << 16) |
                (static_cast<std::uint32_t>(expectedHash[3]) << 24);
            outHashOk = (combined == expected);
        } else if (hashAlgo == sds::lossless::hash_algo_e::blake3) {
            const auto* currPtr = static_cast<const std::uint8_t*>([dstBuf contents]);
            const auto b3 = sds::lossless::blake3_rgb24_from_bgra(currPtr, stride, w, h);
            outHashOk = (b3 == expectedHash);
        }
        outHashUs = static_cast<std::uint64_t>(htimer.nsecsElapsed() / 1000);
        return outHashOk;
    }

    bool gpuDecodeFrame(const std::uint8_t* packet,
                        std::size_t len,
                        const sds::lossless::frame_header_t& hdr,
                        bool verifyHash,
                        bool synchronous,
                        bool& outHashOk,
                        std::uint32_t* outCombinedCrc,
                        std::uint64_t& outHashUs)
    {
        @autoreleasepool {
            if (stopFlag.load(std::memory_order_acquire)) {
                outHashOk = false;
                return false;
            }
            const std::uint64_t curFaultGen = faultGen.load(std::memory_order_acquire);
            if (curFaultGen != observedFaultGen) {
                observedFaultGen = curFaultGen;
                hasPrev = false;
                crcStateValid = false;
            }

            if (expectedWidth > 0 &&
                (static_cast<int>(hdr.width) != expectedWidth || static_cast<int>(hdr.height) != expectedHeight)) {
                outHashOk = false;
                return false;
            }
            sds::lossless::parsed_frame_t parsed;
            if (!sds::lossless::parse_frame_packet(packet, len, parsed) ||
                parsed.header.width != hdr.width || parsed.header.height != hdr.height) {
                outHashOk = false;
                return false;
            }
            const bool dimsChanged = (static_cast<int>(hdr.width) != curWidth || static_cast<int>(hdr.height) != curHeight);
            const bool isKeyframe = (hdr.flags & sds::lossless::FLAG_KEYFRAME) != 0;
            if (!isKeyframe && (!hasPrev || dimsChanged)) {
                outHashOk = false;
                return false;
            }

            const int w = static_cast<int>(hdr.width);
            const int h = static_cast<int>(hdr.height);
            const int stride = w * 4;
            const std::size_t frameBytes = static_cast<std::size_t>(stride) * static_cast<std::size_t>(h);
            const int tilesX = (w + sds::lossless::TILE_SIZE - 1) / sds::lossless::TILE_SIZE;
            const int tilesY = (h + sds::lossless::TILE_SIZE - 1) / sds::lossless::TILE_SIZE;
            const std::size_t totalTiles = static_cast<std::size_t>(tilesX) * static_cast<std::size_t>(tilesY);
            const int segsX = (w + 255) / 256;
            if (isKeyframe && (parsed.header.copy_rect_count != 0 || parsed.header.dirty_tile_count != totalTiles)) {
                outHashOk = false;
                return false;
            }

            std::vector<sds::lossless::gpu_tile_desc_t> descs;
            if (!sds::lossless::build_dirty_tile_descs(parsed, packet, descs)) {
                outHashOk = false;
                return false;
            }
            if (isKeyframe) {
                for (const auto& d : descs) {
                    if (d.mode == static_cast<std::uint32_t>(sds::lossless::tile_mode_e::ycocgr_temporal_rice)) {
                        outHashOk = false;
                        return false;
                    }
                }
            }

            while (!stopFlag.load(std::memory_order_acquire)) {
                if (dispatch_semaphore_wait(inflightSem, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_MSEC)) == 0) {
                    break;
                }
            }
            if (stopFlag.load(std::memory_order_acquire)) {
                outHashOk = false;
                return false;
            }

            const int slotIdx = static_cast<int>(ringIdx % kInFlight);
            ++ringIdx;
            FrameRes& res = ring[slotIdx];

            const std::size_t segBytes = static_cast<std::size_t>(h) * static_cast<std::size_t>(std::max(segsX, 1)) * sizeof(std::uint32_t);
            if (frameBytes > capFrameBytes || segBytes > capSegStateBytes) {
                int extraAcquired = 0;
                while (extraAcquired < kInFlight - 1) {
                    if (stopFlag.load(std::memory_order_acquire)) {
                        for (int k = 0; k < extraAcquired + 1; ++k) {
                            dispatch_semaphore_signal(inflightSem);
                        }
                        outHashOk = false;
                        return false;
                    }
                    if (dispatch_semaphore_wait(inflightSem, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_MSEC)) == 0) {
                        ++extraAcquired;
                    }
                }
                if (lastCmd) {
                    [lastCmd waitUntilCompleted];
                    [lastCmd release];
                    lastCmd = nil;
                }
                const bool fbOk = ensureFrameBuffersOnly(w, h) && ensureSegCrcState(h, segsX);
                for (int k = 0; k < extraAcquired; ++k) {
                    dispatch_semaphore_signal(inflightSem);
                }
                if (!fbOk) {
                    dispatch_semaphore_signal(inflightSem);
                    outHashOk = false;
                    hasPrev = false;
                    crcStateValid = false;
                    return false;
                }
            }

            if (!ensureRingRes(res, h, segsX, len, descs.size())) {
                dispatch_semaphore_signal(inflightSem);
                outHashOk = false;
                hasPrev = false;
                crcStateValid = false;
                return false;
            }

            std::memcpy([res.packetBuf contents], packet, len);
            if (!descs.empty()) {
                std::memcpy([res.tileDescBuf contents], descs.data(), descs.size() * sizeof(sds::lossless::gpu_tile_desc_t));
            }
            *static_cast<std::uint32_t*>([res.errFlagBuf contents]) = 0u;

            auto* params = static_cast<MetalDecodeParams*>([res.paramsBuf contents]);
            std::memset(params, 0, sizeof(*params));
            params->width = hdr.width;
            params->height = hdr.height;
            params->stride = static_cast<std::uint32_t>(stride);
            params->copy_rect_count = static_cast<std::uint32_t>(std::min<std::size_t>(parsed.copy_rects.size(), sds::lossless::MAX_COPY_RECTS));
            params->dirty_tile_count = static_cast<std::uint32_t>(descs.size());
            for (std::uint32_t i = 0; i < params->copy_rect_count; ++i) {
                params->copy_rects[i].src_x = parsed.copy_rects[i].src_x;
                params->copy_rects[i].src_y = parsed.copy_rects[i].src_y;
                params->copy_rects[i].dst_x = parsed.copy_rects[i].dst_x;
                params->copy_rects[i].dst_y = parsed.copy_rects[i].dst_y;
                params->copy_rects[i].w = parsed.copy_rects[i].w;
                params->copy_rects[i].h = parsed.copy_rects[i].h;
            }

            const bool useCopyRects = (!isKeyframe && params->copy_rect_count > 0u);
            id<MTLBuffer> dstBuf = (!isKeyframe && !useCopyRects) ? prevBgra : currBgra;

            const bool needCrc = (verifyHash && hdr.hash_algo == sds::lossless::hash_algo_e::crc32c);
            bool anyRowDirty = false;
            if (needCrc) {
                auto* dirtyRows = static_cast<std::uint8_t*>([res.dirtyRowsBuf contents]);
                const bool allDirty = isKeyframe || dimsChanged || !crcStateValid;
                if (allDirty) {
                    std::memset(dirtyRows, 1, static_cast<std::size_t>(h));
                    anyRowDirty = (h > 0);
                } else {
                    std::memset(dirtyRows, 0, static_cast<std::size_t>(h));
                    for (std::uint32_t i = 0; i < params->copy_rect_count; ++i) {
                        const auto& r = params->copy_rects[i];
                        const int y0 = std::min<int>(static_cast<int>(r.dst_y), h);
                        const int y1 = std::min<int>(static_cast<int>(r.dst_y + r.h), h);
                        if (y1 > y0) {
                            std::memset(dirtyRows + y0, 1, static_cast<std::size_t>(y1 - y0));
                            anyRowDirty = true;
                        }
                    }
                    for (const auto& d : descs) {
                        const int y0 = std::min<int>(static_cast<int>(d.tile_y), h);
                        const int y1 = std::min<int>(static_cast<int>(d.tile_y + d.tile_h), h);
                        if (y1 > y0) {
                            std::memset(dirtyRows + y0, 1, static_cast<std::size_t>(y1 - y0));
                            anyRowDirty = true;
                        }
                    }
                }
            }

            id<MTLCommandBuffer> cmd = [queue commandBuffer];
            if (!cmd) {
                dispatch_semaphore_signal(inflightSem);
                hasPrev = false;
                crcStateValid = false;
                outHashOk = false;
                return false;
            }
            if (useCopyRects) {
                id<MTLBlitCommandEncoder> copyBlit = [cmd blitCommandEncoder];
                [copyBlit copyFromBuffer:prevBgra
                            sourceOffset:0
                                toBuffer:currBgra
                       destinationOffset:0
                                    size:frameBytes];
                [copyBlit endEncoding];
            }
            if (useCopyRects || !descs.empty() || (needCrc && anyRowDirty)) {
                id<MTLComputeCommandEncoder> ce = [cmd computeCommandEncoder];
                if (useCopyRects) {
                    [ce setComputePipelineState:psoCopyRects];
                    [ce setBuffer:prevBgra offset:0 atIndex:0];
                    [ce setBuffer:currBgra offset:0 atIndex:1];
                    [ce setBuffer:res.paramsBuf offset:0 atIndex:2];
                    for (std::uint32_t i = 0; i < params->copy_rect_count; ++i) {
                        const auto& r = params->copy_rects[i];
                        if (r.w == 0u || r.h == 0u) {
                            continue;
                        }
                        if (i > 0u) {
                            [ce memoryBarrierWithScope:MTLBarrierScopeBuffers];
                        }
                        [ce setBytes:&i length:sizeof(i) atIndex:3];
                        [ce dispatchThreads:MTLSizeMake(r.w, r.h, 1)
                      threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
                    }
                }
                if (!descs.empty()) {
                    if (useCopyRects) {
                        [ce memoryBarrierWithScope:MTLBarrierScopeBuffers];
                    }
                    const NSUInteger gx = std::min<NSUInteger>(descs.size(), 256u);
                    const NSUInteger gy = (descs.size() + 255u) / 256u;
                    [ce setComputePipelineState:psoDecodeTiles];
                    [ce setBuffer:res.packetBuf offset:0 atIndex:0];
                    [ce setBuffer:res.tileDescBuf offset:0 atIndex:1];
                    [ce setBuffer:dstBuf offset:0 atIndex:2];
                    [ce setBuffer:res.paramsBuf offset:0 atIndex:3];
                    [ce setBuffer:res.errFlagBuf offset:0 atIndex:4];
                    [ce dispatchThreadgroups:MTLSizeMake(gx, gy, 1)
                       threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
                }
                if (needCrc && anyRowDirty) {
                    if (useCopyRects || !descs.empty()) {
                        [ce memoryBarrierWithScope:MTLBarrierScopeBuffers];
                    }
                    [ce setComputePipelineState:psoCrc32c];
                    [ce setBuffer:dstBuf offset:0 atIndex:0];
                    [ce setBuffer:segCrcStateBuf offset:0 atIndex:1];
                    [ce setBuffer:crcTableBuf offset:0 atIndex:2];
                    [ce setBuffer:res.paramsBuf offset:0 atIndex:3];
                    [ce setBuffer:res.dirtyRowsBuf offset:0 atIndex:4];
                    [ce dispatchThreadgroups:MTLSizeMake(static_cast<NSUInteger>(segsX), (hdr.height + 31u) / 32u, 1)
                       threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
                }
                [ce endEncoding];
            }
            if (needCrc) {
                id<MTLBlitCommandEncoder> crcBlit = [cmd blitCommandEncoder];
                [crcBlit copyFromBuffer:segCrcStateBuf
                           sourceOffset:0
                               toBuffer:res.segCrcBuf
                      destinationOffset:0
                                   size:segBytes];
                [crcBlit endEncoding];
                crcStateValid = true;
            } else {
                crcStateValid = false;
            }

            curWidth = w;
            curHeight = h;
            hasPrev = true;
            if (dstBuf == currBgra) {
                std::swap(prevBgra, currBgra);
            }
            const std::uint64_t seq = ++frameSeq;
            const std::array<std::uint8_t, 32> expectedHash = hdr.frame_hash;
            const auto hashAlgo = hdr.hash_algo;

            [lastCmd release];
            lastCmd = [cmd retain];

            if (synchronous) {
                [cmd commit];
                [cmd waitUntilCompleted];
                recordCompletedCmdMetrics(cmd);
                bool cmdOk = false;
                bool hashOk = false;
                evaluateCompletedFrame(cmd, res, dstBuf, w, h, stride, verifyHash, hashAlgo, expectedHash,
                                       cmdOk, hashOk, outCombinedCrc, outHashUs);
                dispatch_semaphore_signal(inflightSem);
                if (!cmdOk) {
                    outHashOk = false;
                    hasPrev = false;
                    crcStateValid = false;
                    return false;
                }
                if (!hashOk) {
                    hasPrev = false;
                    crcStateValid = false;
                }
                outHashOk = hashOk;
                return true;
            }

            id<MTLBuffer> retainedDst = [dstBuf retain];
            FrameRes* resPtr = &res;
            Impl* implPtr = this;
            dispatch_semaphore_t sem = inflightSem;
            LosslessMetalRenderer* ownerPtr = owner;
            [cmd addCompletedHandler:^(id<MTLCommandBuffer> completedCmd) {
                recordCompletedCmdMetrics(completedCmd);
                bool cmdOk = false;
                bool hashOk = false;
                std::uint64_t hUs = 0;
                evaluateCompletedFrame(completedCmd, *resPtr, retainedDst, w, h, stride, verifyHash, hashAlgo, expectedHash,
                                       cmdOk, hashOk, nullptr, hUs);
                implPtr->lastHashUsAtomic.store(hUs, std::memory_order_relaxed);
                if (!cmdOk || !hashOk) {
                    implPtr->faultGen.fetch_add(1, std::memory_order_acq_rel);
                    implPtr->asyncFaults.fetch_add(1, std::memory_order_acq_rel);
                } else if (curFaultGen == implPtr->faultGen.load(std::memory_order_acquire)) {
                    if (ownerPtr) {
                        ownerPtr->publishFrame(retainedDst, w, h, seq);
                    }
                }
                [retainedDst release];
                dispatch_semaphore_signal(sem);
            }];

            [cmd commit];
            outHashOk = true;
            outHashUs = lastHashUsAtomic.load(std::memory_order_relaxed);
            return true;
        }
    }

    bool decodeHeadlessFrame(const std::vector<std::uint8_t>* pkt,
                             bool synchronous,
                             std::uint32_t* outCrc,
                             bool& outHashOk,
                             sds::lossless::hash_algo_e& outAlgo)
    {
        if (!pkt || pkt->size() < sds::lossless::HEADER_SIZE) {
            return false;
        }
        sds::lossless::frame_header_t hdr {};
        if (!sds::lossless::parse_frame_header(pkt->data(), pkt->size(), hdr)) {
            return false;
        }
        outAlgo = hdr.hash_algo;
        std::uint64_t hashUs = 0;
        return gpuDecodeFrame(pkt->data(), pkt->size(), hdr, true, synchronous, outHashOk, outCrc, hashUs);
    }

    bool copyFinalHeadlessBgra(std::vector<std::uint8_t>& outFinalBgra,
                               int& outWidth,
                               int& outHeight) const
    {
        if (!hasPrev || !prevBgra || curWidth <= 0 || curHeight <= 0) {
            return false;
        }
        outWidth = curWidth;
        outHeight = curHeight;
        const std::size_t bytes = static_cast<std::size_t>(outWidth) * static_cast<std::size_t>(outHeight) * 4u;
        outFinalBgra.resize(bytes);
        // Note: gpuDecodeFrame swapped currBgra into prevBgra at the end of the last non-in-place frame.
        std::memcpy(outFinalBgra.data(), [prevBgra contents], bytes);
        return true;
    }
};

LosslessMetalRenderer::~LosslessMetalRenderer()
{
    stopWaiting();
    delete m_Impl;
    m_Impl = nullptr;
}

bool LosslessMetalRenderer::initialize(SDL_Window* window,
                                       int width,
                                       int height,
                                       bool enableVsync,
                                       Overlay::OverlayManager* overlayManager,
                                       bool preferGpuCompute)
{
    m_Window = window;
    m_StreamWidth.store(width, std::memory_order_release);
    m_StreamHeight.store(height, std::memory_order_release);
    m_EnableVsync = enableVsync;
    m_OverlayManager = overlayManager;
    m_CpuDecoder.set_expected_size(width, height);

    m_Impl = new Impl();
    m_Impl->owner = this;
    m_Impl->expectedWidth = width;
    m_Impl->expectedHeight = height;
    if (!m_Impl->init(false, window, enableVsync)) {
        delete m_Impl;
        m_Impl = nullptr;
        return false;
    }
    m_GpuPipelineReady = true;
    m_UsingGpuCompute.store(preferGpuCompute, std::memory_order_release);

    {
        std::lock_guard lock(m_RenderMutex);
        m_StopRender = false;
        m_ForceRedraw = false;
        m_PublishedSeq = 0;
        m_RenderedSeq = 0;
        m_PublishedBuf = nil;
        m_PublishedW = 0;
        m_PublishedH = 0;
    }
    m_RenderThread = std::thread(&LosslessMetalRenderer::renderThreadLoop, this);
    return true;
}

std::uint32_t LosslessMetalRenderer::takeAsyncFaults()
{
    return m_Impl ? m_Impl->asyncFaults.exchange(0, std::memory_order_acq_rel) : 0u;
}

void LosslessMetalRenderer::setStreamSize(int width, int height)
{
    if (m_Impl) {
        std::lock_guard<std::mutex> decodeLock(m_Impl->decodeMutex);
        m_Impl->drainInFlight();
        m_Impl->expectedWidth = width;
        m_Impl->expectedHeight = height;
        m_Impl->hasPrev = false;
        m_Impl->crcStateValid = false;
        m_StreamWidth.store(width, std::memory_order_release);
        m_StreamHeight.store(height, std::memory_order_release);
        m_CpuDecoder.set_expected_size(width, height);
        return;
    }
    m_StreamWidth.store(width, std::memory_order_release);
    m_StreamHeight.store(height, std::memory_order_release);
    m_CpuDecoder.set_expected_size(width, height);
}

void LosslessMetalRenderer::publishFrame(void* mtlBufferPtr, int w, int h, std::uint64_t seq)
{
    id<MTLBuffer> buf = static_cast<id<MTLBuffer>>(mtlBufferPtr);
    if (!buf) {
        return;
    }
    // The render thread draws w x h pixels from this buffer: only the active stream size
    // is ever published, and only from a buffer that really holds that many pixels.
    const int expectedW = m_StreamWidth.load(std::memory_order_acquire);
    const int expectedH = m_StreamHeight.load(std::memory_order_acquire);
    if (w != expectedW || h != expectedH || w <= 0 || h <= 0 ||
        [buf length] < static_cast<NSUInteger>(w) * static_cast<NSUInteger>(h) * 4u) {
        m_RejectedPublishes.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    std::lock_guard lock(m_RenderMutex);
    if (m_StopRender || seq <= m_PublishedSeq) {
        return;
    }
    id<MTLBuffer> oldBuf = static_cast<id<MTLBuffer>>(m_PublishedBuf);
    m_PublishedBuf = [buf retain];
    m_PublishedW = w;
    m_PublishedH = h;
    m_PublishedSeq = seq;
    ++m_PublishedCount;
    [oldBuf release];
    m_RenderCv.notify_one();
}

bool LosslessMetalRenderer::presentPacket(const std::uint8_t* packet,
                                          std::size_t len,
                                          const sds::lossless::frame_header_t& hdr,
                                          bool useGpuCompute,
                                          bool verifyHash,
                                          bool& outHashOk,
                                          std::uint64_t& outDecodeUs,
                                          std::uint64_t& outHashUs)
{
    if (!m_Impl) {
        outHashOk = false;
        return false;
    }
    std::lock_guard<std::mutex> decodeLock(m_Impl->decodeMutex);
    if (m_Impl->stopFlag.load(std::memory_order_acquire) ||
        !matchesStreamSize(hdr,
                           m_StreamWidth.load(std::memory_order_acquire),
                           m_StreamHeight.load(std::memory_order_acquire))) {
        outHashOk = false;
        return false;
    }

    QElapsedTimer timer;
    timer.start();

    if (useGpuCompute && m_GpuPipelineReady) {
        m_UsingGpuCompute.store(true, std::memory_order_release);
        const bool ok = m_Impl->gpuDecodeFrame(packet, len, hdr, verifyHash, false, outHashOk, nullptr, outHashUs);
        outDecodeUs = static_cast<std::uint64_t>(timer.nsecsElapsed() / 1000);
        return ok;
    }

    m_Impl->drainInFlight();
    m_Impl->crcStateValid = false;

    sds::lossless::decode_stats_t stats {};
    if (!m_CpuDecoder.decode_frame(packet, len, verifyHash, nullptr, &stats)) {
        m_UsingGpuCompute.store(false, std::memory_order_release);
        m_Impl->hasPrev = false;
        m_Impl->crcStateValid = false;
        outHashOk = false;
        outDecodeUs = static_cast<std::uint64_t>(timer.nsecsElapsed() / 1000);
        outHashUs = 0;
        return false;
    }
    outHashOk = (!verifyHash || hdr.hash_algo == sds::lossless::hash_algo_e::none) ? true : stats.hash_matched;
    outDecodeUs = static_cast<std::uint64_t>(timer.nsecsElapsed() / 1000);
    outHashUs = stats.hash_us;

    const int w = m_CpuDecoder.width();
    const int h = m_CpuDecoder.height();
    m_UsingGpuCompute.store(false, std::memory_order_release);
    if (!m_Impl->ensureFrameBuffersOnly(w, h)) {
        m_Impl->hasPrev = false;
        m_Impl->crcStateValid = false;
        return false;
    }
    const std::size_t frameBytes = static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u;
    std::memcpy([m_Impl->prevBgra contents], m_CpuDecoder.current_bgra(), frameBytes);
    m_Impl->curWidth = w;
    m_Impl->curHeight = h;
    m_Impl->hasPrev = true;
    m_Impl->crcStateValid = false;
    const std::uint64_t seq = ++m_Impl->frameSeq;
    publishFrame(m_Impl->prevBgra, w, h, seq);
    return true;
}

void LosslessMetalRenderer::renderOnMainThread()
{
    // Presentation runs on m_RenderThread so nextDrawable() never stalls main-thread input dispatch.
}

void LosslessMetalRenderer::renderThreadLoop()
{
    while (true) {
        {
            std::unique_lock lock(m_RenderMutex);
            m_RenderCv.wait(lock, [this]() {
                return m_StopRender || (m_PublishedSeq != m_RenderedSeq) || m_ForceRedraw;
            });
            if (m_StopRender) {
                break;
            }
            m_ForceRedraw = false;
        }

        if (!m_Impl || !m_Impl->metalLayer) {
            continue;
        }

        @autoreleasepool {
            int outW = 0, outH = 0;
            SDL_Metal_GetDrawableSize(m_Window, &outW, &outH);
            if (outW > 0 && outH > 0) {
                const CGSize curSize = m_Impl->metalLayer.drawableSize;
                if (static_cast<int>(curSize.width) != outW || static_cast<int>(curSize.height) != outH) {
                    m_Impl->metalLayer.drawableSize = CGSizeMake(outW, outH);
                }
            }

            id<CAMetalDrawable> drawable = [m_Impl->metalLayer nextDrawable];
            if (!drawable) {
                continue;
            }

            id<MTLBuffer> activeBuf = nil;
            int vw = 0;
            int vh = 0;
            {
                std::lock_guard lock(m_RenderMutex);
                if (m_StopRender) {
                    break;
                }
                if (m_PublishedBuf) {
                    activeBuf = [static_cast<id<MTLBuffer>>(m_PublishedBuf) retain];
                    vw = m_PublishedW;
                    vh = m_PublishedH;
                }
                m_RenderedSeq = m_PublishedSeq;
            }

            // Update any dirty overlays
            for (int i = 0; i < Overlay::OverlayMax; ++i) {
                const auto type = static_cast<Overlay::OverlayType>(i);
                if (!m_OverlayDirty[i].exchange(false, std::memory_order_acq_rel)) {
                    continue;
                }
                [m_Impl->overlayTex[i] release];
                m_Impl->overlayTex[i] = nil;
                if (!m_OverlayManager || !m_OverlayManager->isOverlayEnabled(type)) {
                    continue;
                }
                SDL_Surface* surf = m_OverlayManager->getUpdatedOverlaySurface(type);
                if (!surf) {
                    continue;
                }
                MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                                width:static_cast<NSUInteger>(surf->w)
                                                                                               height:static_cast<NSUInteger>(surf->h)
                                                                                            mipmapped:NO];
#if defined(__x86_64__)
                td.storageMode = m_Impl->unifiedMem ? MTLStorageModeShared : MTLStorageModeManaged;
#else
                td.storageMode = MTLStorageModeShared;
#endif
                td.usage = MTLTextureUsageShaderRead;
                m_Impl->overlayTex[i] = [m_Impl->device newTextureWithDescriptor:td];
                if (m_Impl->overlayTex[i]) {
                    [m_Impl->overlayTex[i] replaceRegion:MTLRegionMake2D(0, 0, static_cast<NSUInteger>(surf->w), static_cast<NSUInteger>(surf->h))
                                             mipmapLevel:0
                                               withBytes:surf->pixels
                                             bytesPerRow:static_cast<NSUInteger>(surf->pitch)];
                }
                if (type == Overlay::OverlayStatusUpdate) {
                    m_Impl->overlayRect[i] = {outW - surf->w - 10, outH - surf->h - 10, surf->w, surf->h};
                } else {
                    m_Impl->overlayRect[i] = {10, 10, surf->w, surf->h};
                }
                SDL_FreeSurface(surf);
            }

            MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = drawable.texture;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);

            id<MTLCommandBuffer> cmd = [m_Impl->queue commandBuffer];
            id<MTLRenderCommandEncoder> re = cmd ? [cmd renderCommandEncoderWithDescriptor:rpd] : nil;

            if (!cmd || !re) {
                [activeBuf release];
                continue;
            }

            if (activeBuf && vw > 0 && vh > 0 && outW > 0 && outH > 0) {
                SDL_Rect src {0, 0, vw, vh};
                SDL_Rect dst {0, 0, outW, outH};
                StreamUtils::scaleSourceToDestinationSurface(&src, &dst);

                const float left = (2.0f * dst.x) / outW - 1.0f;
                const float right = (2.0f * (dst.x + dst.w)) / outW - 1.0f;
                const float top = 1.0f - (2.0f * dst.y) / outH;
                const float bottom = 1.0f - (2.0f * (dst.y + dst.h)) / outH;
                const float verts[16] = {
                    left, bottom, 0.0f, 1.0f,
                    right, bottom, 1.0f, 1.0f,
                    left, top, 0.0f, 0.0f,
                    right, top, 1.0f, 0.0f,
                };
                const bool exact1to1 = (dst.w == vw && dst.h == vh);
                const BufVideoParams vp {
                    static_cast<std::uint32_t>(vw),
                    static_cast<std::uint32_t>(vh),
                    static_cast<std::uint32_t>(vw),
                    0u,
                };
                [re setRenderPipelineState:exact1to1 ? m_Impl->psoVideoBufNearest : m_Impl->psoVideoBufLinear];
                [re setVertexBytes:verts length:sizeof(verts) atIndex:0];
                [re setFragmentBuffer:activeBuf offset:0 atIndex:0];
                [re setFragmentBytes:&vp length:sizeof(vp) atIndex:1];
                [re drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
            }

            for (int i = 0; i < Overlay::OverlayMax; ++i) {
                const auto type = static_cast<Overlay::OverlayType>(i);
                if (m_OverlayManager && m_OverlayManager->isOverlayEnabled(type) && m_Impl->overlayTex[i] && outW > 0 && outH > 0) {
                    const int ow = m_Impl->overlayRect[i].w;
                    const int oh = m_Impl->overlayRect[i].h;
                    const SDL_Rect r = (type == Overlay::OverlayStatusUpdate)
                        ? SDL_Rect {outW - ow - 10, outH - oh - 10, ow, oh}
                        : SDL_Rect {10, 10, ow, oh};
                    const float left = (2.0f * r.x) / outW - 1.0f;
                    const float right = (2.0f * (r.x + r.w)) / outW - 1.0f;
                    const float top = 1.0f - (2.0f * r.y) / outH;
                    const float bottom = 1.0f - (2.0f * (r.y + r.h)) / outH;
                    const float verts[16] = {
                        left, bottom, 0.0f, 1.0f,
                        right, bottom, 1.0f, 1.0f,
                        left, top, 0.0f, 0.0f,
                        right, top, 1.0f, 0.0f,
                    };
                    [re setRenderPipelineState:m_Impl->psoOverlay];
                    [re setVertexBytes:verts length:sizeof(verts) atIndex:0];
                    [re setFragmentTexture:m_Impl->overlayTex[i] atIndex:0];
                    [re drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
                }
            }

            [re endEncoding];
            if (ClientGpuMetrics::isEnabled()) {
                [cmd addCompletedHandler:^(id<MTLCommandBuffer> completedCmd) {
                    recordCompletedCmdMetrics(completedCmd);
                }];
            }
            [cmd presentDrawable:drawable];
            [cmd commit];
            [activeBuf release];
            m_OwnRendered.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

void LosslessMetalRenderer::stopWaiting()
{
    if (m_Impl) {
        m_Impl->stopFlag.store(true, std::memory_order_release);
    }
    {
        std::lock_guard lock(m_RenderMutex);
        m_StopRender = true;
    }
    m_RenderCv.notify_all();
    if (m_RenderThread.joinable()) {
        m_RenderThread.join();
    }
    if (m_Impl) {
        std::lock_guard<std::mutex> decodeLock(m_Impl->decodeMutex);
        m_Impl->drainInFlight();
    }
    {
        std::lock_guard lock(m_RenderMutex);
        id<MTLBuffer> oldBuf = static_cast<id<MTLBuffer>>(m_PublishedBuf);
        m_PublishedBuf = nil;
        [oldBuf release];
    }
}

bool LosslessMetalRenderer::notifyWindowChanged(PWINDOW_STATE_CHANGE_INFO info)
{
    auto unhandled = info->stateChangeFlags;
    unhandled &= ~WINDOW_STATE_CHANGE_SIZE;
    unhandled &= ~WINDOW_STATE_CHANGE_DISPLAY;
    {
        std::lock_guard lock(m_RenderMutex);
        m_ForceRedraw = true;
    }
    m_RenderCv.notify_one();
    return unhandled == 0;
}

void LosslessMetalRenderer::notifyOverlayUpdated(Overlay::OverlayType type)
{
    m_OverlayDirty[type].store(true, std::memory_order_release);
    {
        std::lock_guard lock(m_RenderMutex);
        m_ForceRedraw = true;
    }
    m_RenderCv.notify_one();
}

bool LosslessMetalRenderer::runHeadlessGpuDecodeSelfTest(const std::vector<const std::vector<std::uint8_t>*>& packets,
                                                         std::vector<std::uint8_t>& outFinalBgra,
                                                         int& outWidth,
                                                         int& outHeight,
                                                         std::vector<std::uint32_t>& outCrc32cPerFrame)
{
    Impl impl;
    if (!impl.init(true, nullptr, false)) {
        return false;
    }
    outCrc32cPerFrame.clear();
    for (const auto* pkt : packets) {
        bool hashOk = false;
        std::uint32_t crc = 0;
        sds::lossless::hash_algo_e algo = sds::lossless::hash_algo_e::none;
        if (!impl.decodeHeadlessFrame(pkt, true, &crc, hashOk, algo)) {
            return false;
        }
        if (algo != sds::lossless::hash_algo_e::none && !hashOk) {
            return false;
        }
        outCrc32cPerFrame.push_back(crc);
    }
    return impl.copyFinalHeadlessBgra(outFinalBgra, outWidth, outHeight);
}

bool LosslessMetalRenderer::runHeadlessGpuFaultRecoverySelfTest(const std::vector<const std::vector<std::uint8_t>*>& preFaultPackets,
                                                                const std::vector<std::uint8_t>& corruptPacket,
                                                                const std::vector<std::uint8_t>* postFaultDelta,
                                                                const std::vector<const std::vector<std::uint8_t>*>& recoveryPackets,
                                                                std::uint32_t& outAsyncFaults,
                                                                bool& outPostFaultDeltaRejected,
                                                                std::vector<std::uint8_t>& outFinalBgra,
                                                                int& outWidth,
                                                                int& outHeight)
{
    outAsyncFaults = 0;
    outPostFaultDeltaRejected = false;
    Impl impl;
    if (!impl.init(true, nullptr, false)) {
        return false;
    }
    for (const auto* pkt : preFaultPackets) {
        bool hashOk = false;
        sds::lossless::hash_algo_e algo = sds::lossless::hash_algo_e::none;
        if (!impl.decodeHeadlessFrame(pkt, false, nullptr, hashOk, algo)) {
            return false;
        }
    }
    {
        bool hashOk = false;
        sds::lossless::hash_algo_e algo = sds::lossless::hash_algo_e::none;
        if (!impl.decodeHeadlessFrame(&corruptPacket, false, nullptr, hashOk, algo)) {
            return false;
        }
    }
    impl.drainInFlight();
    outAsyncFaults = impl.asyncFaults.exchange(0, std::memory_order_acq_rel);

    if (postFaultDelta) {
        bool hashOk = false;
        sds::lossless::hash_algo_e algo = sds::lossless::hash_algo_e::none;
        outPostFaultDeltaRejected = !impl.decodeHeadlessFrame(postFaultDelta, false, nullptr, hashOk, algo);
    }

    for (const auto* pkt : recoveryPackets) {
        bool hashOk = false;
        sds::lossless::hash_algo_e algo = sds::lossless::hash_algo_e::none;
        if (!impl.decodeHeadlessFrame(pkt, false, nullptr, hashOk, algo)) {
            return false;
        }
    }
    impl.drainInFlight();
    if (impl.asyncFaults.load(std::memory_order_acquire) != 0u) {
        return false;
    }
    return impl.copyFinalHeadlessBgra(outFinalBgra, outWidth, outHeight);
}

bool LosslessMetalRenderer::runHeadlessPresentSelfTest(int streamWidth,
                                                       int streamHeight,
                                                       bool useGpuCompute,
                                                       const std::vector<const std::vector<std::uint8_t>*>& packets,
                                                       HeadlessPresentResult& out)
{
    out = HeadlessPresentResult {};
    LosslessMetalRenderer r;
    r.m_StreamWidth.store(streamWidth, std::memory_order_release);
    r.m_StreamHeight.store(streamHeight, std::memory_order_release);
    r.m_CpuDecoder.set_expected_size(streamWidth, streamHeight);
    r.m_Impl = new Impl();
    r.m_Impl->owner = &r;
    r.m_Impl->expectedWidth = streamWidth;
    r.m_Impl->expectedHeight = streamHeight;
    if (!r.m_Impl->init(true, nullptr, false)) {
        return false;
    }
    r.m_GpuPipelineReady = true;

    for (const auto* pkt : packets) {
        sds::lossless::frame_header_t hdr {};
        if (!pkt || !sds::lossless::parse_frame_header(pkt->data(), pkt->size(), hdr)) {
            out.accepted.push_back(false);
            continue;
        }
        bool hashOk = false;
        std::uint64_t decodeUs = 0;
        std::uint64_t hashUs = 0;
        out.accepted.push_back(r.presentPacket(pkt->data(), pkt->size(), hdr, useGpuCompute, true,
                                               hashOk, decodeUs, hashUs));
    }
    r.m_Impl->drainInFlight();
    out.asyncFaults = r.takeAsyncFaults();
    out.rejectedPublishes = r.m_RejectedPublishes.load(std::memory_order_relaxed);
    {
        std::lock_guard lock(r.m_RenderMutex);
        out.publishedFrames = r.m_PublishedCount;
        out.publishedWidth = r.m_PublishedW;
        out.publishedHeight = r.m_PublishedH;
        if (r.m_PublishedBuf && r.m_PublishedW > 0 && r.m_PublishedH > 0) {
            id<MTLBuffer> buf = static_cast<id<MTLBuffer>>(r.m_PublishedBuf);
            const std::size_t bytes = static_cast<std::size_t>(r.m_PublishedW) * static_cast<std::size_t>(r.m_PublishedH) * 4u;
            out.publishedBgra.assign(static_cast<const std::uint8_t*>([buf contents]),
                                     static_cast<const std::uint8_t*>([buf contents]) + bytes);
        }
    }
    for (int i = 0; i < Impl::kInFlight; ++i) {
        out.maxRingPacketBytes = std::max(out.maxRingPacketBytes, r.m_Impl->ring[i].capPacketBytes);
    }
    return true;
}

bool LosslessMetalRenderer::runHeadlessDynamicResizeSelfTest(int initialWidth,
                                                             int initialHeight,
                                                             int resizedWidth,
                                                             int resizedHeight,
                                                             bool useGpuCompute,
                                                             const std::vector<const std::vector<std::uint8_t>*>& preResizePackets,
                                                             const std::vector<const std::vector<std::uint8_t>*>& postResizePackets,
                                                             HeadlessPresentResult& out)
{
    out = HeadlessPresentResult {};
    LosslessMetalRenderer r;
    r.m_StreamWidth.store(initialWidth, std::memory_order_release);
    r.m_StreamHeight.store(initialHeight, std::memory_order_release);
    r.m_CpuDecoder.set_expected_size(initialWidth, initialHeight);
    r.m_Impl = new Impl();
    r.m_Impl->owner = &r;
    r.m_Impl->expectedWidth = initialWidth;
    r.m_Impl->expectedHeight = initialHeight;
    if (!r.m_Impl->init(true, nullptr, false)) {
        return false;
    }
    r.m_GpuPipelineReady = true;

    auto runBatch = [&](const std::vector<const std::vector<std::uint8_t>*>& batch) {
        for (const auto* pkt : batch) {
            sds::lossless::frame_header_t hdr {};
            if (!pkt || !sds::lossless::parse_frame_header(pkt->data(), pkt->size(), hdr)) {
                out.accepted.push_back(false);
                continue;
            }
            bool hashOk = false;
            std::uint64_t decodeUs = 0;
            std::uint64_t hashUs = 0;
            out.accepted.push_back(r.presentPacket(pkt->data(), pkt->size(), hdr, useGpuCompute, true,
                                                   hashOk, decodeUs, hashUs));
        }
    };

    runBatch(preResizePackets);
    r.setStreamSize(resizedWidth, resizedHeight);
    runBatch(postResizePackets);

    r.m_Impl->drainInFlight();
    out.asyncFaults = r.takeAsyncFaults();
    out.rejectedPublishes = r.m_RejectedPublishes.load(std::memory_order_relaxed);
    {
        std::lock_guard lock(r.m_RenderMutex);
        out.publishedFrames = r.m_PublishedCount;
        out.publishedWidth = r.m_PublishedW;
        out.publishedHeight = r.m_PublishedH;
        if (r.m_PublishedBuf && r.m_PublishedW > 0 && r.m_PublishedH > 0) {
            id<MTLBuffer> buf = static_cast<id<MTLBuffer>>(r.m_PublishedBuf);
            const std::size_t bytes = static_cast<std::size_t>(r.m_PublishedW) * static_cast<std::size_t>(r.m_PublishedH) * 4u;
            out.publishedBgra.assign(static_cast<const std::uint8_t*>([buf contents]),
                                     static_cast<const std::uint8_t*>([buf contents]) + bytes);
        }
    }
    for (int i = 0; i < Impl::kInFlight; ++i) {
        out.maxRingPacketBytes = std::max(out.maxRingPacketBytes, r.m_Impl->ring[i].capPacketBytes);
    }
    return true;
}

bool LosslessMetalRenderer::runHeadlessConcurrentStopAndResizeSelfTest(int w1,
                                                                       int h1,
                                                                       int w2,
                                                                       int h2,
                                                                       const std::vector<std::uint8_t>& key1,
                                                                       const std::vector<std::uint8_t>& delta1,
                                                                       const std::vector<std::uint8_t>& key2,
                                                                       const std::vector<std::uint8_t>& delta2)
{
    sds::lossless::frame_header_t hdrKey1 {}, hdrDelta1 {}, hdrKey2 {}, hdrDelta2 {};
    if (!sds::lossless::parse_frame_header(key1.data(), key1.size(), hdrKey1) ||
        !sds::lossless::parse_frame_header(delta1.data(), delta1.size(), hdrDelta1) ||
        !sds::lossless::parse_frame_header(key2.data(), key2.size(), hdrKey2) ||
        !sds::lossless::parse_frame_header(delta2.data(), delta2.size(), hdrDelta2)) {
        return false;
    }

    for (int iter = 0; iter < 24; ++iter) {
        LosslessMetalRenderer r;
        r.m_StreamWidth.store(w1, std::memory_order_release);
        r.m_StreamHeight.store(h1, std::memory_order_release);
        r.m_CpuDecoder.set_expected_size(w1, h1);
        r.m_Impl = new Impl();
        r.m_Impl->owner = &r;
        r.m_Impl->expectedWidth = w1;
        r.m_Impl->expectedHeight = h1;
        if (!r.m_Impl->init(true, nullptr, false)) {
            return false;
        }
        r.m_GpuPipelineReady = true;

        const bool useGpu = (iter % 2) == 0;
        std::atomic_bool workerStarted {false};
        std::atomic_bool stopRequested {false};

        std::thread decodeThread([&]() {
            workerStarted.store(true, std::memory_order_release);
            for (int step = 0; step < 32 && !stopRequested.load(std::memory_order_acquire); ++step) {
                bool hashOk = false;
                std::uint64_t decodeUs = 0;
                std::uint64_t hashUs = 0;
                const bool alternateGpu = useGpu ? ((step % 5) != 4) : ((step % 5) == 4);
                if ((step % 2) == 0) {
                    r.setStreamSize(w1, h1);
                    r.presentPacket(key1.data(), key1.size(), hdrKey1, alternateGpu, true, hashOk, decodeUs, hashUs);
                    r.presentPacket(delta1.data(), delta1.size(), hdrDelta1, alternateGpu, true, hashOk, decodeUs, hashUs);
                } else {
                    r.setStreamSize(w2, h2);
                    r.presentPacket(key2.data(), key2.size(), hdrKey2, alternateGpu, true, hashOk, decodeUs, hashUs);
                    r.presentPacket(delta2.data(), delta2.size(), hdrDelta2, alternateGpu, true, hashOk, decodeUs, hashUs);
                }
            }
        });

        while (!workerStarted.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1 + (iter % 4)));
        r.stopWaiting();
        stopRequested.store(true, std::memory_order_release);
        decodeThread.join();

        if (r.takeAsyncFaults() != 0u || r.m_RejectedPublishes.load(std::memory_order_relaxed) != 0u) {
            return false;
        }
    }
    return true;
}

bool LosslessMetalRenderer::runHeadlessInnerChecksSelfTest(int streamWidth,
                                                           int streamHeight,
                                                           const std::vector<std::uint8_t>& wrongSizePacket,
                                                           HeadlessInnerCheckResult& out)
{
    out = HeadlessInnerCheckResult {};
    sds::lossless::frame_header_t hdr {};
    if (!sds::lossless::parse_frame_header(wrongSizePacket.data(), wrongSizePacket.size(), hdr) ||
        (static_cast<int>(hdr.width) == streamWidth && static_cast<int>(hdr.height) == streamHeight)) {
        return false;
    }

    LosslessMetalRenderer r;
    r.m_StreamWidth.store(streamWidth, std::memory_order_release);
    r.m_StreamHeight.store(streamHeight, std::memory_order_release);
    r.m_CpuDecoder.set_expected_size(streamWidth, streamHeight);
    r.m_Impl = new Impl();
    r.m_Impl->owner = &r;
    r.m_Impl->expectedWidth = streamWidth;
    r.m_Impl->expectedHeight = streamHeight;
    if (!r.m_Impl->init(true, nullptr, false)) {
        return false;
    }
    r.m_GpuPipelineReady = true;

    bool hashOk = false;
    std::uint64_t hashUs = 0;
    out.ringAcceptedWrongSize = r.m_Impl->gpuDecodeFrame(wrongSizePacket.data(), wrongSizePacket.size(), hdr,
                                                         true, true, hashOk, nullptr, hashUs);
    sds::lossless::frame_header_t claimed = hdr;
    claimed.width = static_cast<std::uint32_t>(streamWidth);
    claimed.height = static_cast<std::uint32_t>(streamHeight);
    out.ringAcceptedMismatchedHeader = r.m_Impl->gpuDecodeFrame(wrongSizePacket.data(), wrongSizePacket.size(), claimed,
                                                                true, true, hashOk, nullptr, hashUs);
    r.m_Impl->drainInFlight();
    for (int i = 0; i < Impl::kInFlight; ++i) {
        out.ringPacketBytes = std::max(out.ringPacketBytes, r.m_Impl->ring[i].capPacketBytes);
    }

    @autoreleasepool {
        const NSUInteger goodBytes = static_cast<NSUInteger>(streamWidth) * static_cast<NSUInteger>(streamHeight) * 4u;
        const NSUInteger wrongBytes = static_cast<NSUInteger>(hdr.width) * static_cast<NSUInteger>(hdr.height) * 4u;
        id<MTLBuffer> wrongBuf = [r.m_Impl->device newBufferWithLength:wrongBytes options:MTLResourceStorageModeShared];
        id<MTLBuffer> shortBuf = [r.m_Impl->device newBufferWithLength:goodBytes - 4u options:MTLResourceStorageModeShared];
        id<MTLBuffer> goodBuf = [r.m_Impl->device newBufferWithLength:goodBytes options:MTLResourceStorageModeShared];
        if (!wrongBuf || !shortBuf || !goodBuf) {
            [wrongBuf release];
            [shortBuf release];
            [goodBuf release];
            return false;
        }
        auto published = [&r]() {
            std::lock_guard lock(r.m_RenderMutex);
            return r.m_PublishedCount;
        };
        r.publishFrame(wrongBuf, static_cast<int>(hdr.width), static_cast<int>(hdr.height), 1);
        out.publishedWrongSize = published() != 0;
        r.publishFrame(shortBuf, streamWidth, streamHeight, 2);
        out.publishedShortBuffer = published() != 0;
        r.publishFrame(goodBuf, streamWidth, streamHeight, 3);
        out.publishedValid = published() == 1;
        [wrongBuf release];
        [shortBuf release];
        [goodBuf release];
    }
    out.rejectedPublishes = r.m_RejectedPublishes.load(std::memory_order_relaxed);
    out.publishedFrames = r.m_PublishedCount;
    return true;
}
