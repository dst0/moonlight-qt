#include <QtTest>

#include "streaming/video/lossless_codec.h"
#include "streaming/video/lossless_hash.h"
#include "streaming/video/lossless_metal.h"
#include "streaming/video/lossless_render_slots.h"
#include "test_metal_lossless.h"

#include <QAtomicInt>
QAtomicInt g_AsyncLoggingEnabled;

#define SDS_LOSSLESS_NO_BOOST_LOG 1
#include "../../../sunshine/src/sds/lossless_gpu_metal.mm"

#import <Metal/Metal.h>

#include <QFile>

#include <algorithm>
#include <array>
#include <cstring>
#include <future>
#include <vector>

namespace {

struct alignas(16) TestCopyRectParam {
    std::uint32_t src_x, src_y, dst_x, dst_y, w, h, pad0, pad1;
};

struct alignas(16) TestDecodeParams {
    std::uint32_t width, height, stride, copy_rect_count, dirty_tile_count, pad0, pad1, pad2;
    TestCopyRectParam copy_rects[sds::lossless::MAX_COPY_RECTS];
};

struct alignas(16) TestDirtyTileDesc {
    std::uint32_t tile_x, tile_y, tile_w, tile_h, mode, payload_offset, payload_len, pad0;
};

class HeadlessMetalDecoder
{
public:
    bool init(const QString& shaderPath)
    {
        @autoreleasepool {
            m_Device = MTLCreateSystemDefaultDevice();
            if (!m_Device) return false;
            m_Queue = [m_Device newCommandQueue];
            if (!m_Queue) return false;

            QFile f(shaderPath);
            if (!f.open(QIODevice::ReadOnly)) return false;
            QByteArray src = f.readAll();
            NSString* srcNs = [[NSString alloc] initWithBytes:src.constData()
                                                       length:src.size()
                                                     encoding:NSUTF8StringEncoding];
            NSError* err = nil;
            id<MTLLibrary> lib = [m_Device newLibraryWithSource:srcNs options:nil error:&err];
            [srcNs release];
            if (!lib) {
                qWarning("Metal decode shader compile error: %s",
                         err ? err.localizedDescription.UTF8String : "unknown");
                return false;
            }
            auto makePso = [&](NSString* name) -> id<MTLComputePipelineState> {
                id<MTLFunction> fn = [lib newFunctionWithName:name];
                if (!fn) return nil;
                id<MTLComputePipelineState> pso = [m_Device newComputePipelineStateWithFunction:fn error:nil];
                [fn release];
                return pso;
            };
            m_Copy = makePso(@"cs_copy_rects");
            m_Decode = makePso(@"cs_decode_tiles");
            m_Crc = makePso(@"cs_crc32c_segments");
            [lib release];
            if (!m_Copy || !m_Decode || !m_Crc) return false;

            std::array<std::uint32_t, 256> tbl {};
            for (std::uint32_t i = 0; i < 256; ++i) {
                std::uint32_t c = i;
                for (int k = 0; k < 8; ++k) c = (c & 1u) ? ((c >> 1) ^ 0x82F63B78u) : (c >> 1);
                tbl[i] = c;
            }
            m_CrcTable = [m_Device newBufferWithBytes:tbl.data() length:sizeof(tbl) options:MTLResourceStorageModeShared];
            m_Params = [m_Device newBufferWithLength:sizeof(TestDecodeParams) options:MTLResourceStorageModeShared];
            m_ErrFlag = [m_Device newBufferWithLength:sizeof(std::uint32_t) options:MTLResourceStorageModeShared];
            return m_CrcTable && m_Params && m_ErrFlag;
        }
    }

    ~HeadlessMetalDecoder()
    {
        [m_Prev release];
        [m_Curr release];
        [m_Pkt release];
        [m_Desc release];
        [m_RowCrcs release];
        [m_DirtyRows release];
        [m_CrcTable release];
        [m_Params release];
        [m_ErrFlag release];
        [m_Copy release];
        [m_Decode release];
        [m_Crc release];
        [m_Queue release];
        [m_Device release];
    }

