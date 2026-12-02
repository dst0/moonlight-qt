#include "lossless_decoder.h"

#include "lossless_cursor.h"
#include "lossless_d3d11.h"
#include "lossless_metal.h"
#include "lossless_sdl.h"
#include "lossless_vulkan.h"
#include "streaming/input/input.h"
#include "streaming/session.h"
#include "streaming/streamutils.h"

#include <QDateTime>
#include <SDL.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <exception>
#include <new>

namespace {

// Wrong-size frames are tolerated this long (e.g. while the host switches its display mode)
// before the session ends with an explanation instead of a frozen picture.
constexpr int kSizeMismatchGraceMs = 3000;

sds::lossless::hash_algo_e toCodecHashAlgo(StreamingPreferences::LosslessHashMode mode)
{
    switch (mode) {
    case StreamingPreferences::LHM_BLAKE3:
        return sds::lossless::hash_algo_e::blake3;
    case StreamingPreferences::LHM_OFF:
        return sds::lossless::hash_algo_e::none;
    case StreamingPreferences::LHM_CRC32C:
    default:
        return sds::lossless::hash_algo_e::crc32c;
    }
}

const char* hashAlgoLabel(sds::lossless::hash_algo_e algo)
{
    switch (algo) {
    case sds::lossless::hash_algo_e::blake3:
        return "BLAKE3";
    case sds::lossless::hash_algo_e::crc32c:
        return "CRC32C";
    case sds::lossless::hash_algo_e::none:
    default:
        return "OFF";
    }
}

} // namespace

LosslessVideoDecoder::LosslessVideoDecoder() = default;

LosslessVideoDecoder::~LosslessVideoDecoder()
{
    m_Stopping.store(true, std::memory_order_release);
    if (m_Renderer) {
        m_Renderer->stopWaiting();
    }
    if (m_Client) {
        m_Client->wakeWaiters();
    }
    if (m_DecodeThread) {
        SDL_WaitThread(m_DecodeThread, nullptr);
        m_DecodeThread = nullptr;
    }
    if (m_Client) {
        m_Client->stop();
    }
    if (m_OverlayRegistered) {
        if (Session* s = Session::get()) {
            s->getOverlayManager().setOverlayRenderer(nullptr);
        }
        m_OverlayRegistered = false;
    }
    if (m_CursorTimer != 0) {
        SDL_RemoveTimer(m_CursorTimer);
        m_CursorTimer = 0;
    }
    if (m_ActiveCursor) {
        if (SDL_WasInit(SDL_INIT_VIDEO)) {
            SDL_SetCursor(SDL_GetDefaultCursor());
        }
        SDL_FreeCursor(m_ActiveCursor);
        m_ActiveCursor = nullptr;
    }
    m_Client.reset();
    m_Renderer.reset();
}

