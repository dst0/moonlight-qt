#pragma once

#include "lossless_renderer.h"

#include <QMutex>

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

class LosslessMetalRenderer final : public ILosslessRenderer
{
public:
    LosslessMetalRenderer() = default;
    ~LosslessMetalRenderer() override;

    bool initialize(SDL_Window* window,
                    int width,
                    int height,
                    bool enableVsync,
                    Overlay::OverlayManager* overlayManager,
                    bool preferGpuCompute) override;

    bool presentPacket(const std::uint8_t* packet,
                       std::size_t len,
                       const sds::lossless::frame_header_t& hdr,
                       bool useGpuCompute,
                       bool verifyHash,
                       bool& outHashOk,
                       std::uint64_t& outDecodeUs,
                       std::uint64_t& outHashUs) override;

    void renderOnMainThread() override;
    void setStreamSize(int width, int height) override;
    void stopWaiting() override;
    bool notifyWindowChanged(PWINDOW_STATE_CHANGE_INFO info) override;
    void notifyOverlayUpdated(Overlay::OverlayType type) override;

    const char* backendName() const override
    {
        return m_UsingGpuCompute.load(std::memory_order_acquire) ? "Metal-GPU-Compute" : "Metal-CPU-SIMD";
    }
    bool isGpuComputeActive() const override { return m_UsingGpuCompute.load(std::memory_order_acquire); }
    bool supportsGpuCompute() const override { return m_GpuPipelineReady; }
    std::uint32_t takeAsyncFaults() override;
    bool rendersOnOwnThread() const override { return m_RenderThread.joinable(); }
    std::uint64_t ownThreadRenderedFrames() const override {
        return m_OwnRendered.load(std::memory_order_relaxed);
    }

    // Headless Metal GPU decode helper for automated bit-exact cross-parity unit testing
    static bool runHeadlessGpuDecodeSelfTest(const std::vector<const std::vector<std::uint8_t>*>& packets,
                                             std::vector<std::uint8_t>& outFinalBgra,
                                             int& outWidth,
                                             int& outHeight,
                                             std::vector<std::uint32_t>& outCrc32cPerFrame);

    struct HeadlessPresentResult
    {
        std::vector<bool> accepted;              // presentPacket() result per packet
        std::uint64_t publishedFrames = 0;       // frames handed to the render thread
        std::uint64_t rejectedPublishes = 0;     // publishFrame() calls refused by the size check
        int publishedWidth = 0;
        int publishedHeight = 0;
        std::vector<std::uint8_t> publishedBgra; // last published frame
        std::uint32_t asyncFaults = 0;
        std::size_t maxRingPacketBytes = 0;      // largest packet buffer in the decode ring
    };

    // Headless check of the real presentPacket() path for a streamWidth x streamHeight stream
    // (async GPU decode ring or CPU decoder, completion handlers, publishFrame) without a
    // window or render thread. Waits for the ring to drain before returning.
    static bool runHeadlessPresentSelfTest(int streamWidth,
                                           int streamHeight,
                                           bool useGpuCompute,
                                           const std::vector<const std::vector<std::uint8_t>*>& packets,
                                           HeadlessPresentResult& out);

    static bool runHeadlessDynamicResizeSelfTest(int initialWidth,
                                                 int initialHeight,
                                                 int resizedWidth,
                                                 int resizedHeight,
                                                 bool useGpuCompute,
                                                 const std::vector<const std::vector<std::uint8_t>*>& preResizePackets,
                                                 const std::vector<const std::vector<std::uint8_t>*>& postResizePackets,
                                                 HeadlessPresentResult& out);

    static bool runHeadlessConcurrentStopAndResizeSelfTest(int w1,
                                                           int h1,
                                                           int w2,
                                                           int h2,
                                                           const std::vector<std::uint8_t>& key1,
                                                           const std::vector<std::uint8_t>& delta1,
                                                           const std::vector<std::uint8_t>& key2,
                                                           const std::vector<std::uint8_t>& delta2);

    struct HeadlessInnerCheckResult
    {
        bool ringAcceptedWrongSize = true;        // gpuDecodeFrame() with the packet's own header
        bool ringAcceptedMismatchedHeader = true; // gpuDecodeFrame() told the negotiated size
        std::size_t ringPacketBytes = 0;          // largest ring packet buffer afterwards
        bool publishedWrongSize = true;           // publishFrame() with the packet's size
        bool publishedShortBuffer = true;         // publishFrame() with a too small buffer
        bool publishedValid = false;              // control: negotiated size, full buffer
        std::uint64_t rejectedPublishes = 0;
        std::uint64_t publishedFrames = 0;
    };

    // Calls the decode ring (gpuDecodeFrame) and publishFrame() directly, bypassing
    // presentPacket()'s size check, for a streamWidth x streamHeight stream and a packet of
    // another size, so their own checks are exercised.
    static bool runHeadlessInnerChecksSelfTest(int streamWidth,
                                               int streamHeight,
                                               const std::vector<std::uint8_t>& wrongSizePacket,
                                               HeadlessInnerCheckResult& out);
    // Headless Metal GPU async 3-ring fault-recovery and incremental CRC reset self-test
    static bool runHeadlessGpuFaultRecoverySelfTest(const std::vector<const std::vector<std::uint8_t>*>& preFaultPackets,
                                                   const std::vector<std::uint8_t>& corruptPacket,
                                                   const std::vector<std::uint8_t>* postFaultDelta,
                                                   const std::vector<const std::vector<std::uint8_t>*>& recoveryPackets,
                                                   std::uint32_t& outAsyncFaults,
                                                   bool& outPostFaultDeltaRejected,
                                                   std::vector<std::uint8_t>& outFinalBgra,
                                                   int& outWidth,
                                                   int& outHeight);

private:
    void publishFrame(void* mtlBufferPtr, int w, int h, std::uint64_t seq);
    void renderThreadLoop();

    struct Impl;
    Impl* m_Impl = nullptr;

    SDL_Window* m_Window = nullptr;
    Overlay::OverlayManager* m_OverlayManager = nullptr;
    std::atomic<int> m_StreamWidth {0};
    std::atomic<int> m_StreamHeight {0};
    bool m_EnableVsync = true;
    bool m_GpuPipelineReady = false;
    std::atomic_bool m_UsingGpuCompute {false};

    sds::lossless::cpu_decoder_t m_CpuDecoder;
    std::atomic<bool> m_OverlayDirty[Overlay::OverlayMax] {};

    std::mutex m_RenderMutex;
    std::condition_variable m_RenderCv;
    std::thread m_RenderThread;
    bool m_StopRender = false;
    bool m_ForceRedraw = false;
    std::uint64_t m_PublishedSeq = 0;
    std::uint64_t m_RenderedSeq = 0;
    void* m_PublishedBuf = nullptr;
    int m_PublishedW = 0;
    int m_PublishedH = 0;
    std::uint64_t m_PublishedCount = 0;
    std::atomic<std::uint64_t> m_RejectedPublishes {0};
    std::atomic<std::uint64_t> m_OwnRendered {0};
};