    bool decode(const std::vector<std::uint8_t>& packet,
                std::vector<std::uint8_t>& outBgra,
                sds::lossless::frame_header_t& outHdr,
                bool& outHashOk)
    {
        sds::lossless::parsed_frame_t parsed;
        if (!sds::lossless::parse_frame_packet(packet.data(), packet.size(), parsed)) return false;
        outHdr = parsed.header;

        const bool isKey = (outHdr.flags & sds::lossless::FLAG_KEYFRAME) != 0;
        const int w = outHdr.width, h = outHdr.height, stride = w * 4;
        const bool dimsChanged = (w != m_W || h != m_H);
        if (!isKey && (!m_HasPrev || dimsChanged)) return false;

        const int tilesX = (w + sds::lossless::TILE_SIZE - 1) / sds::lossless::TILE_SIZE;
        const int tilesY = (h + sds::lossless::TILE_SIZE - 1) / sds::lossless::TILE_SIZE;
        const std::size_t totalTiles = static_cast<std::size_t>(tilesX) * static_cast<std::size_t>(tilesY);
        if (isKey && (outHdr.copy_rect_count != 0 || outHdr.dirty_tile_count != totalTiles)) return false;

        std::vector<sds::lossless::gpu_tile_desc_t> descs;
        if (!sds::lossless::build_dirty_tile_descs(parsed, packet.data(), descs)) return false;
        if (isKey) {
            for (const auto& d : descs) {
                if (d.mode == static_cast<std::uint32_t>(sds::lossless::tile_mode_e::ycocgr_temporal_rice)) return false;
            }
        }

        const std::size_t frameBytes = static_cast<std::size_t>(stride) * h;
        if (frameBytes > m_CapFrame) {
            [m_Prev release]; [m_Curr release];
            m_Prev = [m_Device newBufferWithLength:frameBytes options:MTLResourceStorageModeShared];
            m_Curr = [m_Device newBufferWithLength:frameBytes options:MTLResourceStorageModeShared];
            m_CapFrame = frameBytes;
        }
        if (packet.size() > m_CapPkt) {
            [m_Pkt release];
            m_Pkt = [m_Device newBufferWithLength:packet.size() options:MTLResourceStorageModeShared];
            m_CapPkt = packet.size();
        }
        const std::size_t descBytes = std::max<std::size_t>(descs.size(), 1) * sizeof(sds::lossless::gpu_tile_desc_t);
        if (descBytes > m_CapDesc) {
            [m_Desc release];
            m_Desc = [m_Device newBufferWithLength:descBytes options:MTLResourceStorageModeShared];
            m_CapDesc = descBytes;
        }
        const int segsX = (w + 255) / 256;
        const std::size_t rowBytes = static_cast<std::size_t>(h) * static_cast<std::size_t>(segsX) * sizeof(std::uint32_t);
        if (rowBytes > m_CapRow) {
            [m_RowCrcs release];
            m_RowCrcs = [m_Device newBufferWithLength:rowBytes options:MTLResourceStorageModeShared];
            m_CapRow = rowBytes;
            m_CrcValid = false;
        }
        const std::size_t dirtyRowBytes = static_cast<std::size_t>(std::max(h, 1));
        if (dirtyRowBytes > m_CapDirtyRows) {
            [m_DirtyRows release];
            m_DirtyRows = [m_Device newBufferWithLength:dirtyRowBytes options:MTLResourceStorageModeShared];
            m_CapDirtyRows = dirtyRowBytes;
        }

        std::memcpy([m_Pkt contents], packet.data(), packet.size());
        if (!descs.empty()) {
            std::memcpy([m_Desc contents], descs.data(), descs.size() * sizeof(sds::lossless::gpu_tile_desc_t));
        }

        *static_cast<std::uint32_t*>([m_ErrFlag contents]) = 0u;

        auto* params = static_cast<TestDecodeParams*>([m_Params contents]);
        std::memset(params, 0, sizeof(*params));
        params->width = outHdr.width; params->height = outHdr.height; params->stride = static_cast<std::uint32_t>(stride);
        params->copy_rect_count = static_cast<std::uint32_t>(std::min<std::size_t>(parsed.copy_rects.size(), sds::lossless::MAX_COPY_RECTS));
        params->dirty_tile_count = static_cast<std::uint32_t>(descs.size());
        for (std::uint32_t i = 0; i < params->copy_rect_count; ++i) {
            params->copy_rects[i] = { parsed.copy_rects[i].src_x, parsed.copy_rects[i].src_y,
                                      parsed.copy_rects[i].dst_x, parsed.copy_rects[i].dst_y,
                                      parsed.copy_rects[i].w, parsed.copy_rects[i].h, 0, 0 };
        }

        const bool useCopyRects = (!isKey && params->copy_rect_count > 0u);
        id<MTLBuffer> dstBuf = (!isKey && !useCopyRects) ? m_Prev : m_Curr;

        const bool needCrc = (outHdr.hash_algo == sds::lossless::hash_algo_e::crc32c);
        bool anyRowDirty = false;
        if (needCrc) {
            auto* dirtyRows = static_cast<std::uint8_t*>([m_DirtyRows contents]);
            if (isKey || dimsChanged || !m_CrcValid) {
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

        @autoreleasepool {
            id<MTLCommandBuffer> cmd = [m_Queue commandBuffer];
            if (useCopyRects) {
                id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
                [blit copyFromBuffer:m_Prev sourceOffset:0 toBuffer:m_Curr destinationOffset:0 size:frameBytes];
                [blit endEncoding];
            }
            if (useCopyRects || !descs.empty() || (needCrc && anyRowDirty)) {
                id<MTLComputeCommandEncoder> ce = [cmd computeCommandEncoder];
                if (useCopyRects) {
                    [ce setComputePipelineState:m_Copy];
                    [ce setBuffer:m_Prev offset:0 atIndex:0];
                    [ce setBuffer:m_Curr offset:0 atIndex:1];
                    [ce setBuffer:m_Params offset:0 atIndex:2];
                    for (std::uint32_t i = 0; i < params->copy_rect_count; ++i) {
                        const auto& r = params->copy_rects[i];
                        if (r.w == 0u || r.h == 0u) continue;
                        if (i > 0u) [ce memoryBarrierWithScope:MTLBarrierScopeBuffers];
                        [ce setBytes:&i length:sizeof(i) atIndex:3];
                        [ce dispatchThreads:MTLSizeMake(r.w, r.h, 1)
                      threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
                    }
                }
                if (!descs.empty()) {
                    if (useCopyRects) [ce memoryBarrierWithScope:MTLBarrierScopeBuffers];
                    const NSUInteger gx = std::min<NSUInteger>(descs.size(), 256u);
                    const NSUInteger gy = (descs.size() + 255u) / 256u;
                    [ce setComputePipelineState:m_Decode];
                    [ce setBuffer:m_Pkt offset:0 atIndex:0];
                    [ce setBuffer:m_Desc offset:0 atIndex:1];
                    [ce setBuffer:dstBuf offset:0 atIndex:2];
                    [ce setBuffer:m_Params offset:0 atIndex:3];
                    [ce setBuffer:m_ErrFlag offset:0 atIndex:4];
                    [ce dispatchThreadgroups:MTLSizeMake(gx, gy, 1)
                       threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
                }
                if (needCrc && anyRowDirty) {
                    if (useCopyRects || !descs.empty()) [ce memoryBarrierWithScope:MTLBarrierScopeBuffers];
                    [ce setComputePipelineState:m_Crc];
                    [ce setBuffer:dstBuf offset:0 atIndex:0];
                    [ce setBuffer:m_RowCrcs offset:0 atIndex:1];
                    [ce setBuffer:m_CrcTable offset:0 atIndex:2];
                    [ce setBuffer:m_Params offset:0 atIndex:3];
                    [ce setBuffer:m_DirtyRows offset:0 atIndex:4];
                    [ce dispatchThreadgroups:MTLSizeMake(static_cast<NSUInteger>(segsX), (outHdr.height + 31u) / 32u, 1)
                       threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
                }
                [ce endEncoding];
            }
            [cmd commit];
            [cmd waitUntilCompleted];
            if ([cmd status] != MTLCommandBufferStatusCompleted ||
                *static_cast<const std::uint32_t*>([m_ErrFlag contents]) != 0u) {
                m_CrcValid = false;
                return false;
            }
        }
        m_CrcValid = needCrc;

        outBgra.resize(frameBytes);
        std::memcpy(outBgra.data(), [dstBuf contents], frameBytes);

        outHashOk = true;
        if (outHdr.hash_algo == sds::lossless::hash_algo_e::crc32c) {
            const auto* segCrcs = static_cast<const std::uint32_t*>([m_RowCrcs contents]);
            const std::uint32_t combined = sds::lossless::crc32c_combine_row_segments(segCrcs, w, h, 256);
            const std::uint32_t expected =
                static_cast<std::uint32_t>(outHdr.frame_hash[0]) |
                (static_cast<std::uint32_t>(outHdr.frame_hash[1]) << 8) |
                (static_cast<std::uint32_t>(outHdr.frame_hash[2]) << 16) |
                (static_cast<std::uint32_t>(outHdr.frame_hash[3]) << 24);
            outHashOk = (combined == expected);
        } else if (outHdr.hash_algo == sds::lossless::hash_algo_e::blake3) {
            const auto b3 = sds::lossless::blake3_rgb24_from_bgra(outBgra.data(), stride, w, h);
            outHashOk = (b3 == outHdr.frame_hash);
        }

        m_W = w; m_H = h; m_HasPrev = true;
        if (dstBuf == m_Curr) {
            std::swap(m_Prev, m_Curr);
        }
        return true;
    }

private:
    id<MTLDevice> m_Device = nil;
    id<MTLCommandQueue> m_Queue = nil;
    id<MTLComputePipelineState> m_Copy = nil, m_Decode = nil, m_Crc = nil;
    id<MTLBuffer> m_Prev = nil, m_Curr = nil, m_Pkt = nil, m_Desc = nil, m_RowCrcs = nil, m_DirtyRows = nil, m_CrcTable = nil, m_Params = nil, m_ErrFlag = nil;
    std::size_t m_CapFrame = 0, m_CapPkt = 0, m_CapDesc = 0, m_CapRow = 0, m_CapDirtyRows = 0;
    int m_W = 0, m_H = 0;
    bool m_HasPrev = false;
    bool m_CrcValid = false;
};

std::vector<std::uint8_t> makeRichDesktopBgra(int w, int h, int seed)
{
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(w) * h * 4u);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const std::size_t idx = (static_cast<std::size_t>(y) * w + x) * 4u;
            std::uint8_t r = 0, g = 0, b = 0;
            if (y < h / 4) {
                // Solid quadrant
                r = 24; g = 42; b = 70;
            } else if (y < h / 2) {
                // 8-color palette UI stripes
                const int col = ((x / 7) ^ (y / 5) ^ seed) & 7;
                r = static_cast<std::uint8_t>((col & 1) ? 230 : 30);
                g = static_cast<std::uint8_t>((col & 2) ? 220 : 40);
                b = static_cast<std::uint8_t>((col & 4) ? 245 : 35);
            } else if (y < (h * 3) / 4) {
                // Smooth gradient
                r = static_cast<std::uint8_t>((x * 255) / std::max(w - 1, 1));
                g = static_cast<std::uint8_t>((y * 255) / std::max(h - 1, 1));
                b = static_cast<std::uint8_t>(((x + y + seed * 13) * 3) & 0xFF);
            } else {
                // High-entropy noise triggering RAW_RGB24 or Rice escape
                std::uint32_t v = static_cast<std::uint32_t>(x * 73856093u) ^
                                  static_cast<std::uint32_t>(y * 19349663u) ^
                                  static_cast<std::uint32_t>(seed * 83492791u);
                v ^= (v >> 13); v *= 0x5bd1e995u;
                r = static_cast<std::uint8_t>(v & 0xFFu);
                g = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
                b = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
            }
            buf[idx + 0] = b;
            buf[idx + 1] = g;
            buf[idx + 2] = r;
            buf[idx + 3] = static_cast<std::uint8_t>((x + y + seed) & 0xFF);
        }
    }
    return buf;
}

void assertRgb24Match(const std::vector<std::uint8_t>& actual, int aStride,
                      const std::vector<std::uint8_t>& expected, int eStride, int w, int h)
{
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* ra = actual.data() + static_cast<std::size_t>(y) * aStride;
        const std::uint8_t* re = expected.data() + static_cast<std::size_t>(y) * eStride;
        for (int x = 0; x < w; ++x) {
            if (ra[x * 4 + 0] != re[x * 4 + 0] ||
                ra[x * 4 + 1] != re[x * 4 + 1] ||
                ra[x * 4 + 2] != re[x * 4 + 2]) {
                QFAIL(qPrintable(QString("RGB24 mismatch at (%1,%2)").arg(x).arg(y)));
            }
        }
    }
}

} // namespace

class MetalLosslessTest : public QObject
{
    Q_OBJECT
private slots:
    void busyTexturesStayOwnedUntilCompletionOrStop()
    {
        using namespace std::chrono_literals;
        for (bool stop : {false, true}) {
            LosslessRenderSlots tracker;
            QCOMPARE(tracker.retainPublished(), -1);
            for (int index = 0; index < LosslessRenderSlots::Count; ++index) {
                QCOMPARE(tracker.waitForWrite(), index);
                tracker.publish(index);
                QCOMPARE(tracker.retainPublished(), index);
                QCOMPARE(tracker.retainPublished(), index);
            }
            tracker.release(0);
            std::promise<void> started;
            auto waiter = std::async(std::launch::async, [&] {
                started.set_value();
                return tracker.waitForWrite();
            });
            started.get_future().wait();
            const bool stayedBlocked = waiter.wait_for(300ms) == std::future_status::timeout;
            if (stop) {
                tracker.stop();
            } else {
                tracker.release(0);
            }
            const bool woke = waiter.wait_for(2s) == std::future_status::ready;
            if (!woke) {
                tracker.stop();
            }
            QCOMPARE(waiter.get(), stop ? -1 : 0);
            QVERIFY(stayedBlocked);
            QVERIFY(woke);
        }
    }