bool LosslessVideoDecoder::initialize(PDECODER_PARAMETERS params)
{
    if (!params) {
        return false;
    }
    m_Params = *params;
    m_StreamWidth.store(params->width, std::memory_order_release);
    m_StreamHeight.store(params->height, std::memory_order_release);

    if (params->testOnly) {
        return true;
    }

    Session* session = Session::get();
    Overlay::OverlayManager* overlayMgr = session ? &session->getOverlayManager() : nullptr;

    const bool preferGpu = (params->losslessDecoderMode != StreamingPreferences::LDM_CPU);
    const bool allowCpuFallback = true;

#ifdef Q_OS_MACOS
    {
        auto metal = std::make_unique<LosslessMetalRenderer>();
        if (metal->initialize(params->window, params->width, params->height,
                              params->enableVsync, overlayMgr, preferGpu)) {
            m_Renderer = std::move(metal);
        }
    }
#elif defined(Q_OS_WIN32)
    {
        auto d3d = std::make_unique<LosslessD3D11Renderer>();
        if (d3d->initialize(params->window, params->width, params->height,
                            params->enableVsync, overlayMgr, preferGpu)) {
            m_Renderer = std::move(d3d);
        }
    }
#elif defined(Q_OS_LINUX)
    if (preferGpu) {
        auto vk = std::make_unique<LosslessVulkanRenderer>();
        if (vk->initialize(params->window, params->width, params->height,
                           params->enableVsync, overlayMgr, true)) {
            m_Renderer = std::move(vk);
        }
    }
#endif

    if (!m_Renderer && allowCpuFallback) {
        auto sdl = std::make_unique<LosslessSdlRenderer>();
        if (sdl->initialize(params->window, params->width, params->height,
                            params->enableVsync, overlayMgr, false)) {
            m_Renderer = std::move(sdl);
        }
    }

    if (!m_Renderer) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "LosslessVideoDecoder: failed to initialize any lossless renderer");
        return false;
    }

    if (overlayMgr) {
        overlayMgr->setOverlayRenderer(this);
        m_OverlayRegistered = true;
    }

    SdsLosslessClient::Config cfg;
    cfg.host = params->losslessHostAddress;
    cfg.httpsPort = params->losslessHttpsPort;
    cfg.serverCert = params->losslessServerCert;
    cfg.clientCert = params->losslessClientCert;
    cfg.clientKey = params->losslessClientKey;
    cfg.hashAlgo = toCodecHashAlgo(params->losslessHashMode);
    cfg.clientCursor = params->losslessClientCursor;
    cfg.expectedWidth = params->width;
    cfg.expectedHeight = params->height;

    auto onCursorReady = [this]() {
        if (!m_Stopping.load(std::memory_order_acquire) &&
            !m_CursorPending.exchange(true, std::memory_order_acq_rel)) {
            SDL_Event event {};
            event.type = SDL_USEREVENT;
            event.user.code = SDL_CODE_LOSSLESS_CURSOR;
            SDL_PushEvent(&event);
        }
    };

    m_Client = std::make_unique<SdsLosslessClient>(cfg, std::function<void()>(), std::move(onCursorReady));
    m_Client->start();

    m_RuntimeUseGpu.store(preferGpu && m_Renderer->supportsGpuCompute(), std::memory_order_release);
    m_LastOverlayMs = static_cast<std::uint64_t>(QDateTime::currentMSecsSinceEpoch());
    m_LastOverlayMsAtomic.store(m_LastOverlayMs, std::memory_order_release);

    m_Stopping.store(false, std::memory_order_release);
    m_DecodeThread = SDL_CreateThread(LosslessVideoDecoder::decodeThreadProc, "LosslessDecode", this);
    if (!m_DecodeThread) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "LosslessVideoDecoder: failed to create decode thread: %s", SDL_GetError());
        m_Client->stop();
        m_Client.reset();
        return false;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "LosslessVideoDecoder initialized (%s, hash=%s)",
                m_Renderer->backendName(),
                hashAlgoLabel(cfg.hashAlgo));
    return true;
}

bool LosslessVideoDecoder::isHardwareAccelerated()
{
    return m_Renderer ? m_Renderer->isGpuComputeActive() : false;
}

bool LosslessVideoDecoder::isAlwaysFullScreen()
{
    return false;
}

bool LosslessVideoDecoder::isHdrSupported()
{
    return false;
}

int LosslessVideoDecoder::getDecoderCapabilities()
{
    return CAPABILITY_DIRECT_SUBMIT;
}

int LosslessVideoDecoder::getDecoderColorspace()
{
    return COLORSPACE_REC_709;
}

int LosslessVideoDecoder::getDecoderColorRange()
{
    return COLOR_RANGE_FULL;
}

QSize LosslessVideoDecoder::getDecoderMaxResolution()
{
    return QSize(sds::lossless::MAX_FRAME_DIM, sds::lossless::MAX_FRAME_DIM);
}