    void asyncRingAndPublishAcceptOnlyNegotiatedSize()
    {
        // Merge of the async Metal decode ring / off-main-thread render with security finding
        // 2: through the real presentPacket() path, a frame of another size is refused before
        // it reaches the ring (no ring buffer grows for it), only negotiated-size frames are
        // published to the render thread, and decoding continues afterwards.
        const int w = 64, h = 64;
        std::vector<std::uint8_t> f1(static_cast<std::size_t>(w) * h * 4u, 0x30);
        std::vector<std::uint8_t> f2 = f1;
        for (int y = 8; y < 40; ++y) {
            for (int x = 4; x < 50; ++x) {
                std::uint8_t* px = f2.data() + (static_cast<std::size_t>(y) * w + x) * 4u;
                px[0] = static_cast<std::uint8_t>(x * 5);
                px[1] = static_cast<std::uint8_t>(y * 7);
                px[2] = 0xC8;
            }
        }
        const int bw = 1366, bh = 768;
        std::vector<std::uint8_t> big(static_cast<std::size_t>(bw) * bh * 4u, 0x55);

        sds::lossless::cpu_encoder_t enc(1);
        std::vector<std::uint8_t> key, delta, wrongKey;
        QVERIFY(enc.encode_frame(f1.data(), w * 4, w, h, 1, 0, sds::lossless::hash_algo_e::crc32c, true, key));
        QVERIFY(enc.encode_frame(f2.data(), w * 4, w, h, 2, 0, sds::lossless::hash_algo_e::crc32c, false, delta));
        sds::lossless::cpu_encoder_t encBig(1);
        QVERIFY(encBig.encode_frame(big.data(), bw * 4, bw, bh, 3, 0, sds::lossless::hash_algo_e::crc32c, true, wrongKey));
        QVERIFY(wrongKey.size() > std::max(key.size(), delta.size()));

        for (bool gpu : {true, false}) {
            LosslessMetalRenderer::HeadlessPresentResult res;
            if (!LosslessMetalRenderer::runHeadlessPresentSelfTest(w, h, gpu, {&key, &wrongKey, &delta}, res)) {
                QSKIP("Metal device not available on this runner");
            }
            QCOMPARE(res.accepted, (std::vector<bool>{true, false, true}));
            QCOMPARE(res.asyncFaults, 0u);
            QCOMPARE(res.rejectedPublishes, static_cast<std::uint64_t>(0));
            QCOMPARE(res.publishedFrames, static_cast<std::uint64_t>(2));
            QCOMPARE(res.publishedWidth, w);
            QCOMPARE(res.publishedHeight, h);
            QCOMPARE(res.publishedBgra.size(), f2.size());
            assertRgb24Match(res.publishedBgra, w * 4, f2, w * 4, w, h);
            if (gpu) {
                QVERIFY(res.maxRingPacketBytes >= std::max(key.size(), delta.size()));
                QVERIFY(res.maxRingPacketBytes < wrongKey.size());
            } else {
                QCOMPARE(res.maxRingPacketBytes, static_cast<std::size_t>(0));
            }
        }

        // A stream negotiated at the other size refuses the small frames the same way
        LosslessMetalRenderer::HeadlessPresentResult res;
        QVERIFY(LosslessMetalRenderer::runHeadlessPresentSelfTest(bw, bh, true, {&key, &delta}, res));
        QCOMPARE(res.accepted, (std::vector<bool>{false, false}));
        QCOMPARE(res.publishedFrames, static_cast<std::uint64_t>(0));
        QCOMPARE(res.maxRingPacketBytes, static_cast<std::size_t>(0));

        // The inner checks on their own (presentPacket() bypassed): the decode ring refuses
        // the wrong-size frame both under its own header and when told the negotiated size,
        // without growing a ring buffer; publishFrame() refuses a wrong size and a short
        // buffer and accepts only the negotiated size with a full buffer.
        LosslessMetalRenderer::HeadlessInnerCheckResult inner;
        QVERIFY(LosslessMetalRenderer::runHeadlessInnerChecksSelfTest(w, h, wrongKey, inner));
        QVERIFY(!inner.ringAcceptedWrongSize);
        QVERIFY(!inner.ringAcceptedMismatchedHeader);
        QCOMPARE(inner.ringPacketBytes, static_cast<std::size_t>(0));
        QVERIFY(!inner.publishedWrongSize);
        QVERIFY(!inner.publishedShortBuffer);
        QVERIFY(inner.publishedValid);
        QCOMPARE(inner.rejectedPublishes, static_cast<std::uint64_t>(2));
        QCOMPARE(inner.publishedFrames, static_cast<std::uint64_t>(1));
        // The helper refuses a packet that already has the negotiated size
        QVERIFY(!LosslessMetalRenderer::runHeadlessInnerChecksSelfTest(w, h, key, inner));
    }

    void metalGpuComputeEncodeAndDecodeCrossParity()
    {
        auto gpuEnc = sds::lossless::make_gpu_encoder_backend();
        if (!gpuEnc) {
            QSKIP("Metal GPU device not available on this runner");
        }
        QVERIFY(gpuEnc->is_gpu());

        const QString metalPath = QFINDTESTDATA("../../app/shaders/sds_lossless.metal");
        QVERIFY2(!metalPath.isEmpty(), "Could not locate app/shaders/sds_lossless.metal");

        HeadlessMetalDecoder gpuDecFromGpu;
        HeadlessMetalDecoder gpuDecFromCpu;
        QVERIFY(gpuDecFromGpu.init(metalPath));
        QVERIFY(gpuDecFromCpu.init(metalPath));

        sds::lossless::cpu_encoder_t cpuEnc(2);
        sds::lossless::cpu_decoder_t cpuDecFromGpu(2);

        const int w = 1366, h = 768;
        const int stride = w * 4;

        std::vector<std::uint8_t> f1 = makeRichDesktopBgra(w, h, 1);
        // f2: identical RGB with scrambled alpha -> 0 dirty tiles
        std::vector<std::uint8_t> f2 = f1;
        for (std::size_t i = 3; i < f2.size(); i += 4) f2[i] ^= 0x5Au;
        // f3: scroll up by 64 rows + new bottom strip -> CopyRect + Temporal/MED/Palette/Solid
        std::vector<std::uint8_t> f3 = f1;
        for (int y = 0; y < h - 64; ++y) {
            std::memcpy(f3.data() + static_cast<std::size_t>(y) * stride,
                        f1.data() + static_cast<std::size_t>(y + 64) * stride, stride);
        }
        for (int y = h - 64; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const std::size_t idx = (static_cast<std::size_t>(y) * w + x) * 4u;
                f3[idx + 0] = static_cast<std::uint8_t>(x & 0xFF);
                f3[idx + 1] = static_cast<std::uint8_t>((y * 3) & 0xFF);
                f3[idx + 2] = static_cast<std::uint8_t>(((x ^ y) + 42) & 0xFF);
                f3[idx + 3] = 255;
            }
        }
        // f4: scroll down by 48 rows + BLAKE3 hash
        std::vector<std::uint8_t> f4 = f3;
        for (int y = h - 1; y >= 48; --y) {
            std::memcpy(f4.data() + static_cast<std::size_t>(y) * stride,
                        f3.data() + static_cast<std::size_t>(y - 48) * stride, stride);
        }
        std::vector<std::uint8_t> extra = makeRichDesktopBgra(w, 48, 9);
        std::memcpy(f4.data(), extra.data(), extra.size());
        // f5: single-tile dirty patch after scroll (exercises copy_rect_count == 0 in-place path)
        std::vector<std::uint8_t> f5 = f4;
        for (int y = 96; y < 120; ++y) {
            for (int x = 160; x < 184; ++x) {
                const std::size_t idx = (static_cast<std::size_t>(y) * w + x) * 4u;
                f5[idx + 0] ^= 0x33u;
                f5[idx + 1] ^= 0x55u;
                f5[idx + 2] ^= 0x77u;
            }
        }

        const std::vector<std::vector<std::uint8_t>*> frames = { &f1, &f2, &f3, &f4, &f5 };
        const std::array<sds::lossless::hash_algo_e, 5> algos = {
            sds::lossless::hash_algo_e::crc32c,
            sds::lossless::hash_algo_e::crc32c,
            sds::lossless::hash_algo_e::crc32c,
            sds::lossless::hash_algo_e::blake3,
            sds::lossless::hash_algo_e::crc32c
        };

        for (std::size_t fi = 0; fi < frames.size(); ++fi) {
            const auto& frame = *frames[fi];
            const bool key = (fi == 0);
            std::vector<std::uint8_t> gpuPkt, cpuPkt;
            sds::lossless::encode_stats_t gStats {}, cStats {};

            QVERIFY(gpuEnc->encode_frame(frame.data(), stride, w, h, fi + 1, (fi + 1) * 16666,
                                         algos[fi], key, gpuPkt, &gStats));
            QVERIFY(cpuEnc.encode_frame(frame.data(), stride, w, h, fi + 1, (fi + 1) * 16666,
                                        algos[fi], key, cpuPkt, &cStats));

            if (fi == 1) {
                QCOMPARE(gStats.dirty_tiles, 0u);
            } else if (fi == 2 || fi == 3) {
                QVERIFY(gStats.copy_rects >= 1u);
            }

            // Verify GPU and CPU emitted the exact same canonical frame hash!
            sds::lossless::frame_header_t gh {}, ch {};
            QVERIFY(sds::lossless::parse_frame_header(gpuPkt.data(), gpuPkt.size(), gh));
            QVERIFY(sds::lossless::parse_frame_header(cpuPkt.data(), cpuPkt.size(), ch));
            QVERIFY((gh.flags & sds::lossless::FLAG_GPU_ENCODED) != 0);
            QCOMPARE(gh.frame_hash, ch.frame_hash);

            // 1) Metal GPU Encode -> CPU SIMD Decode
            sds::lossless::decode_stats_t dstats {};
            QVERIFY(cpuDecFromGpu.decode_frame(gpuPkt.data(), gpuPkt.size(), true, nullptr, &dstats));
            QVERIFY(dstats.hash_verified);
            QVERIFY(dstats.hash_matched);
            std::vector<std::uint8_t> cpuOut(cpuDecFromGpu.current_bgra(),
                                             cpuDecFromGpu.current_bgra() + static_cast<std::size_t>(cpuDecFromGpu.stride()) * h);
            assertRgb24Match(cpuOut, cpuDecFromGpu.stride(), frame, stride, w, h);

            // 2) Metal GPU Encode -> Metal GPU Decode
            std::vector<std::uint8_t> gpuOut1;
            sds::lossless::frame_header_t dh1 {};
            bool hOk1 = false;
            QVERIFY(gpuDecFromGpu.decode(gpuPkt, gpuOut1, dh1, hOk1));
            QVERIFY(hOk1);
            assertRgb24Match(gpuOut1, stride, frame, stride, w, h);

            // 3) CPU SIMD Encode -> Metal GPU Decode
            std::vector<std::uint8_t> gpuOut2;
            sds::lossless::frame_header_t dh2 {};
            bool hOk2 = false;
            QVERIFY(gpuDecFromCpu.decode(cpuPkt, gpuOut2, dh2, hOk2));
            QVERIFY(hOk2);
            assertRgb24Match(gpuOut2, stride, frame, stride, w, h);
        }
    }

    void malformedKeyframeRejected()
    {
        const QString metalPath = QFINDTESTDATA("../../app/shaders/sds_lossless.metal");
        QVERIFY2(!metalPath.isEmpty(), "Could not locate app/shaders/sds_lossless.metal");
        HeadlessMetalDecoder gpuDec;
        QVERIFY(gpuDec.init(metalPath));

        const int w = 128, h = 96;
        const int stride = w * 4;
        std::vector<std::uint8_t> f1(static_cast<std::size_t>(stride) * h, 0x20);
        std::vector<std::uint8_t> f2 = f1;
        f2[0] = 0xEE; f2[1] = 0x11; f2[2] = 0x44;

        sds::lossless::cpu_encoder_t cpuEnc(1);
        std::vector<std::uint8_t> kPkt, dPkt;
        QVERIFY(cpuEnc.encode_frame(f1.data(), stride, w, h, 1, 1000,
                                    sds::lossless::hash_algo_e::crc32c, true, kPkt));
        QVERIFY(cpuEnc.encode_frame(f2.data(), stride, w, h, 2, 2000,
                                    sds::lossless::hash_algo_e::crc32c, false, dPkt));
        QVERIFY(dPkt.size() >= sds::lossless::HEADER_SIZE);
        dPkt[6] |= static_cast<std::uint8_t>(sds::lossless::FLAG_KEYFRAME & 0xFFu);

        std::vector<std::uint8_t> finalOut;
        sds::lossless::frame_header_t dh {};
        bool hOk = false;
        QVERIFY(!gpuDec.decode(dPkt, finalOut, dh, hOk));
    }

    void metalDecodeThroughputBench()
    {
        auto stampCursor = [](std::vector<std::uint8_t>& buf, int w, int cx, int cy, std::uint8_t v) {
            for (int y = cy; y < cy + 24; ++y) {
                for (int x = cx; x < cx + 24; ++x) {
                    const std::size_t idx = (static_cast<std::size_t>(y) * w + x) * 4u;
                    buf[idx + 0] = static_cast<std::uint8_t>(v + (x & 15));
                    buf[idx + 1] = static_cast<std::uint8_t>(v ^ (y & 15));
                    buf[idx + 2] = static_cast<std::uint8_t>((v + x + y) & 0xFF);
                    buf[idx + 3] = 255;
                }
            }
        };

        auto medianMs = [](std::vector<double>& s) -> double {
            std::sort(s.begin(), s.end());
            return s[s.size() / 2];
        };

        struct BenchCase {
            const char* label;
            int w;
            int h;
            int seed;
        };
        const std::array<BenchCase, 2> cases {{
            {"1080p", 1920, 1080, 31},
            {"4K", 3840, 2160, 47},
        }};

        for (const auto& c : cases) {
            const int stride = c.w * 4;
            std::vector<std::uint8_t> kfFrame = makeRichDesktopBgra(c.w, c.h, c.seed);
            std::vector<std::uint8_t> kfPkt;
            sds::lossless::cpu_encoder_t enc(4);
            QVERIFY(enc.encode_frame(kfFrame.data(), stride, c.w, c.h, 1, 1000,
                                     sds::lossless::hash_algo_e::crc32c, true, kfPkt));

            std::vector<std::uint8_t> deltaFrame = kfFrame;
            stampCursor(deltaFrame, c.w, 256, 256, 99);
            std::vector<std::uint8_t> deltaPkt;
            QVERIFY(enc.encode_frame(deltaFrame.data(), stride, c.w, c.h, 2, 17666,
                                     sds::lossless::hash_algo_e::crc32c, false, deltaPkt));

            std::vector<std::vector<std::uint8_t>> deltaBurst(10);
            for (int i = 0; i < 10; ++i) {
                deltaFrame = kfFrame;
                stampCursor(deltaFrame, c.w, 256 + i * 32, 256, static_cast<std::uint8_t>(110 + i));
                QVERIFY(enc.encode_frame(deltaFrame.data(), stride, c.w, c.h, static_cast<std::uint64_t>(3 + i),
                                         static_cast<std::uint64_t>((3 + i) * 16666),
                                         sds::lossless::hash_algo_e::crc32c, false, deltaBurst[i]));
            }

            std::vector<const std::vector<std::uint8_t>*> kfOnly { &kfPkt };
            std::vector<const std::vector<std::uint8_t>*> kfPlusOne { &kfPkt, &deltaPkt };
            std::vector<const std::vector<std::uint8_t>*> kfPlusBurst { &kfPkt, &deltaPkt };
            for (const auto& p : deltaBurst) {
                kfPlusBurst.push_back(&p);
            }

            // Warmup Metal shader cache
            {
                std::vector<std::uint8_t> out;
                int ow = 0, oh = 0;
                std::vector<std::uint32_t> crcs;
                QVERIFY(LosslessMetalRenderer::runHeadlessGpuDecodeSelfTest(kfOnly, out, ow, oh, crcs));
            }

            auto benchSeq = [&](const std::vector<const std::vector<std::uint8_t>*>& seq, double& outMs) {
                std::vector<double> times;
                for (int i = 0; i < 5; ++i) {
                    std::vector<std::uint8_t> out;
                    int ow = 0, oh = 0;
                    std::vector<std::uint32_t> crcs;
                    QElapsedTimer t;
                    t.start();
                    QVERIFY(LosslessMetalRenderer::runHeadlessGpuDecodeSelfTest(seq, out, ow, oh, crcs));
                    times.push_back(static_cast<double>(t.nsecsElapsed()) / 1e6);
                    QCOMPARE(ow, c.w);
                    QCOMPARE(oh, c.h);
                }
                outMs = medianMs(times);
            };

            double kfMs = 0.0, kfDeltaMs = 0.0, kfBurstMs = 0.0;
            benchSeq(kfOnly, kfMs);
            benchSeq(kfPlusOne, kfDeltaMs);
            benchSeq(kfPlusBurst, kfBurstMs);
            const double perDeltaMs = (kfBurstMs - kfDeltaMs) / 10.0;
            qInfo("[MetalDecodeBench] %s: keyframe=%.2f ms, kf+1delta=%.2f ms, kf+11deltas=%.2f ms (marginal delta=%.2f ms/frame)",
                  c.label, kfMs, kfDeltaMs, kfBurstMs, perDeltaMs);
        }
    }