int LosslessVideoDecoder::submitDecodeUnit(PDECODE_UNIT)
{
    // LosslessVideoDecoder receives SDLL frames over SdsLosslessClient instead of RTP/FFmpeg.
    return DR_OK;
}

void LosslessVideoDecoder::renderFrameOnMainThread()
{
    m_RenderPending.store(false, std::memory_order_release);
    if (!m_Renderer) {
        return;
    }
    m_Renderer->renderOnMainThread();
    m_RenderedFrames.fetch_add(1, std::memory_order_relaxed);
    updateDebugOverlayIfDue();
}

void LosslessVideoDecoder::setHdrMode(bool)
{
    // Bit-exact SDLL v1 lossless mode operates strictly in canonical SDR 8-bit RGB24.
}

bool LosslessVideoDecoder::notifyWindowChanged(PWINDOW_STATE_CHANGE_INFO info)
{
    if (info && (info->stateChangeFlags & WINDOW_STATE_CHANGE_SIZE) &&
        m_Params.losslessClientCursor && m_HasCursorPkt && m_LastCursorConnected) {
        m_ReapplyCursor.store(true, std::memory_order_release);
        if (!m_CursorPending.exchange(true, std::memory_order_acq_rel)) {
            SDL_Event event {};
            event.type = SDL_USEREVENT;
            event.user.code = SDL_CODE_LOSSLESS_CURSOR;
            SDL_PushEvent(&event);
        }
    }
    if (!m_Renderer) {
        return true;
    }
    return m_Renderer->notifyWindowChanged(info);
}

void LosslessVideoDecoder::applyCursorOnMainThread(SdlInputHandler* input)
{
    m_CursorPending.store(false, std::memory_order_release);
    if (!m_Params.losslessClientCursor || !m_Client) {
        return;
    }

    sds::lossless::cursor_packet_t latest {};
    bool connected = false;
    bool updated = false;
    while (m_Client->popLatestCursor(latest, connected)) {
        if (connected &&
            (latest.flags & sds::lossless::CURSOR_FLAG_SHAPE) == 0 &&
            (latest.flags & sds::lossless::CURSOR_FLAG_VISIBLE) != 0 &&
            latest.serial == m_LastCursorPkt.serial &&
            !m_LastCursorPkt.bgra.empty()) {
            latest.width = m_LastCursorPkt.width;
            latest.height = m_LastCursorPkt.height;
            latest.hot_x = m_LastCursorPkt.hot_x;
            latest.hot_y = m_LastCursorPkt.hot_y;
            latest.bgra = std::move(m_LastCursorPkt.bgra);
        }
        m_LastCursorPkt = std::move(latest);
        m_LastCursorConnected = connected;
        m_HasCursorPkt = true;
        updated = true;
    }

    const bool reapply = m_ReapplyCursor.exchange(false, std::memory_order_acq_rel);
    const bool deferred = m_CursorDeferred;
    if (!updated && !reapply && !deferred) {
        return;
    }
    if (!m_HasCursorPkt) {
        return;
    }

    if (!m_LastCursorConnected) {
        m_CursorDeferred = false;
        m_CursorGate.reset();
        if (input) {
            input->setClientSideCursorActive(false);
        }
        if (m_ActiveCursor) {
            if (SDL_WasInit(SDL_INIT_VIDEO)) {
                SDL_SetCursor(SDL_GetDefaultCursor());
            }
            SDL_FreeCursor(m_ActiveCursor);
            m_ActiveCursor = nullptr;
        }
        return;
    }

    // The host decides how often cursor updates arrive; creating OS cursors is bounded here.
    // A throttled update is applied by a later event (the newest one wins), never dropped.
    const std::int64_t nowMs = static_cast<std::int64_t>(SDL_GetTicks());
    const int waitMs = m_CursorGate.admit(nowMs);
    if (waitMs > 0) {
        // One timer per deferral; re-armed if the previous one already fired without the
        // update being applied.
        if (!m_CursorDeferred || nowMs >= m_CursorDeferredUntilMs) {
            m_CursorDeferred = true;
            m_CursorDeferredUntilMs = nowMs + waitMs;
            // The callback touches no decoder state, so it is safe even if it fires after
            // this decoder is gone; the event is then a no-op.
            m_CursorTimer = SDL_AddTimer(static_cast<Uint32>(waitMs + 1), [](Uint32, void*) -> Uint32 {
                SDL_Event event {};
                event.type = SDL_USEREVENT;
                event.user.code = SDL_CODE_LOSSLESS_CURSOR;
                SDL_PushEvent(&event);
                return 0;
            }, nullptr);
            if (m_CursorTimer == 0) {
                m_CursorDeferred = false;
            }
        }
        return;
    }
    m_CursorDeferred = false;
    m_CursorTimer = 0;

    // Never trust host sizes when building the OS cursor: re-validate the image and clamp the
    // scaled size and hotspot (sds::lossless::compute_cursor_geometry).
    sds::lossless::cursor_geometry_t geo {};
    bool visible = false;
    if (sds::lossless::cursor_image_renderable(m_LastCursorPkt)) {
        int winW = m_Params.width;
        int winH = m_Params.height;
        if (m_Params.window) {
            SDL_GetWindowSize(m_Params.window, &winW, &winH);
        }
        const int streamW = std::max(1, m_StreamWidth.load(std::memory_order_acquire));
        const int streamH = std::max(1, m_StreamHeight.load(std::memory_order_acquire));
        SDL_Rect src {0, 0, streamW, streamH};
        SDL_Rect dst {0, 0, std::max(1, winW), std::max(1, winH)};
        StreamUtils::scaleSourceToDestinationSurface(&src, &dst);
        visible = sds::lossless::compute_cursor_geometry(m_LastCursorPkt, streamW, streamH, dst.w, dst.h, geo);
    }

    SDL_Cursor* nextCursor = nullptr;
    if (!visible) {
        std::uint32_t emptyPx = 0u;
        SDL_Surface* surf = SDL_CreateRGBSurfaceWithFormatFrom(
            &emptyPx, 1, 1, 32, 4, SDL_PIXELFORMAT_BGRA32);
        if (surf) {
            nextCursor = SDL_CreateColorCursor(surf, 0, 0);
            SDL_FreeSurface(surf);
        }
    } else {
        // cursor_image_renderable(): bgra holds exactly srcW * srcH * 4 bytes
        const int srcW = static_cast<int>(m_LastCursorPkt.width);
        const int srcH = static_cast<int>(m_LastCursorPkt.height);
        SDL_Surface* srcSurf = SDL_CreateRGBSurfaceWithFormatFrom(
            const_cast<std::uint8_t*>(m_LastCursorPkt.bgra.data()),
            srcW, srcH, 32, srcW * 4, SDL_PIXELFORMAT_BGRA32);
        if (srcSurf) {
            if (geo.width == srcW && geo.height == srcH) {
                nextCursor = SDL_CreateColorCursor(srcSurf, geo.hot_x, geo.hot_y);
            } else {
                SDL_Surface* scaledSurf = SDL_CreateRGBSurfaceWithFormat(
                    0, geo.width, geo.height, 32, SDL_PIXELFORMAT_BGRA32);
                if (scaledSurf) {
                    SDL_SetSurfaceBlendMode(srcSurf, SDL_BLENDMODE_NONE);
                    if (SDL_BlitScaled(srcSurf, nullptr, scaledSurf, nullptr) == 0) {
                        nextCursor = SDL_CreateColorCursor(scaledSurf, geo.hot_x, geo.hot_y);
                    }
                    SDL_FreeSurface(scaledSurf);
                }
            }
            SDL_FreeSurface(srcSurf);
        }
    }

    if (nextCursor) {
        SDL_SetCursor(nextCursor);
        if (m_ActiveCursor) {
            SDL_FreeCursor(m_ActiveCursor);
        }
        m_ActiveCursor = nextCursor;
        if (input) {
            input->setClientSideCursorActive(true);
        }
    }
}