    void metalRandomDeltaAndScrollSelfTestParity()
    {
        const int w = 640;
        const int h = 360;
        const int stride = w * 4;

        std::vector<std::uint8_t> cur = makeRichDesktopBgra(w, h, 77);
        sds::lossless::cpu_encoder_t enc(2);
        sds::lossless::cpu_decoder_t cpuDec(2);

        std::vector<std::vector<std::uint8_t>> packets(50);
        std::vector<std::uint32_t> expectedCrcs(50);
        std::uint32_t rng = 0x13579BDFu;

        for (int i = 0; i < 50; ++i) {
            const bool isKey = (i == 0);
            if (!isKey) {
                if (i == 12 || i == 27 || i == 41) {
                    // Occasional 40-row upward or downward scroll + new strip
                    const int shift = (i == 27) ? 48 : 40;
                    if (i == 27) {
                        for (int y = h - 1; y >= shift; --y) {
                            std::memcpy(cur.data() + static_cast<std::size_t>(y) * stride,
                                        cur.data() + static_cast<std::size_t>(y - shift) * stride,
                                        static_cast<std::size_t>(stride));
                        }
                        auto strip = makeRichDesktopBgra(w, shift, 100 + i);
                        std::memcpy(cur.data(), strip.data(), strip.size());
                    } else {
                        for (int y = 0; y < h - shift; ++y) {
                            std::memcpy(cur.data() + static_cast<std::size_t>(y) * stride,
                                        cur.data() + static_cast<std::size_t>(y + shift) * stride,
                                        static_cast<std::size_t>(stride));
                        }
                        auto strip = makeRichDesktopBgra(w, shift, 100 + i);
                        std::memcpy(cur.data() + static_cast<std::size_t>(h - shift) * stride, strip.data(), strip.size());
                    }
                } else {
                    // Random-damage dirty patches (mix of solid, palette, gradient, and high-entropy noise)
                    const int patches = 1 + (i % 5);
                    for (int p = 0; p < patches; ++p) {
                        rng = rng * 1664525u + 1013904223u;
                        const int bw = 16 + static_cast<int>((rng >> 16) % 96);
                        rng = rng * 1664525u + 1013904223u;
                        const int bh = 16 + static_cast<int>((rng >> 16) % 64);
                        rng = rng * 1664525u + 1013904223u;
                        const int bx = static_cast<int>((rng >> 16) % static_cast<std::uint32_t>(w - bw));
                        rng = rng * 1664525u + 1013904223u;
                        const int by = static_cast<int>((rng >> 16) % static_cast<std::uint32_t>(h - bh));
                        const int kind = (i + p) % 4;
                        for (int y = by; y < by + bh; ++y) {
                            for (int x = bx; x < bx + bw; ++x) {
                                const std::size_t off = (static_cast<std::size_t>(y) * w + x) * 4u;
                                if (kind == 0) {
                                    cur[off + 0] = static_cast<std::uint8_t>(i * 7);
                                    cur[off + 1] = static_cast<std::uint8_t>(p * 53);
                                    cur[off + 2] = static_cast<std::uint8_t>((i + p) * 19);
                                } else if (kind == 1) {
                                    const int col = ((x ^ y) + i) & 3;
                                    cur[off + 0] = col ? 220 : 15;
                                    cur[off + 1] = (col & 2) ? 200 : 30;
                                    cur[off + 2] = (col & 1) ? 240 : 40;
                                } else if (kind == 2) {
                                    cur[off + 0] = static_cast<std::uint8_t>((x * 5 + i) & 0xFF);
                                    cur[off + 1] = static_cast<std::uint8_t>((y * 3 + p) & 0xFF);
                                    cur[off + 2] = static_cast<std::uint8_t>(((x + y) * 2) & 0xFF);
                                } else {
                                    rng = rng * 1664525u + 1013904223u;
                                    cur[off + 0] = static_cast<std::uint8_t>(rng >> 24);
                                    cur[off + 1] = static_cast<std::uint8_t>(rng >> 16);
                                    cur[off + 2] = static_cast<std::uint8_t>(rng >> 8);
                                }
                                cur[off + 3] = 255;
                            }
                        }
                    }
                }
            }

            QVERIFY(enc.encode_frame(cur.data(), stride, w, h,
                                     static_cast<std::uint64_t>(i + 1),
                                     static_cast<std::uint64_t>((i + 1) * 16666),
                                     sds::lossless::hash_algo_e::crc32c, isKey, packets[i]));

            sds::lossless::decode_stats_t dstats {};
            QVERIFY(cpuDec.decode_frame(packets[i].data(), packets[i].size(), true, nullptr, &dstats));
            QVERIFY(dstats.hash_verified);
            QVERIFY(dstats.hash_matched);

            sds::lossless::frame_header_t hdr {};
            QVERIFY(sds::lossless::parse_frame_header(packets[i].data(), packets[i].size(), hdr));
            expectedCrcs[i] =
                static_cast<std::uint32_t>(hdr.frame_hash[0]) |
                (static_cast<std::uint32_t>(hdr.frame_hash[1]) << 8) |
                (static_cast<std::uint32_t>(hdr.frame_hash[2]) << 16) |
                (static_cast<std::uint32_t>(hdr.frame_hash[3]) << 24);
        }

        std::vector<const std::vector<std::uint8_t>*> ptrs;
        ptrs.reserve(packets.size());
        for (const auto& p : packets) {
            ptrs.push_back(&p);
        }

        std::vector<std::uint8_t> gpuOut;
        int outW = 0, outH = 0;
        std::vector<std::uint32_t> gpuCrcs;
        QVERIFY(LosslessMetalRenderer::runHeadlessGpuDecodeSelfTest(ptrs, gpuOut, outW, outH, gpuCrcs));
        QCOMPARE(outW, w);
        QCOMPARE(outH, h);
        QCOMPARE(gpuCrcs.size(), expectedCrcs.size());
        for (std::size_t i = 0; i < expectedCrcs.size(); ++i) {
            QCOMPARE(gpuCrcs[i], expectedCrcs[i]);
        }

        std::vector<std::uint8_t> cpuOut(cpuDec.current_bgra(),
                                         cpuDec.current_bgra() + static_cast<std::size_t>(cpuDec.stride()) * h);
        assertRgb24Match(gpuOut, w * 4, cpuOut, cpuDec.stride(), w, h);
    }