void LosslessVideoDecoder::notifyOverlayUpdated(Overlay::OverlayType type)
{
    if (m_Renderer) {
        m_Renderer->notifyOverlayUpdated(type);
    }
}

int LosslessVideoDecoder::decodeThreadProc(void* context)
{
    static_cast<LosslessVideoDecoder*>(context)->runDecodeLoop();
    return 0;
}

void LosslessVideoDecoder::runDecodeLoop()
{
    const bool verifyHash = (m_Params.losslessHashMode != StreamingPreferences::LHM_OFF);

    auto pushRenderEvent = [this]() {
        if (!m_RenderPending.exchange(true, std::memory_order_acq_rel)) {
            SDL_Event event {};
            event.type = SDL_USEREVENT;
            event.user.code = SDL_CODE_FRAME_READY;
            SDL_PushEvent(&event);
        }
    };

    auto presentGuarded = [this](const SdsLosslessClient::FramePacket& pkt, bool tryGpu, bool verifyHash,
                                 bool& hashOk, std::uint64_t& decodeUs, std::uint64_t& hashUs) -> bool {
        // The renderers reject frames whose size differs from the negotiated stream size;
        // an allocation failure (or any other exception) drops the frame instead of
        // terminating the process.
        try {
            return m_Renderer->presentPacket(
                reinterpret_cast<const std::uint8_t*>(pkt.bytes.constData()),
                static_cast<std::size_t>(pkt.bytes.size()),
                pkt.header,
                tryGpu,
                verifyHash,
                hashOk,
                decodeUs,
                hashUs);
        } catch (const std::bad_alloc&) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "LosslessVideoDecoder: out of memory decoding frame #%llu; dropping it",
                         static_cast<unsigned long long>(pkt.header.frame_id));
        } catch (const std::exception& e) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "LosslessVideoDecoder: exception decoding frame #%llu: %s",
                         static_cast<unsigned long long>(pkt.header.frame_id), e.what());
        }
        hashOk = false;
        return false;
    };

    auto terminateOnPersistentSizeMismatch = [this]() -> bool {
        int w = 0;
        int h = 0;
        if (!m_Client || !m_Client->persistentSizeMismatch(kSizeMismatchGraceMs, &w, &h)) {
            return false;
        }
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "LosslessVideoDecoder: host keeps sending %dx%d frames, negotiated %dx%d",
                     w, h, m_Params.width, m_Params.height);
        if (Session* s = Session::get()) {
            s->terminateWithError(QObject::tr("The host sent %1x%2 lossless video, but this stream was set up for %3x%4. "
                                              "Enable \"Match host resolution while streaming\" for this PC or choose the host's resolution.")
                                      .arg(w).arg(h).arg(m_Params.width).arg(m_Params.height));
        }
        return true;
    };

    while (!m_Stopping.load(std::memory_order_acquire)) {
        auto checkAsyncFaults = [this]() {
            if (!m_Renderer) {
                return;
            }
            if (const std::uint32_t faults = m_Renderer->takeAsyncFaults(); faults > 0) {
                const auto cnt = m_HashMismatches.fetch_add(faults, std::memory_order_relaxed) + faults;
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "LosslessVideoDecoder: async GPU decode/hash fault #%llu (total mismatches: %llu), requesting keyframe!",
                            static_cast<unsigned long long>(faults),
                            static_cast<unsigned long long>(cnt));
                if (m_Client) {
                    m_Client->requestKeyframe();
                }
            }
        };

        auto pushOverlayTickIfDue = [&]() {
            if (Session* s = Session::get();
                s && s->getOverlayManager().isOverlayEnabled(Overlay::OverlayDebug)) {
                const std::uint64_t nowMs = static_cast<std::uint64_t>(QDateTime::currentMSecsSinceEpoch());
                if (nowMs - m_LastOverlayMsAtomic.load(std::memory_order_acquire) >= 500) {
                    pushRenderEvent();
                }
            }
        };

        if (terminateOnPersistentSizeMismatch()) {
            break;
        }
        if (m_Client && m_Client->hadPinFailure()) {
            const QString err = m_Client->lastError();
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "LosslessVideoDecoder: TLS certificate pinning/auth error: %s",
                         qUtf8Printable(err));
            if (Session* s = Session::get()) {
                s->terminateWithError(QObject::tr("Lossless video connection terminated: %1").arg(err));
            }
            break;
        }

        SdsLosslessClient::FramePacket pkt;
        if (!m_Client || !m_Client->popFrame(pkt, 25)) {
            if (m_Client && m_Client->hadPinFailure()) {
                const QString err = m_Client->lastError();
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "LosslessVideoDecoder: TLS certificate pinning/auth error: %s",
                             qUtf8Printable(err));
                if (Session* s = Session::get()) {
                    s->terminateWithError(QObject::tr("Lossless video connection terminated: %1").arg(err));
                }
                break;
            }
            checkAsyncFaults();
            pushOverlayTickIfDue();
            continue;
        }
        if (m_Stopping.load(std::memory_order_acquire)) {
            break;
        }
        if (static_cast<int>(pkt.header.width) != m_Params.width ||
            static_cast<int>(pkt.header.height) != m_Params.height) {
            // SdsLosslessClient never queues such a frame; refuse it here as well.
            continue;
        }

        m_ReceivedFrames.fetch_add(1, std::memory_order_relaxed);
        m_TotalBytes.fetch_add(static_cast<std::uint64_t>(pkt.bytes.size()), std::memory_order_relaxed);
        m_StreamWidth.store(pkt.header.width, std::memory_order_release);
        m_StreamHeight.store(pkt.header.height, std::memory_order_release);
        m_LastHostGpu.store((pkt.header.flags & sds::lossless::FLAG_GPU_ENCODED) != 0, std::memory_order_release);

        bool hashOk = true;
        std::uint64_t decodeUs = 0;
        std::uint64_t hashUs = 0;
        const bool tryGpu = m_RuntimeUseGpu.load(std::memory_order_acquire);
        const bool ok = presentGuarded(pkt, tryGpu, verifyHash, hashOk, decodeUs, hashUs);

        if (m_Stopping.load(std::memory_order_acquire)) {
            break;
        }

        if (!ok) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "LosslessVideoDecoder: frame #%llu decode failed, requesting keyframe",
                        static_cast<unsigned long long>(pkt.header.frame_id));
            if (m_Client) {
                m_Client->ackFrame(static_cast<std::uint32_t>(pkt.header.frame_id));
                m_Client->requestKeyframe();
            }
            checkAsyncFaults();
            continue;
        }

        if (m_Client) {
            m_Client->ackFrame(static_cast<std::uint32_t>(pkt.header.frame_id));
        }

        m_DecodedFrames.fetch_add(1, std::memory_order_relaxed);
        m_LastDecodeUs.store(decodeUs, std::memory_order_relaxed);
        m_LastHashUs.store(hashUs, std::memory_order_relaxed);

        if (verifyHash && pkt.header.hash_algo != sds::lossless::hash_algo_e::none) {
            m_HashVerifiedFrames.fetch_add(1, std::memory_order_relaxed);
            if (!hashOk) {
                const auto cnt = m_HashMismatches.fetch_add(1, std::memory_order_relaxed) + 1;
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "LosslessVideoDecoder: BIT-EXACT HASH MISMATCH #%llu on frame #%llu (%s), requesting keyframe!",
                            static_cast<unsigned long long>(cnt),
                            static_cast<unsigned long long>(pkt.header.frame_id),
                            hashAlgoLabel(pkt.header.hash_algo));
                if (m_Client) {
                    m_Client->requestKeyframe();
                }
            }
        }
        checkAsyncFaults();

        if (m_Renderer->rendersOnOwnThread()) {
            pushOverlayTickIfDue();
        } else {
            pushRenderEvent();
        }
    }
}