    void metalIncrementalCrcOddDimsStaticAndMultiCopyRect()
    {
        auto buildCopyRectOnlyPacket = [](const std::vector<std::uint8_t>& prevBgra,
                                          int w,
                                          int h,
                                          std::uint64_t frameId,
                                          const std::vector<sds::lossless::copy_rect_t>& rects,
                                          std::vector<std::uint8_t>& outNextBgra) {
            const int stride = w * 4;
            outNextBgra.resize(static_cast<std::size_t>(stride) * static_cast<std::size_t>(h));
            sds::lossless::apply_copy_rects_bgra(prevBgra.data(), stride, outNextBgra.data(), stride, w, h, rects);

            const int tilesX = (w + sds::lossless::TILE_SIZE - 1) / sds::lossless::TILE_SIZE;
            const int tilesY = (h + sds::lossless::TILE_SIZE - 1) / sds::lossless::TILE_SIZE;
            const std::size_t totalTiles = static_cast<std::size_t>(tilesX) * static_cast<std::size_t>(tilesY);
            const std::size_t bitmapBytes = (totalTiles + 7u) / 8u;
            const std::size_t copyBytes = rects.size() * sds::lossless::COPY_RECT_WIRE_SIZE;

            sds::lossless::frame_header_t hdr {};
            hdr.version = sds::lossless::PROTOCOL_VERSION;
            hdr.flags = 0;
            hdr.frame_id = frameId;
            hdr.capture_ts_us = frameId * 16666u;
            hdr.width = static_cast<std::uint16_t>(w);
            hdr.height = static_cast<std::uint16_t>(h);
            hdr.tile_size = sds::lossless::TILE_SIZE;
            hdr.hash_algo = sds::lossless::hash_algo_e::crc32c;
            hdr.copy_rect_count = static_cast<std::uint8_t>(rects.size());
            hdr.dirty_tile_count = 0;
            hdr.payload_len = static_cast<std::uint32_t>(copyBytes + bitmapBytes);
            hdr.frame_hash = sds::lossless::compute_frame_hash_bgra(
                sds::lossless::hash_algo_e::crc32c, outNextBgra.data(), stride, w, h);

            std::vector<std::uint8_t> pkt(sds::lossless::HEADER_SIZE + hdr.payload_len, 0u);
            sds::lossless::write_frame_header(pkt.data(), hdr);
            std::uint8_t* p = pkt.data() + sds::lossless::HEADER_SIZE;
            auto writeU16 = [](std::uint8_t* dst, std::uint16_t v) {
                dst[0] = static_cast<std::uint8_t>(v & 0xFFu);
                dst[1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
            };
            for (const auto& r : rects) {
                writeU16(p + 0, r.src_x);
                writeU16(p + 2, r.src_y);
                writeU16(p + 4, r.dst_x);
                writeU16(p + 6, r.dst_y);
                writeU16(p + 8, r.w);
                writeU16(p + 10, r.h);
                p += sds::lossless::COPY_RECT_WIRE_SIZE;
            }
            return pkt;
        };

        struct OddCase {
            int w;
            int h;
            int seed;
            std::vector<sds::lossless::copy_rect_t> rects;
        };
        const std::vector<OddCase> cases {
            {
                63, 47, 19,
                {
                    {0, 0, 15, 10, 30, 20},
                    {20, 15, 25, 18, 25, 19},
                }
            },
            {
                333, 199, 53,
                {
                    {10, 5, 40, 20, 80, 50},
                    {100, 60, 60, 35, 90, 60},
                    {0, 120, 180, 100, 120, 70},
                }
            },
        };

        for (const auto& tc : cases) {
            const int w = tc.w;
            const int h = tc.h;
            const int stride = w * 4;
            sds::lossless::cpu_encoder_t enc(2);
            sds::lossless::cpu_decoder_t cpuDec(2);

            std::vector<std::uint8_t> f0 = makeRichDesktopBgra(w, h, tc.seed);
            // f1: identical RGB -> 0 dirty tiles, 0 copy rects (static frame)
            std::vector<std::uint8_t> f1 = f0;
            // f2: sparse bottom-right edge partial tile patch
            std::vector<std::uint8_t> f2 = f1;
            for (int y = std::max(0, h - 7); y < h; ++y) {
                for (int x = std::max(0, w - 9); x < w; ++x) {
                    const std::size_t off = (static_cast<std::size_t>(y) * w + x) * 4u;
                    f2[off + 0] ^= 0x41u;
                    f2[off + 1] ^= 0x22u;
                    f2[off + 2] ^= 0x17u;
                }
            }
            // f3: BLAKE3 delta (invalidates incremental CRC state)
            std::vector<std::uint8_t> f3 = f2;
            f3[0] ^= 0x5Au;
            f3[1] ^= 0x3Cu;
            // f4: CRC32C sparse delta after BLAKE3 (forces full row-CRC recompute)
            std::vector<std::uint8_t> f4 = f3;
            const std::size_t midOff = (static_cast<std::size_t>(h / 2) * w + (w / 2)) * 4u;
            f4[midOff + 0] ^= 0x77u;
            f4[midOff + 2] ^= 0x99u;

            std::vector<std::vector<std::uint8_t>> packets(7);
            QVERIFY(enc.encode_frame(f0.data(), stride, w, h, 1, 1000, sds::lossless::hash_algo_e::crc32c, true, packets[0]));
            QVERIFY(enc.encode_frame(f1.data(), stride, w, h, 2, 2000, sds::lossless::hash_algo_e::crc32c, false, packets[1]));
            QVERIFY(enc.encode_frame(f2.data(), stride, w, h, 3, 3000, sds::lossless::hash_algo_e::crc32c, false, packets[2]));
            QVERIFY(enc.encode_frame(f3.data(), stride, w, h, 4, 4000, sds::lossless::hash_algo_e::blake3, false, packets[3]));
            QVERIFY(enc.encode_frame(f4.data(), stride, w, h, 5, 5000, sds::lossless::hash_algo_e::crc32c, false, packets[4]));

            // f5: multi-CopyRect (including overlapping dst rects) built explicitly
            std::vector<std::uint8_t> f5;
            packets[5] = buildCopyRectOnlyPacket(f4, w, h, 6, tc.rects, f5);
            QVERIFY(enc.load_reference(f5.data(), stride, w, h));
            // f6: static frame immediately following multi-CopyRect
            packets[6].clear();
            QVERIFY(enc.encode_frame(f5.data(), stride, w, h, 7, 7000, sds::lossless::hash_algo_e::crc32c, false, packets[6]));

            std::vector<std::uint32_t> expectedCrcs(packets.size(), 0u);
            std::vector<sds::lossless::hash_algo_e> algos(packets.size());
            for (std::size_t i = 0; i < packets.size(); ++i) {
                sds::lossless::decode_stats_t dstats {};
                QVERIFY(cpuDec.decode_frame(packets[i].data(), packets[i].size(), true, nullptr, &dstats));
                QVERIFY(dstats.hash_verified);
                QVERIFY(dstats.hash_matched);
                sds::lossless::frame_header_t hdr {};
                QVERIFY(sds::lossless::parse_frame_header(packets[i].data(), packets[i].size(), hdr));
                algos[i] = hdr.hash_algo;
                if (hdr.hash_algo == sds::lossless::hash_algo_e::crc32c) {
                    expectedCrcs[i] =
                        static_cast<std::uint32_t>(hdr.frame_hash[0]) |
                        (static_cast<std::uint32_t>(hdr.frame_hash[1]) << 8) |
                        (static_cast<std::uint32_t>(hdr.frame_hash[2]) << 16) |
                        (static_cast<std::uint32_t>(hdr.frame_hash[3]) << 24);
                }
            }

            std::vector<const std::vector<std::uint8_t>*> ptrs;
            for (const auto& p : packets) {
                ptrs.push_back(&p);
            }
            std::vector<std::uint8_t> gpuOut;
            int outW = 0, outH = 0;
            std::vector<std::uint32_t> gpuCrcs;
            QVERIFY(LosslessMetalRenderer::runHeadlessGpuDecodeSelfTest(ptrs, gpuOut, outW, outH, gpuCrcs));
            QCOMPARE(outW, w);
            QCOMPARE(outH, h);
            QCOMPARE(gpuCrcs.size(), expectedCrcs.size());
            for (std::size_t i = 0; i < expectedCrcs.size(); ++i) {
                if (algos[i] == sds::lossless::hash_algo_e::crc32c) {
                    QCOMPARE(gpuCrcs[i], expectedCrcs[i]);
                }
            }
            std::vector<std::uint8_t> cpuOut(cpuDec.current_bgra(),
                                             cpuDec.current_bgra() + static_cast<std::size_t>(cpuDec.stride()) * h);
            assertRgb24Match(gpuOut, w * 4, cpuOut, cpuDec.stride(), w, h);
        }
    }

    void metalAsyncRingFaultRecoveryAndCrcReset()
    {
        const int w = 320;
        const int h = 180;
        const int stride = w * 4;
        sds::lossless::cpu_encoder_t enc(2);
        sds::lossless::cpu_decoder_t cpuDec(2);

        std::vector<std::uint8_t> f0 = makeRichDesktopBgra(w, h, 11);
        std::vector<std::uint8_t> f1 = f0;
        for (int y = 40; y < 56; ++y) {
            for (int x = 64; x < 80; ++x) {
                const std::size_t off = (static_cast<std::size_t>(y) * w + x) * 4u;
                f1[off + 0] ^= 0x2Au;
                f1[off + 2] ^= 0x55u;
            }
        }
        std::vector<std::uint8_t> f2 = f1;
        for (int y = 0; y < h - 32; ++y) {
            std::memcpy(f2.data() + static_cast<std::size_t>(y) * stride,
                        f1.data() + static_cast<std::size_t>(y + 32) * stride,
                        static_cast<std::size_t>(stride));
        }
        auto strip = makeRichDesktopBgra(w, 32, 88);
        std::memcpy(f2.data() + static_cast<std::size_t>(h - 32) * stride, strip.data(), strip.size());

        // Corrupt delta packet (f3): flip 1 bit in frame_hash so GPU CRC32C mismatches asynchronously
        std::vector<std::uint8_t> f3 = f2;
        f3[10] ^= 0x11u;
        std::vector<std::uint8_t> f4 = f3;
        f4[100] ^= 0x33u;

        std::vector<std::uint8_t> p0, p1, p2, p3Corrupt, p4PostFaultDelta;
        QVERIFY(enc.encode_frame(f0.data(), stride, w, h, 1, 1000, sds::lossless::hash_algo_e::crc32c, true, p0));
        QVERIFY(enc.encode_frame(f1.data(), stride, w, h, 2, 2000, sds::lossless::hash_algo_e::crc32c, false, p1));
        QVERIFY(enc.encode_frame(f2.data(), stride, w, h, 3, 3000, sds::lossless::hash_algo_e::crc32c, false, p2));
        QVERIFY(enc.encode_frame(f3.data(), stride, w, h, 4, 4000, sds::lossless::hash_algo_e::crc32c, false, p3Corrupt));
        QVERIFY(enc.encode_frame(f4.data(), stride, w, h, 5, 5000, sds::lossless::hash_algo_e::crc32c, false, p4PostFaultDelta));
        // Corrupt CRC32C byte in header (bytes 40..71 hold frame_hash in 72-byte SDLL header)
        QVERIFY(p3Corrupt.size() >= sds::lossless::HEADER_SIZE);
        p3Corrupt[40] ^= 0xFFu;

        // Recovery sequence starting from a fresh keyframe, followed by sparse delta + scroll + static frame
        std::vector<std::uint8_t> r0 = makeRichDesktopBgra(w, h, 202);
        std::vector<std::uint8_t> r1 = r0;
        for (int y = 96; y < 120; ++y) {
            for (int x = 128; x < 152; ++x) {
                const std::size_t off = (static_cast<std::size_t>(y) * w + x) * 4u;
                r1[off + 1] ^= 0x7Eu;
            }
        }
        std::vector<std::uint8_t> r2 = r1;
        for (int y = h - 1; y >= 24; --y) {
            std::memcpy(r2.data() + static_cast<std::size_t>(y) * stride,
                        r1.data() + static_cast<std::size_t>(y - 24) * stride,
                        static_cast<std::size_t>(stride));
        }
        auto rStrip = makeRichDesktopBgra(w, 24, 303);
        std::memcpy(r2.data(), rStrip.data(), rStrip.size());
        std::vector<std::uint8_t> r3 = r2;

        std::vector<std::uint8_t> rp0, rp1, rp2, rp3;
        QVERIFY(enc.encode_frame(r0.data(), stride, w, h, 6, 6000, sds::lossless::hash_algo_e::crc32c, true, rp0));
        QVERIFY(enc.encode_frame(r1.data(), stride, w, h, 7, 7000, sds::lossless::hash_algo_e::crc32c, false, rp1));
        QVERIFY(enc.encode_frame(r2.data(), stride, w, h, 8, 8000, sds::lossless::hash_algo_e::crc32c, false, rp2));
        QVERIFY(enc.encode_frame(r3.data(), stride, w, h, 9, 9000, sds::lossless::hash_algo_e::crc32c, false, rp3));

        for (const auto* rp : { &rp0, &rp1, &rp2, &rp3 }) {
            sds::lossless::decode_stats_t dstats {};
            QVERIFY(cpuDec.decode_frame(rp->data(), rp->size(), true, nullptr, &dstats));
            QVERIFY(dstats.hash_verified);
            QVERIFY(dstats.hash_matched);
        }

        std::uint32_t asyncFaults = 0;
        bool postFaultDeltaRejected = false;
        std::vector<std::uint8_t> gpuOut;
        int outW = 0, outH = 0;
        QVERIFY(LosslessMetalRenderer::runHeadlessGpuFaultRecoverySelfTest(
            { &p0, &p1, &p2 },
            p3Corrupt,
            &p4PostFaultDelta,
            { &rp0, &rp1, &rp2, &rp3 },
            asyncFaults,
            postFaultDeltaRejected,
            gpuOut,
            outW,
            outH));
        QVERIFY(asyncFaults >= 1u);
        QVERIFY(postFaultDeltaRejected);
        QCOMPARE(outW, w);
        QCOMPARE(outH, h);

        std::vector<std::uint8_t> cpuOut(cpuDec.current_bgra(),
                                         cpuDec.current_bgra() + static_cast<std::size_t>(cpuDec.stride()) * h);
        assertRgb24Match(gpuOut, w * 4, cpuOut, cpuDec.stride(), w, h);
    }

    void ringRefusesCopyRectsOutsideTheFrame()
    {
        // Merge of main's CopyRect blit and incremental CRC with the negotiated-size rule: the
        // copy-rect kernel has no frame bound of its own, so a copy rect that reaches outside
        // the frame must be refused (by parse_frame_packet, which the ring and the CPU decoder
        // both run) before any buffer is touched. A valid copy-rect frame afterwards still
        // decodes bit-exact with a correct incremental CRC.
        const int w = 96, h = 64, stride = w * 4;
        const std::vector<std::uint8_t> f0 = makeRichDesktopBgra(w, h, 7);
        sds::lossless::cpu_encoder_t enc(1);
        std::vector<std::uint8_t> key;
        QVERIFY(enc.encode_frame(f0.data(), stride, w, h, 1, 0, sds::lossless::hash_algo_e::crc32c, true, key));

        // A delta packet with one copy rect and no dirty tiles, hashed as `next`
        auto copyRectPacket = [&](std::uint64_t frameId, const sds::lossless::copy_rect_t& r,
                                  const std::vector<std::uint8_t>& next) {
            const int tilesX = (w + sds::lossless::TILE_SIZE - 1) / sds::lossless::TILE_SIZE;
            const int tilesY = (h + sds::lossless::TILE_SIZE - 1) / sds::lossless::TILE_SIZE;
            const std::size_t bitmapBytes = (static_cast<std::size_t>(tilesX) * tilesY + 7u) / 8u;
            sds::lossless::frame_header_t hdr {};
            hdr.version = sds::lossless::PROTOCOL_VERSION;
            hdr.frame_id = frameId;
            hdr.width = static_cast<std::uint16_t>(w);
            hdr.height = static_cast<std::uint16_t>(h);
            hdr.tile_size = sds::lossless::TILE_SIZE;
            hdr.hash_algo = sds::lossless::hash_algo_e::crc32c;
            hdr.copy_rect_count = 1;
            hdr.dirty_tile_count = 0;
            hdr.payload_len = static_cast<std::uint32_t>(sds::lossless::COPY_RECT_WIRE_SIZE + bitmapBytes);
            hdr.frame_hash = sds::lossless::compute_frame_hash_bgra(
                sds::lossless::hash_algo_e::crc32c, next.data(), stride, w, h);
            std::vector<std::uint8_t> pkt(sds::lossless::HEADER_SIZE + hdr.payload_len, 0u);
            sds::lossless::write_frame_header(pkt.data(), hdr);
            std::uint8_t* p = pkt.data() + sds::lossless::HEADER_SIZE;
            const std::uint16_t fields[6] = { r.src_x, r.src_y, r.dst_x, r.dst_y, r.w, r.h };
            for (int i = 0; i < 6; ++i) {
                p[i * 2] = static_cast<std::uint8_t>(fields[i] & 0xFFu);
                p[i * 2 + 1] = static_cast<std::uint8_t>(fields[i] >> 8);
            }
            return pkt;
        };

        const sds::lossless::copy_rect_t good {0, 0, 16, 8, 32, 24};
        QVERIFY(sds::lossless::validate_copy_rect(good, w, h));
        std::vector<std::uint8_t> f1(f0.size());
        sds::lossless::apply_copy_rects_bgra(f0.data(), stride, f1.data(), stride, w, h, {good});
        QVERIFY(f1 != f0);

        const std::vector<sds::lossless::copy_rect_t> bad {
            {0, 0, static_cast<std::uint16_t>(w - 8), 0, 16, 8},  // destination past the right edge
            {0, static_cast<std::uint16_t>(h - 4), 0, 0, 8, 8},   // source past the bottom edge
            {0, 0, 0, static_cast<std::uint16_t>(h - 1), 8, 2},   // destination past the bottom edge
            {0, 0, 0, 0, 0xFFFFu, 1},                             // wider than any frame
        };
        std::vector<std::vector<std::uint8_t>> badPkts;
        for (const auto& r : bad) {
            QVERIFY(!sds::lossless::validate_copy_rect(r, w, h));
            badPkts.push_back(copyRectPacket(2, r, f0));
            sds::lossless::parsed_frame_t parsed;
            QVERIFY(!sds::lossless::parse_frame_packet(badPkts.back().data(), badPkts.back().size(), parsed));
        }
        const std::vector<std::uint8_t> goodPkt = copyRectPacket(3, good, f1);

        std::vector<const std::vector<std::uint8_t>*> sequence { &key };
        std::vector<bool> expected { true };
        for (const auto& p : badPkts) {
            sequence.push_back(&p);
            expected.push_back(false);
        }
        sequence.push_back(&goodPkt);
        expected.push_back(true);

        for (bool gpu : {true, false}) {
            LosslessMetalRenderer::HeadlessPresentResult res;
            if (!LosslessMetalRenderer::runHeadlessPresentSelfTest(w, h, gpu, sequence, res)) {
                QSKIP("Metal device not available on this runner");
            }
            QCOMPARE(res.accepted, expected);
            QCOMPARE(res.asyncFaults, 0u);
            QCOMPARE(res.rejectedPublishes, static_cast<std::uint64_t>(0));
            QCOMPARE(res.publishedFrames, static_cast<std::uint64_t>(2));
            QCOMPARE(res.publishedWidth, w);
            QCOMPARE(res.publishedHeight, h);
            QCOMPARE(res.publishedBgra.size(), f1.size());
            assertRgb24Match(res.publishedBgra, stride, f1, stride, w, h);
            if (gpu) {
                // Only the accepted packets reached the ring
                QVERIFY(res.maxRingPacketBytes >= std::max(key.size(), goodPkt.size()));
            }
        }

        // The GPU decode ring on its own: the copy-rect frame after the keyframe matches the
        // CPU reference and its CRC
        std::vector<std::uint8_t> gpuOut;
        int outW = 0, outH = 0;
        std::vector<std::uint32_t> gpuCrcs;
        QVERIFY(LosslessMetalRenderer::runHeadlessGpuDecodeSelfTest({&key, &goodPkt}, gpuOut, outW, outH, gpuCrcs));
        QCOMPARE(outW, w);
        QCOMPARE(outH, h);
        assertRgb24Match(gpuOut, stride, f1, stride, w, h);
        QCOMPARE(gpuCrcs.size(), static_cast<std::size_t>(2));
        sds::lossless::frame_header_t goodHdr {};
        QVERIFY(sds::lossless::parse_frame_header(goodPkt.data(), goodPkt.size(), goodHdr));
        const std::uint32_t goodCrc = static_cast<std::uint32_t>(goodHdr.frame_hash[0]) |
                                      (static_cast<std::uint32_t>(goodHdr.frame_hash[1]) << 8) |
                                      (static_cast<std::uint32_t>(goodHdr.frame_hash[2]) << 16) |
                                      (static_cast<std::uint32_t>(goodHdr.frame_hash[3]) << 24);
        QCOMPARE(gpuCrcs[1], goodCrc);

        // The CPU decoder refuses the same packets and keeps its reference
        sds::lossless::cpu_decoder_t dec(1);
        dec.set_expected_size(w, h);
        QVERIFY(dec.decode_frame(key.data(), key.size(), true, nullptr, nullptr));
        for (const auto& p : badPkts) {
            QVERIFY(!dec.decode_frame(p.data(), p.size(), true, nullptr, nullptr));
        }
        sds::lossless::decode_stats_t stats {};
        QVERIFY(dec.decode_frame(goodPkt.data(), goodPkt.size(), true, nullptr, &stats));
        QVERIFY(stats.hash_matched);
        std::vector<std::uint8_t> cpuOut(dec.current_bgra(), dec.current_bgra() + static_cast<std::size_t>(dec.stride()) * h);
        assertRgb24Match(cpuOut, dec.stride(), f1, stride, w, h);
    }

    void setStreamSizeTransitionsCleanlyAcrossGpuAndCpu()
    {
        const std::pair<std::pair<int, int>, std::pair<int, int>> transitions[] = {
            { { 128, 96 }, { 320, 180 } },
            { { 320, 180 }, { 128, 96 } },
        };

        for (const auto& [initialDims, resizedDims] : transitions) {
            const int w1 = initialDims.first;
            const int h1 = initialDims.second;
            const int s1 = w1 * 4;
            const int w2 = resizedDims.first;
            const int h2 = resizedDims.second;
            const int s2 = w2 * 4;

            std::vector<std::uint8_t> pre0 = makeRichDesktopBgra(w1, h1, 17);
            std::vector<std::uint8_t> pre1 = pre0;
            for (int y = 8; y < 24; ++y) {
                for (int x = 16; x < 32; ++x) {
                    const std::size_t off = (static_cast<std::size_t>(y) * w1 + x) * 4u;
                    pre1[off + 0] ^= 0x33u;
                    pre1[off + 1] ^= 0x55u;
                }
            }

            std::vector<std::uint8_t> post0 = makeRichDesktopBgra(w2, h2, 91);
            std::vector<std::uint8_t> post1 = post0;
            for (int y = 16; y < 40; ++y) {
                for (int x = 24; x < 56; ++x) {
                    const std::size_t off = (static_cast<std::size_t>(y) * w2 + x) * 4u;
                    post1[off + 1] ^= 0x7Au;
                    post1[off + 2] ^= 0x4Cu;
                }
            }

            sds::lossless::cpu_encoder_t enc1(2);
            std::vector<std::uint8_t> preKey, preDelta;
            QVERIFY(enc1.encode_frame(pre0.data(), s1, w1, h1, 1, 1000,
                                      sds::lossless::hash_algo_e::crc32c, true, preKey));
            QVERIFY(enc1.encode_frame(pre1.data(), s1, w1, h1, 2, 2000,
                                      sds::lossless::hash_algo_e::crc32c, false, preDelta));

            sds::lossless::cpu_encoder_t enc2(2);
            std::vector<std::uint8_t> postKey, postDelta;
            QVERIFY(enc2.encode_frame(post0.data(), s2, w2, h2, 3, 3000,
                                      sds::lossless::hash_algo_e::crc32c, true, postKey));
            QVERIFY(enc2.encode_frame(post1.data(), s2, w2, h2, 4, 4000,
                                      sds::lossless::hash_algo_e::crc32c, false, postDelta));

            const std::vector<bool> expectedAccepted { true, true, true, true };
            for (bool gpu : { true, false }) {
                LosslessMetalRenderer::HeadlessPresentResult res;
                if (!LosslessMetalRenderer::runHeadlessDynamicResizeSelfTest(
                        w1, h1, w2, h2, gpu,
                        { &preKey, &preDelta },
                        { &postKey, &postDelta },
                        res)) {
                    QSKIP("Metal device not available on this runner");
                }
                QCOMPARE(res.accepted, expectedAccepted);
                QCOMPARE(res.asyncFaults, 0u);
                QCOMPARE(res.rejectedPublishes, static_cast<std::uint64_t>(0));
                QCOMPARE(res.publishedFrames, static_cast<std::uint64_t>(4));
                QCOMPARE(res.publishedWidth, w2);
                QCOMPARE(res.publishedHeight, h2);
                QCOMPARE(res.publishedBgra.size(), post1.size());
                assertRgb24Match(res.publishedBgra, s2, post1, s2, w2, h2);
            }
        }
    }

    void concurrentStopWaitingAndSetStreamSizeNeverDeadlocksOrFaults()
    {
        const int w1 = 128, h1 = 96;
        const int w2 = 320, h2 = 180;

        std::vector<std::uint8_t> a0 = makeRichDesktopBgra(w1, h1, 31);
        std::vector<std::uint8_t> a1 = a0;
        a1[0] ^= 0x5Au;
        std::vector<std::uint8_t> b0 = makeRichDesktopBgra(w2, h2, 73);
        std::vector<std::uint8_t> b1 = b0;
        b1[0] ^= 0xA5u;

        sds::lossless::cpu_encoder_t enc1(1);
        std::vector<std::uint8_t> key1, delta1;
        QVERIFY(enc1.encode_frame(a0.data(), w1 * 4, w1, h1, 1, 1000,
                                  sds::lossless::hash_algo_e::crc32c, true, key1));
        QVERIFY(enc1.encode_frame(a1.data(), w1 * 4, w1, h1, 2, 2000,
                                  sds::lossless::hash_algo_e::crc32c, false, delta1));

        sds::lossless::cpu_encoder_t enc2(1);
        std::vector<std::uint8_t> key2, delta2;
        QVERIFY(enc2.encode_frame(b0.data(), w2 * 4, w2, h2, 3, 3000,
                                  sds::lossless::hash_algo_e::crc32c, true, key2));
        QVERIFY(enc2.encode_frame(b1.data(), w2 * 4, w2, h2, 4, 4000,
                                  sds::lossless::hash_algo_e::crc32c, false, delta2));

        QVERIFY(LosslessMetalRenderer::runHeadlessConcurrentStopAndResizeSelfTest(
            w1, h1, w2, h2, key1, delta1, key2, delta2));
    }
};

int runMetalLosslessTests(int argc, char** argv)
{
    MetalLosslessTest t;
    return QTest::qExec(&t, argc, argv);
}

#include "test_metal_lossless.moc"