void LosslessVideoDecoder::updateDebugOverlayIfDue()
{
    Session* session = Session::get();
    if (!session || !session->getOverlayManager().isOverlayEnabled(Overlay::OverlayDebug)) {
        return;
    }
    const std::uint64_t nowMs = static_cast<std::uint64_t>(QDateTime::currentMSecsSinceEpoch());
    if (m_LastOverlayMs == 0) {
        m_LastOverlayMs = nowMs;
        m_LastOverlayMsAtomic.store(nowMs, std::memory_order_release);
        return;
    }
    const std::uint64_t elapsedMs = nowMs - m_LastOverlayMs;
    if (elapsedMs < 500) {
        return;
    }

    const std::uint64_t curBytes = m_TotalBytes.load(std::memory_order_relaxed);
    const std::uint64_t curRecv = m_ReceivedFrames.load(std::memory_order_relaxed);
    const std::uint64_t curDec = m_DecodedFrames.load(std::memory_order_relaxed);
    const std::uint64_t curRen = (m_Renderer && m_Renderer->rendersOnOwnThread())
        ? m_Renderer->ownThreadRenderedFrames()
        : m_RenderedFrames.load(std::memory_order_relaxed);

    const double secs = static_cast<double>(elapsedMs) / 1000.0;
    const double mbps = (static_cast<double>(curBytes - m_LastOverlayBytes) * 8.0) / (secs * 1000000.0);
    const double recvFps = static_cast<double>(curRecv - m_LastOverlayReceived) / secs;
    const double decFps = static_cast<double>(curDec - m_LastOverlayDecoded) / secs;
    const double renFps = static_cast<double>(curRen - m_LastOverlayRendered) / secs;

    m_LastOverlayMs = nowMs;
    m_LastOverlayMsAtomic.store(nowMs, std::memory_order_release);
    m_LastOverlayBytes = curBytes;
    m_LastOverlayReceived = curRecv;
    m_LastOverlayDecoded = curDec;
    m_LastOverlayRendered = curRen;

    const auto hashAlgo = toCodecHashAlgo(m_Params.losslessHashMode);
    const auto mismatches = m_HashMismatches.load(std::memory_order_relaxed);
    const double decMs = static_cast<double>(m_LastDecodeUs.load(std::memory_order_relaxed)) / 1000.0;
    const double hashMs = static_cast<double>(m_LastHashUs.load(std::memory_order_relaxed)) / 1000.0;

    char buf[512] {};
    std::snprintf(buf, sizeof(buf),
                  "Stream: %dx%d | SDLL v1 Bit-Exact Lossless RGB24\n"
                  "Host: %s | Client: %s\n"
                  "Incoming/Decode/Render FPS: %.1f / %.1f / %.1f | Bitrate: %.2f Mbps\n"
                  "Hash (%s): %s (mismatches: %llu)\n"
                  "Decode / Hash time: %.2f ms / %.2f ms",
                  m_StreamWidth.load(std::memory_order_relaxed),
                  m_StreamHeight.load(std::memory_order_relaxed),
                  m_LastHostGpu.load(std::memory_order_relaxed) ? "GPU-Compute" : "CPU-SIMD",
                  m_Renderer ? m_Renderer->backendName() : "none",
                  recvFps,
                  decFps,
                  renFps,
                  mbps,
                  hashAlgoLabel(hashAlgo),
                  (hashAlgo == sds::lossless::hash_algo_e::none) ? "DISABLED" : (mismatches == 0 ? "BIT-EXACT OK" : "RECOVERED/MISMATCH"),
                  static_cast<unsigned long long>(mismatches),
                  decMs,
                  hashMs);
    session->getOverlayManager().updateOverlayText(Overlay::OverlayDebug, buf);
}
