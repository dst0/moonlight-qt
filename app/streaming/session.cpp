#include "session.h"
#include "backend/cnsa2pqc.h"
#include "backend/identitymanager.h"
#include "backend/lanpolicy.h"
#include "backend/sdsclient.h"
#include "backend/sdslaunchparams.h"
#include "backend/streamwindowlaunch.h"
#include "backend/windowactivation.h"
#include "settings/streamingpreferences.h"
#include "streaming/macfullscreenhints.h"
#include "streaming/sessionquitfilter.h"
#include "streaming/streamutils.h"
#include "streaming/sds/sdssession.h"
#include "streaming/sds/sdstypes.h"
#include "streaming/audio/micsession.h"
#include "streaming/input/shortcutcapture.h"

#include <Limelight.h>
#include "SDL_compat.h"
#include "utils.h"

#ifdef HAVE_FFMPEG
#include "video/ffmpeg.h"
#endif
#include "video/lossless_decoder.h"

#ifdef Q_OS_DARWIN
#include "video/ffmpeg-renderers/vt.h"
#endif

#ifdef HAVE_SLVIDEO
#include "video/slvid.h"
#endif

#ifdef Q_OS_WIN32
// Scaling the icon down on Win32 looks dreadful, so render at lower res
#define ICON_SIZE 32
#else
#define ICON_SIZE 64
#endif

#define SDL_CODE_FLUSH_WINDOW_EVENT_BARRIER 100
#define SDL_CODE_GAMECONTROLLER_RUMBLE 101
#define SDL_CODE_GAMECONTROLLER_RUMBLE_TRIGGERS 102
#define SDL_CODE_GAMECONTROLLER_SET_MOTION_EVENT_STATE 103
#define SDL_CODE_GAMECONTROLLER_SET_CONTROLLER_LED 104
#define SDL_CODE_GAMECONTROLLER_SET_ADAPTIVE_TRIGGERS 105
#define SDL_CODE_FOCUS_WINDOW 106
#define SDL_CODE_STREAM_RESOLUTION_CHANGED 107

#include <openssl/crypto.h>
#include <openssl/rand.h>

#include <QtEndian>
#include <QCoreApplication>
#include <QThreadPool>
#include <QSvgRenderer>
#include <QPainter>
#include <QImage>
#include <QGuiApplication>
#include <QCursor>
#include <QScreen>

#include <mutex>
#include <optional>

#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
#include <QQuickOpenGLUtils>
#endif

CONNECTION_LISTENER_CALLBACKS Session::k_ConnCallbacks = {
    Session::clStageStarting,
    nullptr,
    Session::clStageFailed,
    nullptr,
    Session::clConnectionTerminated,
    Session::clLogMessage,
    Session::clRumble,
    Session::clConnectionStatusUpdate,
    Session::clSetHdrMode,
    Session::clRumbleTriggers,
    Session::clSetMotionEventState,
    Session::clSetControllerLED,
    Session::clSetAdaptiveTriggers
};

Session* Session::s_ActiveSession;
QSemaphore Session::s_ActiveSessionSemaphore(1);

namespace {

std::mutex s_FocusMutex;
Session* s_FocusSession = nullptr;
bool s_FocusPending = false;

struct FocusSessionRegistration
{
    explicit FocusSessionRegistration(Session* session)
        : m_Session(session)
    {
    }

    ~FocusSessionRegistration()
    {
        std::lock_guard<std::mutex> lock(s_FocusMutex);
        if (s_FocusSession == m_Session) {
            s_FocusSession = nullptr;
            s_FocusPending = false;
        }
    }

    Session* m_Session;
};

} // namespace

void Session::clStageStarting(int stage)
{
    // We know this is called on the same thread as LiStartConnection()
    // which happens to be the main thread, so it's cool to interact
    // with the GUI in these callbacks.
    emit s_ActiveSession->stageStarting(QString::fromLocal8Bit(LiGetStageName(stage)));
}

void Session::clStageFailed(int stage, int errorCode)
{
    // No Internet port test is performed (LAN-only client), so m_PortTestResults stays 0.
    unsigned int portFlags = LiGetPortFlagsFromStage(stage);

    char failingPorts[128];
    LiStringifyPortFlags(portFlags, ", ", failingPorts, sizeof(failingPorts));
    emit s_ActiveSession->stageFailed(QString::fromLocal8Bit(LiGetStageName(stage)), errorCode, QString(failingPorts));
}

void Session::clConnectionTerminated(int errorCode)
{
    unsigned int portFlags = LiGetPortFlagsFromTerminationErrorCode(errorCode);

    // Display the termination dialog if this was not intended
    switch (errorCode) {
    case ML_ERROR_GRACEFUL_TERMINATION:
        break;

    case ML_ERROR_NO_VIDEO_TRAFFIC:
        s_ActiveSession->m_UnexpectedTermination = true;

        char ports[128];
        SDL_assert(portFlags != 0);
        LiStringifyPortFlags(portFlags, ", ", ports, sizeof(ports));
        emit s_ActiveSession->displayLaunchError(tr("No video received from host.") + "\n\n"+
                                                 tr("Check your firewall and port forwarding rules for port(s): %1").arg(ports));
        break;

    case ML_ERROR_NO_VIDEO_FRAME:
        s_ActiveSession->m_UnexpectedTermination = true;
        emit s_ActiveSession->displayLaunchError(tr("Your network connection isn't performing well. Reduce your video bitrate setting or try a faster connection."));
        break;

    case ML_ERROR_PROTECTED_CONTENT:
    case ML_ERROR_UNEXPECTED_EARLY_TERMINATION:
        s_ActiveSession->m_UnexpectedTermination = true;
        emit s_ActiveSession->displayLaunchError(tr("Something went wrong on your host PC when starting the stream.") + "\n\n" +
                                                 tr("Make sure you don't have any DRM-protected content open on your host PC. You can also try restarting your host PC."));
        break;

    case ML_ERROR_FRAME_CONVERSION:
        s_ActiveSession->m_UnexpectedTermination = true;
        emit s_ActiveSession->displayLaunchError(tr("The host PC reported a fatal video encoding error.") + "\n\n" +
                                                 tr("Try disabling HDR mode, changing the streaming resolution, or changing your host PC's display resolution."));
        break;

    default:
        s_ActiveSession->m_UnexpectedTermination = true;

        // We'll assume large errors are hex values
        bool hexError = qAbs(errorCode) > 1000;
        emit s_ActiveSession->displayLaunchError(tr("Connection terminated") + "\n\n" +
                                                 tr("Error code: %1").arg(errorCode, hexError ? 8 : 0, hexError ? 16 : 10, QChar('0')));
        break;
    }

    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "Connection terminated: %d",
                 errorCode);

    // Push a quit event to the main loop
    SDL_Event event;
    event.type = SDL_QUIT;
    event.quit.timestamp = SDL_GetTicks();
    SDL_PushEvent(&event);
}

void Session::notifyStreamResolutionChanged(int width, int height)
{
    if (width <= 0 || height <= 0) {
        return;
    }
    {
        QMutexLocker lk(&m_StreamSizeMutex);
        m_StreamConfig.width = width;
        m_StreamConfig.height = height;
        if (m_InputHandler != nullptr) {
            m_InputHandler->setStreamResolution(width, height);
        }
    }
    m_ActiveVideoWidth.store(width, std::memory_order_release);
    m_ActiveVideoHeight.store(height, std::memory_order_release);

    SDL_Event event {};
    event.type = SDL_USEREVENT;
    event.user.code = SDL_CODE_STREAM_RESOLUTION_CHANGED;
    SDL_PushEvent(&event);
}

void Session::terminateWithError(const QString& message)
{
    m_UnexpectedTermination = true;
    emit displayLaunchError(message);

    SDL_Event event {};
    event.type = SDL_QUIT;
    event.quit.timestamp = SDL_GetTicks();
    SDL_PushEvent(&event);
}

void Session::clLogMessage(const char* format, ...)
{
    va_list ap;

    va_start(ap, format);
    SDL_LogMessageV(SDL_LOG_CATEGORY_APPLICATION,
                    SDL_LOG_PRIORITY_INFO,
                    format,
                    ap);
    va_end(ap);
}

void Session::clRumble(unsigned short controllerNumber, unsigned short lowFreqMotor, unsigned short highFreqMotor)
{
    // We push an event for the main thread to handle in order to properly synchronize
    // with the removal of game controllers that could result in our game controller
    // going away during this callback.
    SDL_Event rumbleEvent = {};
    rumbleEvent.type = SDL_USEREVENT;
    rumbleEvent.user.code = SDL_CODE_GAMECONTROLLER_RUMBLE;
    rumbleEvent.user.data1 = (void*)(uintptr_t)controllerNumber;
    rumbleEvent.user.data2 = (void*)(uintptr_t)((lowFreqMotor << 16) | highFreqMotor);
    SDL_PushEvent(&rumbleEvent);
}

void Session::clConnectionStatusUpdate(int connectionStatus)
{
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Connection status update: %d",
                connectionStatus);

    s_ActiveSession->m_PendingOverlays.setStatus(connectionStatus);
}

void Session::clSetHdrMode(bool enabled)
{
    // If we're in the process of recreating our decoder when we get
    // this callback, we'll drop it. The main thread will make the
    // callback when it finishes creating the new decoder.
    if (SDL_TryLockMutex(s_ActiveSession->m_DecoderLock) == 0) {
        IVideoDecoder* decoder = s_ActiveSession->m_VideoDecoder;
        if (decoder != nullptr) {
            decoder->setHdrMode(enabled);
        }
        SDL_UnlockMutex(s_ActiveSession->m_DecoderLock);
    }
}

void Session::clRumbleTriggers(uint16_t controllerNumber, uint16_t leftTrigger, uint16_t rightTrigger)
{
    // We push an event for the main thread to handle in order to properly synchronize
    // with the removal of game controllers that could result in our game controller
    // going away during this callback.
    SDL_Event rumbleEvent = {};
    rumbleEvent.type = SDL_USEREVENT;
    rumbleEvent.user.code = SDL_CODE_GAMECONTROLLER_RUMBLE_TRIGGERS;
    rumbleEvent.user.data1 = (void*)(uintptr_t)controllerNumber;
    rumbleEvent.user.data2 = (void*)(uintptr_t)((leftTrigger << 16) | rightTrigger);
    SDL_PushEvent(&rumbleEvent);
}

void Session::clSetMotionEventState(uint16_t controllerNumber, uint8_t motionType, uint16_t reportRateHz)
{
    // We push an event for the main thread to handle in order to properly synchronize
    // with the removal of game controllers that could result in our game controller
    // going away during this callback.
    SDL_Event setMotionEventStateEvent = {};
    setMotionEventStateEvent.type = SDL_USEREVENT;
    setMotionEventStateEvent.user.code = SDL_CODE_GAMECONTROLLER_SET_MOTION_EVENT_STATE;
    setMotionEventStateEvent.user.data1 = (void*)(uintptr_t)controllerNumber;
    setMotionEventStateEvent.user.data2 = (void*)(uintptr_t)((motionType << 16) | reportRateHz);
    SDL_PushEvent(&setMotionEventStateEvent);
}

void Session::clSetControllerLED(uint16_t controllerNumber, uint8_t r, uint8_t g, uint8_t b)
{
    // We push an event for the main thread to handle in order to properly synchronize
    // with the removal of game controllers that could result in our game controller
    // going away during this callback.
    SDL_Event setControllerLEDEvent = {};
    setControllerLEDEvent.type = SDL_USEREVENT;
    setControllerLEDEvent.user.code = SDL_CODE_GAMECONTROLLER_SET_CONTROLLER_LED;
    setControllerLEDEvent.user.data1 = (void*)(uintptr_t)controllerNumber;
    setControllerLEDEvent.user.data2 = (void*)(uintptr_t)(r << 16 | g << 8 | b);
    SDL_PushEvent(&setControllerLEDEvent);
}

void Session::clSetAdaptiveTriggers(uint16_t controllerNumber, uint8_t eventFlags, uint8_t typeLeft, uint8_t typeRight, uint8_t *left, uint8_t *right){
    // We push an event for the main thread to handle in order to properly synchronize
    // with the removal of game controllers that could result in our game controller
    // going away during this callback.
    SDL_Event setControllerLEDEvent = {};
    setControllerLEDEvent.type = SDL_USEREVENT;
    setControllerLEDEvent.user.code = SDL_CODE_GAMECONTROLLER_SET_ADAPTIVE_TRIGGERS;
    setControllerLEDEvent.user.data1 = (void*)(uintptr_t)controllerNumber;

    // Based on the following SDL code:
    // https://github.com/libsdl-org/SDL/blob/120c76c84bbce4c1bfed4e9eb74e10678bd83120/test/testgamecontroller.c#L286-L307
    DualSenseOutputReport *state = (DualSenseOutputReport *) SDL_malloc(sizeof(DualSenseOutputReport));
    SDL_zero(*state);
    state->validFlag0 = (eventFlags & DS_EFFECT_RIGHT_TRIGGER) | (eventFlags & DS_EFFECT_LEFT_TRIGGER);
    state->rightTriggerEffectType = typeRight;
    SDL_memcpy(state->rightTriggerEffect, right, sizeof(state->rightTriggerEffect));
    state->leftTriggerEffectType = typeLeft;
    SDL_memcpy(state->leftTriggerEffect, left, sizeof(state->leftTriggerEffect));

    setControllerLEDEvent.user.data2 = (void *) state;
    SDL_PushEvent(&setControllerLEDEvent);
}


bool Session::chooseDecoder(StreamingPreferences::VideoDecoderSelection vds,
                            StreamingPreferences::RendererSelection renderer,
                            SDL_Window* window, int videoFormat, int width, int height,
                            int frameRate, bool enableVsync, bool enableFramePacing, bool testOnly, IVideoDecoder*& chosenDecoder,
                            int packedYCoCgRMode, int logicalWidth, int logicalHeight,
                            bool adaptiveTileRefinement,
                            std::shared_ptr<AdaptiveTileInbox> refinementInbox,
                            bool losslessMode,
                            StreamingPreferences::LosslessDecoderMode losslessDecoderMode,
                            StreamingPreferences::LosslessHashMode losslessHashMode,
                            const QString& losslessHostAddress,
                            quint16 losslessHttpsPort,
                            const QSslCertificate& losslessServerCert,
                            const QSslCertificate& losslessClientCert,
                            const QSslKey& losslessClientKey,
                            bool losslessClientCursor)
{
    DECODER_PARAMETERS params{};

    // We should never have vsync enabled for test-mode.
    // It introduces unnecessary delay for renderers that may
    // block while waiting for a backbuffer swap.
    SDL_assert(!enableVsync || !testOnly);

    params.width = width;
    params.height = height;
    params.frameRate = frameRate;
    params.videoFormat = videoFormat;
    params.window = window;
    params.enableVsync = enableVsync;
    params.enableFramePacing = enableFramePacing;
    params.testOnly = testOnly;
    params.vds = vds;
    params.renderer = renderer;
    params.packedYCoCgRMode = packedYCoCgRMode;
    params.logicalWidth = logicalWidth;
    params.logicalHeight = logicalHeight;
    params.adaptiveTileRefinement = adaptiveTileRefinement;
    params.refinementInbox = std::move(refinementInbox);
    params.losslessMode = losslessMode;
    params.losslessDecoderMode = losslessDecoderMode;
    params.losslessHashMode = losslessHashMode;
    params.losslessHostAddress = losslessHostAddress;
    params.losslessHttpsPort = losslessHttpsPort;
    params.losslessServerCert = losslessServerCert;
    params.losslessClientCert = losslessClientCert;
    params.losslessClientKey = losslessClientKey;
    params.losslessClientCursor = losslessClientCursor;

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "V-sync %s",
                enableVsync ? "enabled" : "disabled");

    if (params.losslessMode) {
        chosenDecoder = new LosslessVideoDecoder();
        if (chosenDecoder->initialize(&params)) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "LosslessVideoDecoder chosen (SDLL v1)");
            return true;
        }
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Unable to load LosslessVideoDecoder");
        delete chosenDecoder;
        chosenDecoder = nullptr;
        return false;
    }

#ifdef HAVE_SLVIDEO
    chosenDecoder = new SLVideoDecoder(testOnly);
    if (chosenDecoder->initialize(&params)) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "SLVideo video decoder chosen");
        return true;
    }
    else {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Unable to load SLVideo decoder");
        delete chosenDecoder;
        chosenDecoder = nullptr;
    }
#endif

#ifdef HAVE_FFMPEG
    chosenDecoder = new FFmpegVideoDecoder(testOnly);
    if (chosenDecoder->initialize(&params)) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "FFmpeg-based video decoder chosen");
        return true;
    }
    else {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Unable to load FFmpeg decoder");
        delete chosenDecoder;
        chosenDecoder = nullptr;
    }
#endif

#if !defined(HAVE_FFMPEG) && !defined(HAVE_SLVIDEO)
#error No video decoding libraries available!
#endif

    // If we reach this, we didn't initialize any decoders successfully
    return false;
}

int Session::drSetup(int videoFormat, int width, int height, int frameRate, void *, int)
{
    s_ActiveSession->m_ActiveVideoFormat = videoFormat;
    s_ActiveSession->m_ActiveVideoWidth = width;
    s_ActiveSession->m_ActiveVideoHeight = height;
    s_ActiveSession->m_ActiveVideoFrameRate = frameRate;
    LiSetPullVideoDecoderReady(false);

    // Defer decoder setup until we've started streaming so we
    // don't have to hide and show the SDL window (which seems to
    // cause pointer hiding to break on Windows).

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "Video stream is %dx%dx%d (format 0x%x)",
                width, height, frameRate, videoFormat);

    return 0;
}

int Session::drSubmitDecodeUnit(PDECODE_UNIT du)
{
    // Use a lock since we'll be yanking this decoder out
    // from underneath the session when we initiate destruction.
    // We need to destroy the decoder on the main thread to satisfy
    // some API constraints (like DXVA2). If we can't acquire it,
    // that means the decoder is about to be destroyed, so we can
    // safely return DR_OK and wait for the IDR frame request by
    // the decoder reinitialization code.

    if (SDL_TryLockMutex(s_ActiveSession->m_DecoderLock) == 0) {
        IVideoDecoder* decoder = s_ActiveSession->m_VideoDecoder;
        if (decoder != nullptr) {
            int ret = decoder->submitDecodeUnit(du);
            SDL_UnlockMutex(s_ActiveSession->m_DecoderLock);
            return ret;
        }
        else {
            SDL_UnlockMutex(s_ActiveSession->m_DecoderLock);
            return DR_OK;
        }
    }
    else {
        // Decoder is going away. Ignore anything coming in until
        // the lock is released.
        return DR_OK;
    }
}

void Session::getDecoderInfo(SDL_Window* window,
                             bool& isHardwareAccelerated, bool& isFullScreenOnly,
                             bool& isHdrSupported, QSize& maxResolution)
{
    IVideoDecoder* decoder;

    // Since AV1 support on the host side is in its infancy, let's not consider
    // _only_ a working AV1 decoder to be acceptable and still show the warning
    // dialog indicating lack of hardware decoding support.

    // Try an HEVC Main10 decoder first to see if we have HDR support
    if (chooseDecoder(StreamingPreferences::VDS_FORCE_HARDWARE,
                      StreamingPreferences::RS_PROBE_ONLY,
                      window, VIDEO_FORMAT_H265_MAIN10, 1920, 1080, 60,
                      false, false, true, decoder)) {
        isHardwareAccelerated = decoder->isHardwareAccelerated();
        isFullScreenOnly = decoder->isAlwaysFullScreen();
        isHdrSupported = decoder->isHdrSupported();
        maxResolution = decoder->getDecoderMaxResolution();
        delete decoder;

        return;
    }

    // Try an AV1 Main10 decoder next to see if we have HDR support
    if (chooseDecoder(StreamingPreferences::VDS_FORCE_HARDWARE,
                      StreamingPreferences::RS_PROBE_ONLY,
                      window, VIDEO_FORMAT_AV1_MAIN10, 1920, 1080, 60,
                      false, false, true, decoder)) {
        // If we've got a working AV1 Main 10-bit decoder, we'll enable the HDR checkbox
        // but we will still continue probing to get other attributes for HEVC or H.264
        // decoders. See the AV1 comment at the top of the function for more info.
        isHdrSupported = decoder->isHdrSupported();
        delete decoder;
    }
    else {
        // If we found no hardware decoders with HDR, check for a renderer
        // that supports HDR rendering with software decoded frames.
        if (chooseDecoder(StreamingPreferences::VDS_FORCE_SOFTWARE,
                          StreamingPreferences::RS_PROBE_ONLY,
                          window, VIDEO_FORMAT_H265_MAIN10, 1920, 1080, 60,
                          false, false, true, decoder) ||
            chooseDecoder(StreamingPreferences::VDS_FORCE_SOFTWARE,
                          StreamingPreferences::RS_PROBE_ONLY,
                          window, VIDEO_FORMAT_AV1_MAIN10, 1920, 1080, 60,
                          false, false, true, decoder)) {
            isHdrSupported = decoder->isHdrSupported();
            delete decoder;
        }
        else {
            // We weren't compiled with an HDR-capable renderer or we don't
            // have the required GPU driver support for any HDR renderers.
            isHdrSupported = false;
        }
    }

    // Try a regular hardware accelerated HEVC decoder now
    if (chooseDecoder(StreamingPreferences::VDS_FORCE_HARDWARE,
                      StreamingPreferences::RS_PROBE_ONLY,
                      window, VIDEO_FORMAT_H265, 1920, 1080, 60,
                      false, false, true, decoder)) {
        isHardwareAccelerated = decoder->isHardwareAccelerated();
        isFullScreenOnly = decoder->isAlwaysFullScreen();
        maxResolution = decoder->getDecoderMaxResolution();
        delete decoder;

        return;
    }


#if 0 // See AV1 comment at the top of this function
    if (chooseDecoder(StreamingPreferences::VDS_FORCE_HARDWARE,
                      StreamingPreferences::RS_PROBE_ONLY,
                      window, VIDEO_FORMAT_AV1_MAIN8, 1920, 1080, 60,
                      false, false, true, decoder)) {
        isHardwareAccelerated = decoder->isHardwareAccelerated();
        isFullScreenOnly = decoder->isAlwaysFullScreen();
        maxResolution = decoder->getDecoderMaxResolution();
        delete decoder;

        return;
    }
#endif

    // If we still didn't find a hardware decoder, try H.264 now.
    // This will fall back to software decoding, so it should always work.
    if (chooseDecoder(StreamingPreferences::VDS_AUTO,
                      StreamingPreferences::RS_PROBE_ONLY,
                      window, VIDEO_FORMAT_H264, 1920, 1080, 60,
                      false, false, true, decoder)) {
        isHardwareAccelerated = decoder->isHardwareAccelerated();
        isFullScreenOnly = decoder->isAlwaysFullScreen();
        maxResolution = decoder->getDecoderMaxResolution();
        delete decoder;

        return;
    }

    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "Failed to find ANY working H.264 or HEVC decoder!");
}

Session::DecoderAvailability
Session::getDecoderAvailability(SDL_Window* window,
                                StreamingPreferences::VideoDecoderSelection vds,
                                int videoFormat, int width, int height, int frameRate,
                                StreamingPreferences::RendererSelection renderer,
                                int packedYCoCgRMode,
                                int logicalWidth,
                                int logicalHeight)
{
    IVideoDecoder* decoder;

    if (!chooseDecoder(vds,
                       renderer,
                       window, videoFormat, width, height, frameRate,
                       false, false, true, decoder,
                       packedYCoCgRMode, logicalWidth, logicalHeight)) {
        return DecoderAvailability::None;
    }

    bool hw = decoder->isHardwareAccelerated();

    delete decoder;

    return hw ? DecoderAvailability::Hardware : DecoderAvailability::Software;
}

bool Session::populateDecoderProperties(SDL_Window* window)
{
    IVideoDecoder* decoder;

    const int probeW = m_UsePackedYCoCgRA1 ? m_Packed444Layout.encW : m_StreamConfig.width;
    const int probeH = m_UsePackedYCoCgRA1 ? m_Packed444Layout.encH : m_StreamConfig.height;

    // NB: We pass the real renderer selection rather than RS_PROBE_ONLY
    // here because this is operating on the real streaming window, and
    // instantiating Metal or AVSBDL renderers can interfere with MoltenVK's
    // attempt to change the window's colorspace, causing washed out colors.
    if (!chooseDecoder(m_VideoDecoderSelection,
                       m_RendererSelection,
                       window,
                       m_SupportedVideoFormats.first(),
                       probeW,
                       probeH,
                       m_StreamConfig.fps,
                       false, false, true, decoder,
                       m_UsePackedYCoCgRA1 ? 1 : 0,
                       m_StreamConfig.width,
                       m_StreamConfig.height,
                       m_AdaptiveRefinementActive,
                       {},
                       m_LosslessModeActive,
                       m_LosslessDecoderMode,
                       m_Preferences->losslessHashMode,
                       m_LosslessHostAddress,
                       m_LosslessHttpsPort,
                       m_LosslessServerCert,
                       m_LosslessClientCert,
                       m_LosslessClientKey,
                       m_Preferences->absoluteMouseMode)) {
        return false;
    }

    m_VideoCallbacks.capabilities = decoder->getDecoderCapabilities();
    if (m_VideoCallbacks.capabilities & CAPABILITY_PULL_RENDERER) {
        // It is an error to pass a push callback when in pull mode
        m_VideoCallbacks.submitDecodeUnit = nullptr;
    }
    else {
        m_VideoCallbacks.submitDecodeUnit = drSubmitDecodeUnit;
    }

    if (Utils::getEnvironmentVariableOverride("COLOR_SPACE_OVERRIDE", &m_StreamConfig.colorSpace)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Using colorspace override: %d",
                    m_StreamConfig.colorSpace);
    }
    else {
        m_StreamConfig.colorSpace = decoder->getDecoderColorspace();
    }

    if (Utils::getEnvironmentVariableOverride("COLOR_RANGE_OVERRIDE", &m_StreamConfig.colorRange)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Using color range override: %d",
                    m_StreamConfig.colorRange);
    }
    else {
        m_StreamConfig.colorRange = decoder->getDecoderColorRange();
    }

    if (decoder->isAlwaysFullScreen()) {
        m_IsFullScreen = true;
    }

    delete decoder;

    return true;
}

Session::Session(NvComputer* computer, NvApp& app, StreamingPreferences *preferences)
    : m_Preferences(preferences ? preferences : StreamingPreferences::get()),
      m_VideoDecoderSelection(m_Preferences->videoDecoderSelection),
      m_VideoCodecConfig(m_Preferences->videoCodecConfig),
      m_RendererSelection(m_Preferences->rendererSelection),
      m_LosslessDecoderMode(m_Preferences->losslessDecoderMode),
      m_EnableHdr(m_Preferences->enableHdr),
      m_EnableYUV444(m_Preferences->enableYUV444),
      m_IsFullScreen(m_Preferences->windowMode != StreamingPreferences::WM_WINDOWED || !WMUtils::isRunningDesktopEnvironment()),
      m_StreamConfig{},
      m_Computer(computer),
      m_App(app),
      m_Window(nullptr),
      m_VideoDecoder(nullptr),
      m_DecoderLock(SDL_CreateMutex()),
      m_AudioMuted(false),
      m_QtWindow(nullptr),
      m_UnexpectedTermination(true), // Failure prior to streaming is unexpected
      m_InputHandler(nullptr),
      m_MouseEmulationRefCount(0),
      m_FlushingWindowEventsRef(0),
      m_ShouldExit(false),
      m_ForceQuitHostApp(false),
      m_AsyncConnectionSuccess(false),
      m_PortTestResults(0),
      m_ActiveVideoFormat(0),
      m_ActiveVideoWidth(0),
      m_ActiveVideoHeight(0),
      m_ActiveVideoFrameRate(0),
      m_Packed444Decision{},
      m_Packed444Layout{},
      m_UsePackedYCoCgRA1(false),
      m_AdaptiveRefinementDecision{},
      m_AdaptiveRefinementActive(false),
      m_LosslessModeActive(false),
      m_LosslessHttpsPort(0),
      m_OpusDecoder(nullptr),
      m_AudioRenderer(nullptr),
      m_AudioSampleCount(0),
      m_DropAudioEndTime(0),
      m_Mic(nullptr),
      m_TransientOverlayHideAt(0)
{
}

Session::~Session()
{
    // NB: This may not get destroyed for a long time! Don't put any non-trivial cleanup here.
    // Use Session::exec() or DeferredSessionCleanupTask instead.
    clearStreamSecrets();

    SDL_DestroyMutex(m_DecoderLock);
}

void Session::clearStreamSecrets()
{
    OPENSSL_cleanse(m_StreamConfig.remoteInputAesKey, sizeof(m_StreamConfig.remoteInputAesKey));
    OPENSSL_cleanse(m_StreamConfig.remoteInputAesKey256, sizeof(m_StreamConfig.remoteInputAesKey256));
    m_StreamConfig.remoteInputAesKeyLength = 0;
    m_StreamConfig.requireCnsa2 = false;
    m_StreamConfig.enableGcmAad = false;
    m_StreamConfig.enableChannelKdf = false;
    OPENSSL_cleanse(m_StreamConfig.remoteInputAesIv, sizeof(m_StreamConfig.remoteInputAesIv));
}

QString Session::computerName() const
{
    if (m_Computer != nullptr) {
        QReadLocker lock(&m_Computer->lock);
        const QString trimmed = NvComputer::sanitizeHostName(m_Computer->name);
        if (!trimmed.isEmpty()) {
            return trimmed;
        }
        const QString addr = NvComputer::sanitizeHostName(m_Computer->activeAddress.address());
        if (!addr.isEmpty()) {
            return addr;
        }
    }
    return NvComputer::sanitizeHostName(qEnvironmentVariable("MOONLIGHT_COMPUTER_NAME"));
}

void Session::requestSdsFilePicker()
{
    if (m_SdsFilePicker.isOpen() || m_Sds == nullptr || !m_Sds->requestFilePicker()) {
        return;
    }

    if (m_InputHandler != nullptr) {
        m_InputHandler->releaseInputForModalDialog();
    }
    m_SdsFilePicker.open();
    emit sdsFilePickerRequested();
}

void Session::finishSdsFilePicker()
{
    m_SdsFilePicker.close();
}

void Session::sendFilesToHost(const QList<QUrl>& fileUrls)
{
    // Only files the user just picked in the dialog opened by the local key combo, once per
    // opening (Sds::FilePickerGate)
    if (m_Sds == nullptr) {
        return;
    }
    const QStringList paths = m_SdsFilePicker.takeSelection(fileUrls);
    if (!paths.isEmpty()) {
        m_Sds->sendFiles(paths);
    }
}

bool Session::initialize(QQuickWindow* qtWindow)
{
    struct InitPendingFocusGuard
    {
        bool armed = true;
        ~InitPendingFocusGuard()
        {
            if (armed) {
                Session::clearPendingFocus();
            }
        }
    } initPendingFocusGuard;

    m_QtWindow = qtWindow;

    QPoint envTargetOrigin;
    if (StreamWindowLaunch::parseTargetScreenOrigin(
            qgetenv(StreamWindowLaunch::kTargetScreenXEnv),
            qgetenv(StreamWindowLaunch::kTargetScreenYEnv),
            envTargetOrigin)) {
        m_InitialDisplayOrigin = envTargetOrigin;
        m_HasInitialDisplayOrigin = true;
    }
    else if (m_QtWindow != nullptr && m_QtWindow->screen() != nullptr) {
        m_InitialDisplayOrigin = m_QtWindow->screen()->geometry().topLeft();
        m_HasInitialDisplayOrigin = true;
    }

    auto normalizeEvenDim = [](int dim) -> int {
        const int clamped = std::max(2, dim);
        return clamped - (clamped % 2);
    };
    const int normalizedPrefWidth = normalizeEvenDim(m_Preferences->width);
    const int normalizedPrefHeight = normalizeEvenDim(m_Preferences->height);

#ifdef Q_OS_DARWIN
    if (qEnvironmentVariableIntValue("I_WANT_BUGGY_FULLSCREEN") == 0) {
        // If we have a notch and the user specified one of the two native display modes
        // (notched or notchless), override the fullscreen mode to ensure it works as expected.
        // - SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES=0 will place the video underneath the notch
        // - SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES=1 will place the video below the notch
        bool shouldUseFullScreenSpaces = m_Preferences->windowMode != StreamingPreferences::WM_FULLSCREEN;
        SDL_DisplayMode desktopMode;
        SDL_Rect safeArea;
        for (int displayIndex = 0; StreamUtils::getNativeDesktopMode(displayIndex, &desktopMode, &safeArea); displayIndex++) {
            // Check if this display has a notch (safeArea != desktopMode)
            if (desktopMode.h != safeArea.h || desktopMode.w != safeArea.w) {
                // Check if we're trying to stream at the full native resolution (including notch)
                if ((m_Preferences->width == desktopMode.w && m_Preferences->height == desktopMode.h) ||
                    (normalizedPrefWidth == normalizeEvenDim(desktopMode.w) &&
                     normalizedPrefHeight == normalizeEvenDim(desktopMode.h))) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "Overriding default fullscreen mode for native fullscreen resolution");
                    shouldUseFullScreenSpaces = false;
                    break;
                }
                else if ((m_Preferences->width == safeArea.w && m_Preferences->height == safeArea.h) ||
                         (normalizedPrefWidth == normalizeEvenDim(safeArea.w) &&
                          normalizedPrefHeight == normalizeEvenDim(safeArea.h))) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "Overriding default fullscreen mode for native safe area resolution");
                    shouldUseFullScreenSpaces = true;
                    break;
                }
            }
        }

        // Using modesetting on modern versions of macOS is extremely unreliable
        // and leads to hangs, deadlocks, and other nasty stuff. The only time
        // people seem to use it is to get the full screen on notched Macs,
        // which setting SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES=1 also accomplishes
        // with much less headache.
        //
        // https://github.com/moonlight-stream/moonlight-qt/issues/973
        // https://github.com/moonlight-stream/moonlight-qt/issues/999
        // https://github.com/moonlight-stream/moonlight-qt/issues/1211
        // https://github.com/moonlight-stream/moonlight-qt/issues/1218
        MacFullscreenHints::apply(shouldUseFullScreenSpaces);
    }
#endif

    if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "SDL_InitSubSystem(SDL_INIT_VIDEO) failed: %s",
                     SDL_GetError());
        return false;
    }

    // Stop text input. SDL enables it by default
    // when we initialize the video subsystem, but this
    // causes an IME popup when certain keys are held down
    // on macOS.
    SDL_StopTextInput();

    LiInitializeStreamConfiguration(&m_StreamConfig);
    m_StreamConfig.width = normalizedPrefWidth;
    m_StreamConfig.height = normalizedPrefHeight;

    int x, y, width, height;
    getWindowDimensions(x, y, width, height);

    // Create a hidden window to use for decoder initialization tests
    SDL_Window* testWindow = StreamUtils::createTestWindow();
    if (!testWindow) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Failed to create window for hardware decode test: %s",
                     SDL_GetError());
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        return false;
    }

    qInfo() << "Server GPU:" << m_Computer->gpuModel;
    qInfo() << "Server GFE version:" << m_Computer->gfeVersion;

    LiInitializeVideoCallbacks(&m_VideoCallbacks);
    m_VideoCallbacks.setup = drSetup;

    m_StreamConfig.fps = m_Preferences->fps;
    m_StreamConfig.bitrate = m_Preferences->bitrateKbps;
    m_StreamConfig.encryptionFlags = ENCFLG_ALL;

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Video bitrate: %d kbps",
                m_StreamConfig.bitrate);

    if (RAND_bytes(reinterpret_cast<unsigned char*>(m_StreamConfig.remoteInputAesKey256),
                   sizeof(m_StreamConfig.remoteInputAesKey256)) != 1 ||
        RAND_bytes(reinterpret_cast<unsigned char*>(m_StreamConfig.remoteInputAesIv), 4) != 1) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Failed to generate CSPRNG stream session keys");
        SDL_DestroyWindow(testWindow);
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        return false;
    }
    m_StreamConfig.remoteInputAesKeyLength = sizeof(m_StreamConfig.remoteInputAesKey256);
    m_StreamConfig.requireCnsa2 = true;
    m_StreamConfig.enableGcmAad = true;
    memcpy(m_StreamConfig.remoteInputAesKey, m_StreamConfig.remoteInputAesKey256, sizeof(m_StreamConfig.remoteInputAesKey));

    // secure-desktop-stream: request the microphone stream only when the user enabled it and
    // macOS access is not denied. moonlight-common-c sets it up only if the host offers it.
    m_StreamConfig.enableMicrophone = m_Preferences->micPassthrough &&
                                      (MicPermission::status() == MicPermission::Status::Authorized ||
                                       MicPermission::status() == MicPermission::Status::NotDetermined);

    switch (m_Preferences->audioConfig)
    {
    case StreamingPreferences::AC_STEREO:
        m_StreamConfig.audioConfiguration = AUDIO_CONFIGURATION_STEREO;
        break;
    case StreamingPreferences::AC_51_SURROUND:
        m_StreamConfig.audioConfiguration = AUDIO_CONFIGURATION_51_SURROUND;
        break;
    case StreamingPreferences::AC_71_SURROUND:
        m_StreamConfig.audioConfiguration = AUDIO_CONFIGURATION_71_SURROUND;
        break;
    }

    LiInitializeAudioCallbacks(&m_AudioCallbacks);
    m_AudioCallbacks.init = arInit;
    m_AudioCallbacks.cleanup = arCleanup;
    m_AudioCallbacks.decodeAndPlaySample = arDecodeAndPlaySample;
    m_AudioCallbacks.capabilities = getAudioRendererCapabilities(m_StreamConfig.audioConfiguration);

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Audio channel count: %d",
                CHANNEL_COUNT_FROM_AUDIO_CONFIGURATION(m_StreamConfig.audioConfiguration));
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Audio channel mask: %X",
                CHANNEL_MASK_FROM_AUDIO_CONFIGURATION(m_StreamConfig.audioConfiguration));

    // Evaluate adaptive dirty-tile refinement & hardware packed YCoCg-R P010 4:4:4 & SDLL v1 lossless eligibility
    m_UsePackedYCoCgRA1 = false;
    m_Packed444Layout = {};
    m_Packed444Decision = {};
    m_AdaptiveRefinementActive = false;
    m_AdaptiveRefinementDecision = {};
    m_RefinementInbox.reset();
    m_LosslessModeActive = false;
    m_LosslessHostAddress.clear();
    m_LosslessHttpsPort = 0;
    m_LosslessServerCert.clear();
    m_LosslessClientCert.clear();
    m_LosslessClientKey.clear();
    {
        bool isNvidiaServerSoftware = false;
        bool hasHostEncoder = false;
        int serverCodecModeSupport = 0;
        int swServerCodecModeSupport = 0;
        int maxLumaPixelsHEVC = 0;
        int sdsVersion = 0;
        bool sdsChannelKdf = false;
        QStringList sdsFeatures;
        QStringList sdsEncoders;
        int maxPackedWidth = 0;
        int maxPackedHeight = 0;
        QString gpuModel;
        QString certFingerprint;
        NvAddress initAddr;
        uint16_t initHttpsPort = 0;
        QSslCertificate initServerCert;
        {
            QReadLocker lock(&m_Computer->lock);
            isNvidiaServerSoftware = m_Computer->isNvidiaServerSoftware;
            hasHostEncoder = !isNvidiaServerSoftware && m_Computer->hasSdsFeature(QStringLiteral("host_encoder"));
            serverCodecModeSupport = m_Computer->serverCodecModeSupport;
            swServerCodecModeSupport = m_Computer->sdsSoftwareCodecModeSupport;
            maxLumaPixelsHEVC = m_Computer->maxLumaPixelsHEVC;
            sdsVersion = m_Computer->sdsVersion;
            sdsChannelKdf = m_Computer->sdsChannelKdf;
            sdsFeatures = m_Computer->sdsFeatures;
            sdsEncoders = m_Computer->sdsEncoders;
            maxPackedWidth = m_Computer->maxPackedWidth;
            maxPackedHeight = m_Computer->maxPackedHeight;
            gpuModel = m_Computer->gpuModel;
            certFingerprint = SdsLaunch::hostCertFingerprint(m_Computer->serverCert);
            initAddr = m_Computer->activeAddress;
            initHttpsPort = m_Computer->activeHttpsPort;
            initServerCert = m_Computer->serverCert;
        }

        m_StreamConfig.enableChannelKdf = sdsChannelKdf;

        m_VideoDecoderSelection = !certFingerprint.isEmpty()
                ? m_Preferences->videoDecoderForHost(certFingerprint)
                : m_Preferences->videoDecoderSelection;
        m_VideoCodecConfig = !certFingerprint.isEmpty()
                ? m_Preferences->videoCodecForHost(certFingerprint)
                : m_Preferences->videoCodecConfig;
        m_RendererSelection = !certFingerprint.isEmpty()
                ? m_Preferences->rendererForHost(certFingerprint)
                : m_Preferences->rendererSelection;
        m_LosslessDecoderMode = !certFingerprint.isEmpty()
                ? m_Preferences->losslessDecoderForHost(certFingerprint)
                : m_Preferences->losslessDecoderMode;
        m_EnableHdr = !certFingerprint.isEmpty()
                ? m_Preferences->hdrForHost(certFingerprint)
                : m_Preferences->enableHdr;
        m_EnableYUV444 = !certFingerprint.isEmpty()
                ? m_Preferences->yuv444ForHost(certFingerprint)
                : m_Preferences->enableYUV444;

        const bool wantLossless = !certFingerprint.isEmpty() ? m_Preferences->losslessModeForHost(certFingerprint) : m_Preferences->enableLosslessMode;
        const bool hostSupportsLossless = !isNvidiaServerSoftware && (sdsVersion > 0) && sdsFeatures.contains(QStringLiteral("lossless_video"));
        if (wantLossless && !hostSupportsLossless) {
            emitLaunchWarning(tr("Bit-exact lossless streaming is not supported by this host; using standard streaming."));
        }
        m_LosslessModeActive = wantLossless && hostSupportsLossless;
        if (m_LosslessModeActive) {
            m_StreamConfig.sdsLosslessVideo = true;
            m_LosslessHostAddress = initAddr.address();
            m_LosslessHttpsPort = initHttpsPort != 0 ? initHttpsPort : DEFAULT_HTTPS_PORT;
            m_LosslessServerCert = initServerCert;
            const QSslConfiguration idCfg = IdentityManager::get()->getSslConfig();
            m_LosslessClientCert = idCfg.localCertificate();
            m_LosslessClientKey = idCfg.privateKey();
        }

        const bool metalAvailable =
#ifdef Q_OS_DARWIN
            VTMetalRendererFactory::isMetalAvailable();
#else
            false;
#endif
        const bool packed444RendererAvailable =
#ifdef HAVE_FFMPEG
            FFmpegVideoDecoder::isPacked444RendererAvailable(testWindow);
#else
            metalAvailable;
#endif

        if (!m_LosslessModeActive && m_EnableHdr &&
            m_VideoCodecConfig == StreamingPreferences::VCC_FORCE_H264) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Overriding H.264 codec selection to Automatic for 10-bit HDR");
            m_VideoCodecConfig = StreamingPreferences::VCC_AUTO;
        }

#ifdef Q_OS_DARWIN
        const bool hostSupportsTileRefinement =
            (sdsVersion > 0) && sdsFeatures.contains(QStringLiteral("adaptive_tile_refinement"));
        const bool wantAdaptive = !m_LosslessModeActive &&
                                  !m_EnableHdr &&
                                  hostSupportsTileRefinement &&
                                  !certFingerprint.isEmpty() &&
                                  m_Preferences->adaptiveRefinementForHost(certFingerprint);
        if (wantAdaptive && metalAvailable &&
            (m_RendererSelection == StreamingPreferences::RS_VULKAN ||
             m_RendererSelection == StreamingPreferences::RS_AVSBDL)) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Overriding client renderer to Metal for Adaptive Lossless Text");
            m_RendererSelection = StreamingPreferences::RS_METAL;
        }

        if (!m_LosslessModeActive &&
            m_VideoDecoderSelection == StreamingPreferences::VDS_FORCE_SOFTWARE &&
            m_RendererSelection == StreamingPreferences::RS_AVSBDL) {
            if (!certFingerprint.isEmpty() &&
                m_Preferences->rendererOverrideState(certFingerprint) == static_cast<int>(StreamingPreferences::RS_AVSBDL) &&
                m_Preferences->videoDecoderOverrideState(certFingerprint) != static_cast<int>(StreamingPreferences::VDS_FORCE_SOFTWARE)) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Overriding software decoder selection to Automatic for AVSampleBufferDisplayLayer");
                m_VideoDecoderSelection = StreamingPreferences::VDS_AUTO;
            } else {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Overriding AVSampleBufferDisplayLayer renderer to Automatic for forced software decoding");
                m_RendererSelection = StreamingPreferences::RS_AUTO;
            }
        }
#endif

        AdaptiveRefinementInputs refInputs;
        refInputs.hostToggleEnabled = !m_LosslessModeActive && !certFingerprint.isEmpty() && m_Preferences->adaptiveRefinementForHost(certFingerprint);
        refInputs.hostSupportsTileRefinement = (sdsVersion > 0) && sdsFeatures.contains(QStringLiteral("adaptive_tile_refinement"));
        refInputs.enableHdr = !m_LosslessModeActive && m_EnableHdr;
        refInputs.enableYUV444 = !m_LosslessModeActive && m_EnableYUV444;
        refInputs.rendererSelection = m_RendererSelection;
#ifdef Q_OS_DARWIN
        refInputs.isMacOS = true;
#else
        refInputs.isMacOS = false;
#endif
        refInputs.isMetalAvailable = metalAvailable;

        m_AdaptiveRefinementDecision = resolveAdaptiveRefinementDecision(refInputs);
        m_AdaptiveRefinementActive = !m_LosslessModeActive && m_AdaptiveRefinementDecision.active;
        if (!m_LosslessModeActive && !m_AdaptiveRefinementDecision.statusNote.isEmpty() && refInputs.hostToggleEnabled) {
            emitLaunchWarning(m_AdaptiveRefinementDecision.statusNote);
        }
        if (m_AdaptiveRefinementActive) {
            m_RefinementInbox = std::make_shared<AdaptiveTileInbox>();
        }

        const auto hostEncoderConfig = SdsLaunch::effectiveHostEncoder(
            m_Preferences->hostEncoderForHost(certFingerprint), sdsEncoders);

        const int effectiveCodecModes = SdsLaunch::effectiveServerCodecModeSupport(
                    isNvidiaServerSoftware,
                    hasHostEncoder,
                    serverCodecModeSupport,
                    swServerCodecModeSupport,
                    hostEncoderConfig);

        Packed444Inputs packedInputs;
        packedInputs.enableYUV444 = !m_LosslessModeActive && m_EnableYUV444 && !m_AdaptiveRefinementActive;
        packedInputs.enableHdr = m_EnableHdr;
        packedInputs.videoCodecConfig = m_VideoCodecConfig;
        packedInputs.videoDecoderSelection = m_VideoDecoderSelection;
        packedInputs.rendererSelection = m_RendererSelection;
        packedInputs.hostEncoderConfig = hasHostEncoder ? hostEncoderConfig : StreamingPreferences::HEC_AUTO;
        packedInputs.hostEncoderIsSoftware =
                (hasHostEncoder && hostEncoderConfig == StreamingPreferences::HEC_SOFTWARE) ||
                gpuModel.contains(QStringLiteral("software"), Qt::CaseInsensitive);
        packedInputs.hostSupportsHwYCoCgR444 = (sdsVersion > 0) && sdsFeatures.contains(QStringLiteral("hw_ycocgr_444"));
        packedInputs.hostNativeYuv444Supported = (effectiveCodecModes & SCM_MASK_YUV444) != 0;
        packedInputs.maxPackedW = (maxPackedWidth > 0) ? maxPackedWidth : 8192;
        packedInputs.maxPackedH = (maxPackedHeight > 0) ? maxPackedHeight : 4352;
        packedInputs.logicalW = m_StreamConfig.width;
        packedInputs.logicalH = m_StreamConfig.height;
        packedInputs.clientPacked444RendererAvailable = packed444RendererAvailable;

        m_Packed444Decision = resolvePacked444Decision(packedInputs);
        if (!m_Packed444Decision.userWarning.isEmpty()) {
            emitLaunchWarning(m_Packed444Decision.userWarning);
        }

        if (m_Packed444Decision.usePackedYCoCgRA1) {
            m_Packed444Layout = computePackedYCoCgRA1Layout(m_StreamConfig.width,
                                                            m_StreamConfig.height,
                                                            packedInputs.maxPackedW,
                                                            packedInputs.maxPackedH);
            if (!(serverCodecModeSupport & SCM_HEVC_MAIN10) || maxLumaPixelsHEVC == 0) {
                m_Packed444Decision.usePackedYCoCgRA1 = false;
                m_Packed444Decision.forceHevcMain10 = false;
                m_Packed444Decision.keep444Bitrate = false;
                m_Packed444Decision.fallbackReason = QStringLiteral("host_no_hevc_main10");
                emitLaunchWarning(tr("Your host PC doesn't support 10-bit HEVC encoding required for hardware packed 4:4:4."));
            }
            else {
                auto packedDA = getDecoderAvailability(testWindow,
                                                       m_VideoDecoderSelection,
                                                       VIDEO_FORMAT_H265_MAIN10,
                                                       m_Packed444Layout.encW,
                                                       m_Packed444Layout.encH,
                                                       m_StreamConfig.fps,
                                                       m_RendererSelection,
                                                       1,
                                                       m_StreamConfig.width,
                                                       m_StreamConfig.height);
                if (packedDA == DecoderAvailability::None &&
                    m_VideoDecoderSelection != StreamingPreferences::VDS_FORCE_HARDWARE) {
                    m_Packed444Decision.usePackedYCoCgRA1 = false;
                    m_Packed444Decision.forceHevcMain10 = false;
                    m_Packed444Decision.keep444Bitrate = false;
                    m_Packed444Decision.fallbackReason = QStringLiteral("client_no_hevc_main10_packed444");
                    emitLaunchWarning(tr("This PC lacks 10-bit HEVC decoding required for hardware packed 4:4:4."));
                }
                else {
                    m_UsePackedYCoCgRA1 = true;
                    if (packedDA == DecoderAvailability::Software &&
                        m_VideoDecoderSelection == StreamingPreferences::VDS_AUTO) {
                        emitLaunchWarning(tr("Using software decoding for hardware packed 4:4:4 due to missing 10-bit HEVC GPU support. This may cause poor streaming performance."));
                    }
                }
            }
        }
    }

    if (m_LosslessModeActive) {
        m_SupportedVideoFormats.clear();
        m_SupportedVideoFormats.append(VIDEO_FORMAT_H264);
    }
    else if (m_UsePackedYCoCgRA1) {
        // Negotiate 10-bit HEVC 4:2:0 Main10 (without YUV444 mask) while keeping 4:4:4 bitrate
        m_SupportedVideoFormats.clear();
        m_SupportedVideoFormats.append(VIDEO_FORMAT_H265_MAIN10);
    }
    else {
        // Start with all codecs and profiles in priority order
        m_SupportedVideoFormats.append(VIDEO_FORMAT_AV1_HIGH10_444);
        m_SupportedVideoFormats.append(VIDEO_FORMAT_AV1_MAIN10);
        m_SupportedVideoFormats.append(VIDEO_FORMAT_H265_REXT10_444);
        m_SupportedVideoFormats.append(VIDEO_FORMAT_H265_MAIN10);
        m_SupportedVideoFormats.append(VIDEO_FORMAT_AV1_HIGH8_444);
        m_SupportedVideoFormats.append(VIDEO_FORMAT_AV1_MAIN8);
        m_SupportedVideoFormats.append(VIDEO_FORMAT_H265_REXT8_444);
        m_SupportedVideoFormats.append(VIDEO_FORMAT_H265);
        m_SupportedVideoFormats.append(VIDEO_FORMAT_H264_HIGH8_444);
        m_SupportedVideoFormats.append(VIDEO_FORMAT_H264);

        const bool wantNativeYuv444 = m_EnableYUV444 && !m_AdaptiveRefinementActive;

        switch (m_VideoCodecConfig)
        {
        case StreamingPreferences::VCC_AUTO:
        {
            // Codecs are checked in order of ascending decode complexity to ensure
            // the the deprioritized list prefers lighter codecs for software decoding

            // H.264 is already the lowest priority codec, so we don't need to do
            // any probing for deprioritization for it here.

            auto hevcDA = getDecoderAvailability(testWindow,
                                                 m_VideoDecoderSelection,
                                                 wantNativeYuv444 ?
                                                     (m_EnableHdr ? VIDEO_FORMAT_H265_REXT10_444 : VIDEO_FORMAT_H265_REXT8_444) :
                                                     (m_EnableHdr ? VIDEO_FORMAT_H265_MAIN10 : VIDEO_FORMAT_H265),
                                                 m_StreamConfig.width,
                                                 m_StreamConfig.height,
                                                 m_StreamConfig.fps);
            if (hevcDA == DecoderAvailability::None && m_EnableHdr) {
                // Remove all 10-bit HEVC profiles
                m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_H265 & VIDEO_FORMAT_MASK_10BIT);

                // Check if we have 10-bit AV1 support
                auto av1DA = getDecoderAvailability(testWindow,
                                                    m_VideoDecoderSelection,
                                                    wantNativeYuv444 ? VIDEO_FORMAT_AV1_HIGH10_444 : VIDEO_FORMAT_AV1_MAIN10,
                                                    m_StreamConfig.width,
                                                    m_StreamConfig.height,
                                                    m_StreamConfig.fps);
                if (av1DA == DecoderAvailability::None) {
                    // Remove all 10-bit AV1 profiles
                    m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_AV1 & VIDEO_FORMAT_MASK_10BIT);

                    // There are no available 10-bit profiles, so reprobe for 8-bit HEVC
                    // and we'll proceed as normal for an SDR streaming scenario.
                    SDL_assert(!(m_SupportedVideoFormats & VIDEO_FORMAT_MASK_10BIT));
                    hevcDA = getDecoderAvailability(testWindow,
                                                    m_VideoDecoderSelection,
                                                    wantNativeYuv444 ? VIDEO_FORMAT_H265_REXT8_444 : VIDEO_FORMAT_H265,
                                                    m_StreamConfig.width,
                                                    m_StreamConfig.height,
                                                    m_StreamConfig.fps);
                }
            }

            if (hevcDA != DecoderAvailability::Hardware) {
                // Deprioritize HEVC unless the user forced software decoding and enabled HDR.
                // We need HEVC in that case because we cannot support 10-bit content with H.264,
                // which would ordinarily be prioritized for software decoding performance.
                if (m_VideoDecoderSelection != StreamingPreferences::VDS_FORCE_SOFTWARE || !m_EnableHdr) {
                    m_SupportedVideoFormats.deprioritizeByMask(VIDEO_FORMAT_MASK_H265);
                }
            }

            // Deprioritize AV1 unless we can't hardware decode HEVC, and have HDR enabled
            // or we're on Windows or a non-x86 Linux/BSD.
            //
            // Normally, we'd assume hardware that can't decode HEVC definitely can't decode
            // AV1 either, and we wouldn't even bother probing for AV1 support. However, some
            // Windows business systems have HEVC support disabled in firmware from the factory,
            // yet they can still decode AV1 in hardware. To avoid falling back to H.264 on
            // these systems, we don't deprioritize AV1. This firmware-based HEVC licensing
            // behavior seems to be unique to Windows, and Linux on the same system is able
            // to decode HEVC in hardware normally using VAAPI.
            // https://www.reddit.com/r/GeForceNOW/comments/1omsckt/psa_be_wary_of_purchasing_dell_computers_with/
            //
            // Some embedded Linux platforms have incomplete V4L2 decoding support which can
            // lead to unusual cases where a system might support H.264 and AV1 but not HEVC,
            // even if the underlying hardware supports all three. RK3588 is an example of
            // such a SoC. To handle this situation, we will also probe for AV1 if we're on
            // a non-x86 non-macOS UNIX system.
            //
            // We want to keep AV1 at the top of the list for HDR with software decoding
            // because dav1d is higher performance than FFmpeg's HEVC software decoder.
            if (hevcDA == DecoderAvailability::Hardware
#if !defined(Q_OS_WIN32) && (!(defined(Q_OS_UNIX) && !defined(Q_OS_DARWIN)) || defined(Q_PROCESSOR_X86))
                || !m_EnableHdr
#endif
                ) {
                m_SupportedVideoFormats.deprioritizeByMask(VIDEO_FORMAT_MASK_AV1);
            }
            else if (!m_EnableHdr &&
                       getDecoderAvailability(testWindow,
                                              m_VideoDecoderSelection,
                                              wantNativeYuv444 ? VIDEO_FORMAT_AV1_HIGH8_444 : VIDEO_FORMAT_AV1_MAIN8,
                                              m_StreamConfig.width,
                                              m_StreamConfig.height,
                                              m_StreamConfig.fps) != DecoderAvailability::Hardware) {
                m_SupportedVideoFormats.deprioritizeByMask(VIDEO_FORMAT_MASK_AV1);
            }

#ifdef Q_OS_DARWIN
            {
                // Prior to GFE 3.11, GFE did not allow us to constrain
                // the number of reference frames, so we have to fixup the SPS
                // to allow decoding via VideoToolbox on macOS. Since we don't
                // have fixup code for HEVC, just avoid it if GFE is too old.
                QVector<int> gfeVersion = NvHTTP::parseQuad(m_Computer->gfeVersion);
                if (gfeVersion.value(0) < 3 ||
                    (gfeVersion.value(0) == 3 && gfeVersion.value(1) < 11)) {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "Disabling HEVC on macOS due to old GFE version");
                    m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_H265);
                }
            }
#endif
            break;
        }
        case StreamingPreferences::VCC_FORCE_H264:
            m_SupportedVideoFormats.removeByMask(~VIDEO_FORMAT_MASK_H264);
            break;
        case StreamingPreferences::VCC_FORCE_HEVC:
        case StreamingPreferences::VCC_FORCE_HEVC_HDR_DEPRECATED:
            m_SupportedVideoFormats.removeByMask(~VIDEO_FORMAT_MASK_H265);
            break;
        case StreamingPreferences::VCC_FORCE_AV1:
            // We'll try to fall back to HEVC first if AV1 fails. We'd rather not fall back
            // straight to H.264 if the user asked for AV1 and the host doesn't support it.
            m_SupportedVideoFormats.removeByMask(~(VIDEO_FORMAT_MASK_AV1 | VIDEO_FORMAT_MASK_H265));
            break;
        }

        // NB: Since deprioritization puts codecs in reverse order (at the bottom of the list),
        // we want to deprioritize for the most critical attributes last to ensure they are the
        // lowest priority codecs during server negotiation. Here we do that with YUV 4:4:4 and
        // HDR to ensure we never pick a codec profile that doesn't meet the user's requirement
        // if we can avoid it.

        // Mask off YUV 4:4:4 codecs if the option is not enabled or adaptive tile refinement handles crisp 4:2:0 text
        if (!wantNativeYuv444) {
            m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_YUV444);
        }
        else {
            // Deprioritize YUV 4:2:0 codecs if the user wants YUV 4:4:4
            //
            // NB: Since this happens first before deprioritizing HDR, we will
            // pick a YUV 4:4:4 profile instead of a 10-bit profile if they
            // aren't both available together for any codec.
            m_SupportedVideoFormats.deprioritizeByMask(~VIDEO_FORMAT_MASK_YUV444);
        }

        // Mask off 10-bit codecs if HDR is not enabled
        if (!m_EnableHdr) {
            m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_10BIT);
        }
        else {
            // Deprioritize 8-bit codecs if HDR is enabled
            m_SupportedVideoFormats.deprioritizeByMask(~VIDEO_FORMAT_MASK_10BIT);
        }
    }

    {
        QReadLocker lock(&m_Computer->lock);
        bool hasHostEncoder = !m_Computer->isNvidiaServerSoftware &&
                              m_Computer->hasSdsFeature(QStringLiteral("host_encoder"));
        const auto hostEncoderConfig = SdsLaunch::effectiveHostEncoder(
                    m_Preferences->hostEncoderForHost(
                        SdsLaunch::hostCertFingerprint(m_Computer->serverCert)),
                    m_Computer->sdsEncoders);
        int effectiveCodecModes = SdsLaunch::effectiveServerCodecModeSupport(
                    m_Computer->isNvidiaServerSoftware,
                    hasHostEncoder,
                    m_Computer->serverCodecModeSupport,
                    m_Computer->sdsSoftwareCodecModeSupport,
                    hostEncoderConfig);
        if (!m_UsePackedYCoCgRA1 &&
            !m_AdaptiveRefinementActive &&
            SdsLaunch::shouldPreferSoftwareH264Yuv444(
                    m_Computer->isNvidiaServerSoftware,
                    hasHostEncoder,
                    hostEncoderConfig,
                    m_VideoCodecConfig,
                    m_EnableYUV444,
                    effectiveCodecModes) &&
                m_SupportedVideoFormats.contains(VIDEO_FORMAT_H264_HIGH8_444)) {
            m_SupportedVideoFormats.removeAll(VIDEO_FORMAT_H264_HIGH8_444);
            m_SupportedVideoFormats.prepend(VIDEO_FORMAT_H264_HIGH8_444);
        }
    }

    switch (m_Preferences->windowMode)
    {
    default:
        // Normally we'd default to fullscreen desktop when starting in windowed
        // mode, but in the case of a slow GPU, we want to use real fullscreen
        // to allow the display to assist with the video scaling work.
        if (WMUtils::isGpuSlow()) {
            m_FullScreenFlag = SDL_WINDOW_FULLSCREEN;
            break;
        }
        // Fall-through
    case StreamingPreferences::WM_FULLSCREEN_DESKTOP:
        // Only use full-screen desktop mode if we're running a desktop environment
        if (WMUtils::isRunningDesktopEnvironment()) {
            m_FullScreenFlag = SDL_WINDOW_FULLSCREEN_DESKTOP;
            break;
        }
        // Fall-through
    case StreamingPreferences::WM_FULLSCREEN:
#ifdef Q_OS_DARWIN
        if (qEnvironmentVariableIntValue("I_WANT_BUGGY_FULLSCREEN") == 0) {
            // Don't use "real" fullscreen on macOS by default. See comments above.
            m_FullScreenFlag = SDL_WINDOW_FULLSCREEN_DESKTOP;
        }
        else {
            m_FullScreenFlag = SDL_WINDOW_FULLSCREEN;
        }
#else
        m_FullScreenFlag = SDL_WINDOW_FULLSCREEN;
#endif
        break;
    }

#if !SDL_VERSION_ATLEAST(2, 0, 11)
    // HACK: Using a full-screen window breaks mouse capture on the Pi's LXDE
    // GUI environment. Force the session to use windowed mode (which won't
    // really matter anyway because the MMAL renderer always draws full-screen).
    if (qgetenv("DESKTOP_SESSION") == "LXDE-pi") {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Forcing windowed mode on LXDE-Pi");
        m_FullScreenFlag = 0;
    }
#endif

    // Check for validation errors/warnings and emit
    // signals for them, if appropriate
    bool ret = validateLaunch(testWindow);

    if (ret) {
        // Video format is now locked in
        m_StreamConfig.supportedVideoFormats = m_SupportedVideoFormats.front();

        // Populate decoder-dependent properties.
        // Must be done after validateLaunch() since m_StreamConfig is finalized.
        ret = populateDecoderProperties(testWindow);
    }

    SDL_DestroyWindow(testWindow);

    if (!ret) {
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        return false;
    }

    initPendingFocusGuard.armed = false;
    return true;
}

void Session::emitLaunchWarning(QString text)
{
    if (m_Preferences->configurationWarnings) {
        // Queue this launch warning to be displayed after validation
        m_LaunchWarnings.append(text);
        emit launchWarningsChanged();
    }
}

bool Session::validateLaunch(SDL_Window* testWindow)
{
    bool isNvidiaServerSoftware = false;
    bool isSupportedServerVersion = false;
    bool hasHostEncoder = false;
    int rawServerCodecModeSupport = 0;
    int swServerCodecModeSupport = 0;
    int maxLumaPixelsHEVC = 0;
    QString computerName;
    QString gfeVersion;
    QString certFingerprint;
    QStringList sdsEncoders;
    {
        QReadLocker lock(&m_Computer->lock);
        isNvidiaServerSoftware = m_Computer->isNvidiaServerSoftware;
        isSupportedServerVersion = m_Computer->isSupportedServerVersion;
        hasHostEncoder = !isNvidiaServerSoftware && m_Computer->hasSdsFeature(QStringLiteral("host_encoder"));
        rawServerCodecModeSupport = m_Computer->serverCodecModeSupport;
        swServerCodecModeSupport = m_Computer->sdsSoftwareCodecModeSupport;
        maxLumaPixelsHEVC = m_Computer->maxLumaPixelsHEVC;
        computerName = m_Computer->name;
        gfeVersion = m_Computer->gfeVersion;
        certFingerprint = SdsLaunch::hostCertFingerprint(m_Computer->serverCert);
        sdsEncoders = m_Computer->sdsEncoders;
    }

    const auto hostEncoderConfig = SdsLaunch::effectiveHostEncoder(
        m_Preferences->hostEncoderForHost(certFingerprint), sdsEncoders);
    const int effectiveCodecModeSupport = SdsLaunch::effectiveServerCodecModeSupport(
                isNvidiaServerSoftware,
                hasHostEncoder,
                rawServerCodecModeSupport,
                swServerCodecModeSupport,
                hostEncoderConfig);
    const bool hostHevcSupported = SdsLaunch::isHostHevcSupported(
                isNvidiaServerSoftware,
                hasHostEncoder,
                maxLumaPixelsHEVC,
                effectiveCodecModeSupport,
                hostEncoderConfig);

    if (!isSupportedServerVersion) {
        emit displayLaunchError(tr("The version of GeForce Experience on %1 is not supported by this build of Moonlight. You must update Moonlight to stream from %1.").arg(computerName));
        return false;
    }

    if (m_Preferences->absoluteMouseMode && !m_App.isAppCollectorGame) {
        emitLaunchWarning(tr("Your selection to enable remote desktop mouse mode may cause problems in games."));
    }

    if (!m_LosslessModeActive && m_VideoDecoderSelection == StreamingPreferences::VDS_FORCE_SOFTWARE) {
        emitLaunchWarning(tr("Your settings selection to force software decoding may cause poor streaming performance."));
    }

    if (!m_LosslessModeActive && (m_SupportedVideoFormats & VIDEO_FORMAT_MASK_AV1)) {
        if (m_SupportedVideoFormats.maskByServerCodecModes(effectiveCodecModeSupport & SCM_MASK_AV1) == 0) {
            if (m_VideoCodecConfig == StreamingPreferences::VCC_FORCE_AV1) {
                emitLaunchWarning(tr("Your host software or GPU doesn't support encoding AV1."));
            }

            // Moonlight-common-c will handle this case already, but we want
            // to set this explicitly here so we can do our hardware acceleration
            // check below.
            m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_AV1);
        }
        else {
            if (!m_EnableHdr && // HDR is checked below
                 m_VideoDecoderSelection == StreamingPreferences::VDS_AUTO && // Force hardware decoding checked below
                 m_VideoCodecConfig != StreamingPreferences::VCC_AUTO && // Auto VCC is already checked in initialize()
                 getDecoderAvailability(testWindow,
                                        m_VideoDecoderSelection,
                                        VIDEO_FORMAT_AV1_MAIN8,
                                        m_StreamConfig.width,
                                        m_StreamConfig.height,
                                        m_StreamConfig.fps) != DecoderAvailability::Hardware) {
                emitLaunchWarning(tr("Using software decoding due to your selection to force AV1 without GPU support. This may cause poor streaming performance."));
            }

            if (m_VideoCodecConfig == StreamingPreferences::VCC_FORCE_AV1) {
                m_SupportedVideoFormats.removeByMask(~VIDEO_FORMAT_MASK_AV1);
            }
        }
    }

    if (!m_LosslessModeActive && (m_SupportedVideoFormats & VIDEO_FORMAT_MASK_H265)) {
        if (!hostHevcSupported) {
            if (m_VideoCodecConfig == StreamingPreferences::VCC_FORCE_HEVC) {
                emitLaunchWarning(tr("Your host PC doesn't support encoding HEVC."));
            }

            // Moonlight-common-c will handle this case already, but we want
            // to set this explicitly here so we can do our hardware acceleration
            // check below.
            m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_H265);
        }
        else {
            if (!m_EnableHdr && // HDR is checked below
                 !m_UsePackedYCoCgRA1 && // Packed 4:4:4 already probed Main10 above
                 m_VideoDecoderSelection == StreamingPreferences::VDS_AUTO && // Force hardware decoding checked below
                 m_VideoCodecConfig != StreamingPreferences::VCC_AUTO && // Auto VCC is already checked in initialize()
                 getDecoderAvailability(testWindow,
                                        m_VideoDecoderSelection,
                                        VIDEO_FORMAT_H265,
                                        m_StreamConfig.width,
                                        m_StreamConfig.height,
                                        m_StreamConfig.fps) != DecoderAvailability::Hardware) {
                emitLaunchWarning(tr("Using software decoding due to your selection to force HEVC without GPU support. This may cause poor streaming performance."));
            }

            if (m_VideoCodecConfig == StreamingPreferences::VCC_FORCE_HEVC) {
                m_SupportedVideoFormats.removeByMask(~VIDEO_FORMAT_MASK_H265);
            }
        }
    }

    if (!m_LosslessModeActive &&
            !(m_SupportedVideoFormats & ~VIDEO_FORMAT_MASK_H264) &&
            m_VideoDecoderSelection == StreamingPreferences::VDS_AUTO &&
            getDecoderAvailability(testWindow,
                                   m_VideoDecoderSelection,
                                   VIDEO_FORMAT_H264,
                                   m_StreamConfig.width,
                                   m_StreamConfig.height,
                                   m_StreamConfig.fps) != DecoderAvailability::Hardware) {

        if (m_VideoCodecConfig == StreamingPreferences::VCC_FORCE_H264) {
            emitLaunchWarning(tr("Using software decoding due to your selection to force H.264 without GPU support. This may cause poor streaming performance."));
        }
        else {
            if (!hostHevcSupported &&
                    getDecoderAvailability(testWindow,
                                           m_VideoDecoderSelection,
                                           VIDEO_FORMAT_H265,
                                           m_StreamConfig.width,
                                           m_StreamConfig.height,
                                           m_StreamConfig.fps) == DecoderAvailability::Hardware) {
                emitLaunchWarning(tr("Your host PC and client PC don't support the same video codecs. This may cause poor streaming performance."));
            }
            else {
                emitLaunchWarning(tr("Your client GPU doesn't support H.264 decoding. This may cause poor streaming performance."));
            }
        }
    }

    if (!m_LosslessModeActive && m_EnableHdr) {
        if (m_VideoCodecConfig == StreamingPreferences::VCC_FORCE_H264) {
            emitLaunchWarning(tr("HDR is not supported using the H.264 codec."));
            m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_10BIT);
        }
        else if (!(m_SupportedVideoFormats & VIDEO_FORMAT_MASK_10BIT)) {
            emitLaunchWarning(tr("This PC's GPU doesn't support 10-bit HEVC or AV1 decoding for HDR streaming."));
        }
        // Check that the server GPU supports HDR
        else if (m_SupportedVideoFormats.maskByServerCodecModes(effectiveCodecModeSupport & SCM_MASK_10BIT) == 0) {
            emitLaunchWarning(tr("Your host PC doesn't support HDR streaming."));
            m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_10BIT);
        }
        else if (m_VideoCodecConfig != StreamingPreferences::VCC_AUTO) { // Auto was already checked during init
            bool displayedHdrSoftwareDecodeWarning = false;

            // Check that the available HDR-capable codecs on the client and server are compatible
            if (m_SupportedVideoFormats.maskByServerCodecModes(effectiveCodecModeSupport & SCM_AV1_MAIN10)) {
                auto da = getDecoderAvailability(testWindow,
                                                 m_VideoDecoderSelection,
                                                 VIDEO_FORMAT_AV1_MAIN10,
                                                 m_StreamConfig.width,
                                                 m_StreamConfig.height,
                                                 m_StreamConfig.fps);
                if (da == DecoderAvailability::None) {
                    emitLaunchWarning(tr("This PC's GPU doesn't support AV1 Main10 decoding for HDR streaming."));
                    m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_AV1_MAIN10);
                }
                else if (da == DecoderAvailability::Software &&
                           m_VideoDecoderSelection != StreamingPreferences::VDS_FORCE_SOFTWARE &&
                           !displayedHdrSoftwareDecodeWarning) {
                    emitLaunchWarning(tr("Using software decoding due to your selection to force HDR without GPU support. This may cause poor streaming performance."));
                    displayedHdrSoftwareDecodeWarning = true;
                }
            }
            if (m_SupportedVideoFormats.maskByServerCodecModes(effectiveCodecModeSupport & SCM_HEVC_MAIN10)) {
                auto da = getDecoderAvailability(testWindow,
                                                 m_VideoDecoderSelection,
                                                 VIDEO_FORMAT_H265_MAIN10,
                                                 m_StreamConfig.width,
                                                 m_StreamConfig.height,
                                                 m_StreamConfig.fps);
                if (da == DecoderAvailability::None) {
                    emitLaunchWarning(tr("This PC's GPU doesn't support HEVC Main10 decoding for HDR streaming."));
                    m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_H265_MAIN10);
                }
                else if (da == DecoderAvailability::Software &&
                         m_VideoDecoderSelection != StreamingPreferences::VDS_FORCE_SOFTWARE &&
                         !displayedHdrSoftwareDecodeWarning) {
                    emitLaunchWarning(tr("Using software decoding due to your selection to force HDR without GPU support. This may cause poor streaming performance."));
                    displayedHdrSoftwareDecodeWarning = true;
                }
            }
        }

        // Check for compatibility between server and client codecs
        if ((m_SupportedVideoFormats & VIDEO_FORMAT_MASK_10BIT) && // Ignore this check if we already failed one above
            !(m_SupportedVideoFormats.maskByServerCodecModes(effectiveCodecModeSupport) & VIDEO_FORMAT_MASK_10BIT)) {
            emitLaunchWarning(tr("Your host PC and client PC don't support the same HDR video codecs."));
            m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_10BIT);
        }
    }

    if (!m_LosslessModeActive && m_EnableYUV444 && !m_UsePackedYCoCgRA1 && !m_AdaptiveRefinementActive) {
        if (!(effectiveCodecModeSupport & SCM_MASK_YUV444)) {
            if (m_Packed444Decision.userWarning.isEmpty()) {
                emitLaunchWarning(tr("Your host PC doesn't support YUV 4:4:4 streaming."));
            }
            m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_YUV444);
        }
        else {
            m_SupportedVideoFormats.removeByMask(~m_SupportedVideoFormats.maskByServerCodecModes(effectiveCodecModeSupport));

            if (!m_SupportedVideoFormats.isEmpty() &&
                !(m_SupportedVideoFormats.front() & VIDEO_FORMAT_MASK_YUV444)) {
                emitLaunchWarning(tr("Your host PC doesn't support YUV 4:4:4 streaming for selected video codec."));
            }
            else if (m_VideoDecoderSelection != StreamingPreferences::VDS_FORCE_SOFTWARE) {
                while (!m_SupportedVideoFormats.isEmpty() &&
                       (m_SupportedVideoFormats.front() & VIDEO_FORMAT_MASK_YUV444) &&
                       getDecoderAvailability(testWindow,
                                              m_VideoDecoderSelection,
                                              m_SupportedVideoFormats.front(),
                                              m_StreamConfig.width,
                                              m_StreamConfig.height,
                                              m_StreamConfig.fps) != DecoderAvailability::Hardware) {
                    if (m_VideoDecoderSelection == StreamingPreferences::VDS_FORCE_HARDWARE) {
                        m_SupportedVideoFormats.removeFirst();
                    }
                    else {
                        emitLaunchWarning(tr("Using software decoding due to your selection to force YUV 4:4:4 without GPU support. This may cause poor streaming performance."));
                        break;
                    }
                }
                if (!m_SupportedVideoFormats.isEmpty() &&
                    !(m_SupportedVideoFormats.front() & VIDEO_FORMAT_MASK_YUV444)) {
                    emitLaunchWarning(tr("This PC's GPU doesn't support YUV 4:4:4 decoding for selected video codec."));
                }
            }
        }
    }

    if (m_StreamConfig.width >= 3840) {
        // Only allow 4K on GFE 3.x+
        if (gfeVersion.isEmpty() || gfeVersion.startsWith("2.")) {
            emitLaunchWarning(tr("GeForce Experience 3.0 or higher is required for 4K streaming."));

            m_StreamConfig.width = 1920;
            m_StreamConfig.height = 1080;
        }
    }

    // Test if audio works at the specified audio configuration
    bool audioTestPassed = testAudio(m_StreamConfig.audioConfiguration);

    // Gracefully degrade to stereo if surround sound doesn't work
    if (!audioTestPassed && CHANNEL_COUNT_FROM_AUDIO_CONFIGURATION(m_StreamConfig.audioConfiguration) > 2) {
        audioTestPassed = testAudio(AUDIO_CONFIGURATION_STEREO);
        if (audioTestPassed) {
            m_StreamConfig.audioConfiguration = AUDIO_CONFIGURATION_STEREO;
            emitLaunchWarning(tr("Your selected surround sound setting is not supported by the current audio device."));
        }
    }

    // If nothing worked, warn the user that audio will not work
    if (!audioTestPassed) {
        emitLaunchWarning(tr("Failed to open audio device. Audio will be unavailable during this session."));
    }

    // Check for unmapped gamepads
    if (!SdlInputHandler::getUnmappedGamepads().isEmpty()) {
        emitLaunchWarning(tr("An attached gamepad has no mapping and won't be usable. Visit the Moonlight help to resolve this."));
    }

    // If we removed all codecs with the checks above, use H.264 as the codec of last resort.
    if (m_SupportedVideoFormats.empty()) {
        m_SupportedVideoFormats.append(VIDEO_FORMAT_H264);
    }

    // NVENC will fail to initialize when any dimension exceeds 4096 using:
    // - H.264 on all versions of NVENC
    // - HEVC prior to Pascal
    //
    // However, if we aren't using Nvidia hosting software, don't assume anything about
    // encoding capabilities by using HEVC Main 10 support. It will likely be wrong.
    if ((m_StreamConfig.width > 4096 || m_StreamConfig.height > 4096) && isNvidiaServerSoftware) {
        // Pascal added support for 8K HEVC encoding support. Maxwell 2 could encode HEVC but only up to 4K.
        // We can't directly identify Pascal, but we can look for HEVC Main10 which was added in the same generation.
        if (!hostHevcSupported || !(effectiveCodecModeSupport & SCM_HEVC_MAIN10)) {
            emit displayLaunchError(tr("Your host PC's GPU doesn't support streaming video resolutions over 4K."));
            return false;
        }
        else if ((m_SupportedVideoFormats & ~VIDEO_FORMAT_MASK_H264) == 0) {
            emit displayLaunchError(tr("Video resolutions over 4K are not supported by the H.264 codec."));
            return false;
        }
    }

    if (!m_LosslessModeActive &&
            m_VideoDecoderSelection == StreamingPreferences::VDS_FORCE_HARDWARE &&
            (!(m_SupportedVideoFormats & VIDEO_FORMAT_MASK_10BIT) || m_UsePackedYCoCgRA1) && // HDR was already checked for hardware decode support above
            getDecoderAvailability(testWindow,
                                   m_VideoDecoderSelection,
                                   m_SupportedVideoFormats.front(),
                                   m_UsePackedYCoCgRA1 ? m_Packed444Layout.encW : m_StreamConfig.width,
                                   m_UsePackedYCoCgRA1 ? m_Packed444Layout.encH : m_StreamConfig.height,
                                   m_StreamConfig.fps,
                                   m_UsePackedYCoCgRA1 ? m_RendererSelection : StreamingPreferences::RS_PROBE_ONLY,
                                   m_UsePackedYCoCgRA1 ? 1 : 0,
                                   m_StreamConfig.width,
                                   m_StreamConfig.height) != DecoderAvailability::Hardware) {
        if (m_VideoCodecConfig == StreamingPreferences::VCC_AUTO) {
            emit displayLaunchError(tr("Your selection to force hardware decoding cannot be satisfied due to missing hardware decoding support on this PC's GPU."));
        }
        else {
            emit displayLaunchError(tr("Your codec selection and force hardware decoding setting are not compatible. This PC's GPU lacks support for decoding your chosen codec."));
        }

        // Fail the launch, because we won't manage to get a decoder for the actual stream
        return false;
    }

    return true;
}


class DeferredSessionCleanupTask : public QRunnable
{
public:
    DeferredSessionCleanupTask(Session* session) :
        m_Session(session) {}

private:
    virtual ~DeferredSessionCleanupTask() override
    {
        // Allow another session to start now that we're cleaned up
        Session::s_ActiveSession = nullptr;
        Session::s_ActiveSessionSemaphore.release();

        // Notify that the session is ready to be cleaned up
        emit m_Session->readyForDeletion();
    }

    void run() override
    {
        QString certFingerprint;
        {
            QReadLocker lock(&m_Session->m_Computer->lock);
            certFingerprint = SdsLaunch::hostCertFingerprint(m_Session->m_Computer->serverCert);
        }

        // Only quit the running app if our session terminated gracefully
        bool shouldQuit =
                !m_Session->m_UnexpectedTermination &&
                (m_Session->m_ForceQuitHostApp ||
                 m_Session->m_Preferences->quitAppAfterForHost(certFingerprint));

        // Notify the UI
        if (shouldQuit) {
            emit m_Session->quitStarting();
        }
        else {
            emit m_Session->sessionFinished(m_Session->m_PortTestResults);
        }

        // The video decoder must already be destroyed, since it could
        // try to interact with APIs that can only be called between
        // LiStartConnection() and LiStopConnection().
        SDL_assert(m_Session->m_VideoDecoder == nullptr);

        // Finish cleanup of the connection state
        LiStopConnection();
        m_Session->clearStreamSecrets();

        // Perform a best-effort app quit
        if (shouldQuit) {
            NvHTTP http(m_Session->m_Computer);

            // Logging is already done inside NvHTTP
            try {
                http.quitApp();
            } catch (const GfeHttpResponseException&) {
            } catch (const QtNetworkReplyException&) {
            }

            // Session is finished now
            emit m_Session->sessionFinished(m_Session->m_PortTestResults);
        }

        // Exit the entire program if requested
        if (m_Session->m_ShouldExit) {
            if (QCoreApplication* app = QCoreApplication::instance()) {
                QMetaObject::invokeMethod(app, []() {
                    QCoreApplication::quit();
                }, Qt::QueuedConnection);
            }
        }
    }

    Session* m_Session;
};

void Session::getWindowDimensions(int& x, int& y,
                                  int& width, int& height)
{
    int streamConfigW = 0;
    int streamConfigH = 0;
    {
        QMutexLocker lk(&m_StreamSizeMutex);
        streamConfigW = m_StreamConfig.width;
        streamConfigH = m_StreamConfig.height;
    }

    getWindowDimensions(streamConfigW, streamConfigH, false, x, y, width, height);
}

void Session::getWindowDimensions(int desiredWidth, int desiredHeight, bool onlyPixelPerfect,
                                  int& x, int& y,
                                  int& width, int& height)
{
    int displayIndex = 0;

    if (m_Window != nullptr) {
        displayIndex = SDL_GetWindowDisplayIndex(m_Window);
        SDL_assert(displayIndex >= 0);
    }
    // Create our window on the same display that Qt's UI
    // was being displayed on.
    else {
        Q_ASSERT(m_QtWindow != nullptr || m_HasInitialDisplayOrigin);
        if (m_QtWindow != nullptr && m_QtWindow->isVisible() && m_QtWindow->screen() != nullptr) {
            m_InitialDisplayOrigin = m_QtWindow->screen()->geometry().topLeft();
            m_HasInitialDisplayOrigin = true;
        }

        bool hasTargetOrigin = m_HasInitialDisplayOrigin;
        QPoint targetOrigin = m_InitialDisplayOrigin;
        if (!hasTargetOrigin && m_QtWindow != nullptr && m_QtWindow->screen() != nullptr) {
            targetOrigin = m_QtWindow->screen()->geometry().topLeft();
            hasTargetOrigin = true;
        }

        if (hasTargetOrigin) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Target UI screen is at (%d,%d)",
                        targetOrigin.x(), targetOrigin.y());
            const int numDisplays = SDL_GetNumVideoDisplays();
            QVector<QRect> sdlDisplays;
            sdlDisplays.reserve(qMax(0, numDisplays));
            for (int i = 0; i < numDisplays; i++) {
                SDL_Rect displayBounds;
                if (SDL_GetDisplayBounds(i, &displayBounds) == 0) {
                    sdlDisplays.append(QRect(displayBounds.x, displayBounds.y,
                                             displayBounds.w, displayBounds.h));
                }
                else {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "SDL_GetDisplayBounds(%d) failed: %s",
                                i, SDL_GetError());
                    sdlDisplays.append(QRect());
                }
            }
            if (!sdlDisplays.isEmpty()) {
                displayIndex = StreamWindowLaunch::matchDisplayOrigin(targetOrigin, sdlDisplays, 0);
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "SDL found matching display %d",
                            displayIndex);
            }
        }
        else if (m_QtWindow == nullptr || m_QtWindow->screen() == nullptr) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Qt window is not associated with a QScreen!");
        }
    }

    // Get the usable display bounds
    SDL_Rect usableBounds;
    if (SDL_GetDisplayUsableBounds(displayIndex, &usableBounds) != 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "SDL_GetDisplayUsableBounds() failed: %s",
                     SDL_GetError());
        SDL_zero(usableBounds);
    }

    QString videoDriver(SDL_GetCurrentVideoDriver());
    if (videoDriver != "cocoa" && videoDriver != "wayland") {
        // The window size is in physical pixels, so we must adjust for DPI scaling ourselves
        float ddpi;
        if (SDL_GetDisplayDPI(displayIndex, &ddpi, nullptr, nullptr) == 0) {
            // Don't allow scaling below 50% to avoid bogus DPI EDID data
            float scale = SDL_max(ddpi, 48.0f) / 96.0f;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "DPI scaling factor: %.02f", scale);

            desiredWidth = (int)SDL_roundf(desiredWidth * scale) & ~0x1;    // even width
            desiredHeight = (int)SDL_roundf(desiredHeight * scale) & ~0x1;  // even height
        }
    }

    // Use the usable display bounds if they are valid
    if (usableBounds.w != 0 &&
            WMUtils::hasDisplayUsableBounds() &&
            desiredWidth <= ((int)(usableBounds.w * 0.95f)) &&
            desiredHeight <= ((int)(usableBounds.h * 0.95f))) {
        // We fit pixel-perfect in the usable area, so don't scale at all
        width = desiredWidth;
        height = desiredHeight;
    }
    else if (!onlyPixelPerfect && (usableBounds.w != 0 || SDL_GetDisplayBounds(displayIndex, &usableBounds) == 0)) {
        // Otherwise, use 80% of usable bounds and preserve aspect ratio
        SDL_Rect src, dst;
        src.x = src.y = dst.x = dst.y = 0;
        src.w = desiredWidth;
        src.h = desiredHeight;

        dst.w = ((int)(usableBounds.w * 0.80f)) & ~0x1;  // even width
        dst.h = ((int)(usableBounds.h * 0.80f)) & ~0x1;  // even height

        StreamUtils::scaleSourceToDestinationSurface(&src, &dst);

        // Only scale the size down, never up
        if (desiredWidth >= dst.w || desiredHeight >= dst.h) {
            width = dst.w;
            height = dst.h;
        }
        else {
            width = desiredWidth;
            height = desiredHeight;
        }
    }
    else {
        // Oh well, hope for the best
        width = desiredWidth;
        height = desiredHeight;
    }

    x = y = SDL_WINDOWPOS_CENTERED_DISPLAY(displayIndex);
}

void Session::updateOptimalWindowDisplayMode()
{
    SDL_DisplayMode desktopMode, bestMode, mode;
    int displayIndex = SDL_GetWindowDisplayIndex(m_Window);

    // Try the current display mode first. On macOS, this will be the normal
    // scaled desktop resolution setting.
    if (SDL_GetDesktopDisplayMode(displayIndex, &desktopMode) == 0) {
        // If this doesn't fit the selected resolution, use the native
        // resolution of the panel (unscaled).
        if (desktopMode.w < m_ActiveVideoWidth || desktopMode.h < m_ActiveVideoHeight) {
            SDL_Rect safeArea;
            if (!StreamUtils::getNativeDesktopMode(displayIndex, &desktopMode, &safeArea)) {
                return;
            }
        }
    }
    else {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "SDL_GetDesktopDisplayMode() failed: %s",
                    SDL_GetError());
        return;
    }

    // On devices with slow GPUs, we will try to match the display mode
    // to the video stream to offload the scaling work to the display.
    //
    // We also try to match the video resolution if we're using KMSDRM,
    // because scaling on the display is generally higher quality than
    // scaling performed by drmModeSetPlane().
    bool matchVideo;
    if (!Utils::getEnvironmentVariableOverride("MATCH_DISPLAY_MODE_TO_VIDEO", &matchVideo)) {
        matchVideo = WMUtils::isGpuSlow() || QString(SDL_GetCurrentVideoDriver()) == "KMSDRM";
    }

    bestMode = desktopMode;
    bestMode.refresh_rate = 0;
    if (!matchVideo) {
        // Start with the native desktop resolution and try to find
        // the highest refresh rate that our stream FPS evenly divides.
        int numDisplayModes = SDL_GetNumDisplayModes(displayIndex);
        for (int i = 0; i < numDisplayModes; i++) {
            if (SDL_GetDisplayMode(displayIndex, i, &mode) == 0) {
                if (mode.w == desktopMode.w && mode.h == desktopMode.h &&
                    mode.refresh_rate % m_StreamConfig.fps == 0) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "Found display mode with desktop resolution: %dx%dx%d",
                                mode.w, mode.h, mode.refresh_rate);
                    if (mode.refresh_rate > bestMode.refresh_rate) {
                        bestMode = mode;
                    }
                }
            }
        }
    }

    // If we didn't find a mode that matched the current resolution and
    // had a high enough refresh rate, start looking for lower resolution
    // modes that can meet the required refresh rate and minimum video
    // resolution. We will also try to pick a display mode that matches
    // aspect ratio closest to the video stream.
    if (bestMode.refresh_rate == 0) {
        float bestModeAspectRatio = 0;
        float videoAspectRatio = (float)m_ActiveVideoWidth / (float)m_ActiveVideoHeight;
        int numDisplayModes = SDL_GetNumDisplayModes(displayIndex);
        for (int i = 0; i < numDisplayModes; i++) {
            if (SDL_GetDisplayMode(displayIndex, i, &mode) == 0) {
                float modeAspectRatio = (float)mode.w / (float)mode.h;
                if (mode.w >= m_ActiveVideoWidth && mode.h >= m_ActiveVideoHeight &&
                        mode.refresh_rate % m_StreamConfig.fps == 0) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "Found display mode with video resolution: %dx%dx%d",
                                mode.w, mode.h, mode.refresh_rate);
                    if (mode.refresh_rate >= bestMode.refresh_rate &&
                            (bestModeAspectRatio == 0 || fabs(videoAspectRatio - modeAspectRatio) <= fabs(videoAspectRatio - bestModeAspectRatio))) {
                        bestMode = mode;
                        bestModeAspectRatio = modeAspectRatio;
                    }
                }
            }
        }
    }

    if (bestMode.refresh_rate == 0) {
        // We may find no match if the user has moved a 120 FPS
        // stream onto a 60 Hz monitor (since no refresh rate can
        // divide our FPS setting). We'll stick to the default in
        // this case.
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "No matching display mode found; using desktop mode");
        bestMode = desktopMode;
    }

    if ((SDL_GetWindowFlags(m_Window) & SDL_WINDOW_FULLSCREEN_DESKTOP) == SDL_WINDOW_FULLSCREEN) {
        // Only print when the window is actually in full-screen exclusive mode,
        // otherwise we're not actually using the mode we've set here
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Chosen best display mode: %dx%dx%d",
                    bestMode.w, bestMode.h, bestMode.refresh_rate);
    }

    SDL_SetWindowDisplayMode(m_Window, &bestMode);
}

void Session::toggleFullscreen()
{
    bool fullScreen = !(SDL_GetWindowFlags(m_Window) & m_FullScreenFlag);

#if defined(Q_OS_WIN32) || defined(Q_OS_DARWIN)
    // Destroy the video decoder before toggling full-screen because D3D9 can try
    // to put the window back into full-screen before we've managed to destroy
    // the renderer. This leads to excessive flickering and can cause the window
    // decorations to get messed up as SDL and D3D9 fight over the window style.
    //
    // On Apple Silicon Macs, the AVSampleBufferDisplayLayer may cause WindowServer
    // to deadlock when transitioning out of fullscreen. Destroy the decoder before
    // exiting fullscreen as a workaround. See issue #973.
    SDL_LockMutex(m_DecoderLock);
    LiSetPullVideoDecoderReady(false);
    delete m_VideoDecoder;
    m_VideoDecoder = nullptr;
    SDL_UnlockMutex(m_DecoderLock);

    // Fake that the renderer died to ensure it's re-created even if the window
    // size doesn't change when entering or leaving full-screen mode.
    SDL_Event event;
    event.type = SDL_RENDER_DEVICE_RESET;
    SDL_PushEvent(&event);
#endif

    // Actually enter/leave fullscreen
    SDL_SetWindowFullscreen(m_Window, fullScreen ? m_FullScreenFlag : 0);

#ifdef Q_OS_DARWIN
    // SDL on macOS has a bug that causes the window size to be reset to crazy
    // large dimensions when exiting out of true fullscreen mode. We can work
    // around the issue by manually resetting the position and size here.
    if (!fullScreen && m_FullScreenFlag == SDL_WINDOW_FULLSCREEN) {
        int x, y, width, height;
        getWindowDimensions(x, y, width, height);
        SDL_SetWindowSize(m_Window, width, height);
        SDL_SetWindowPosition(m_Window, x, y);
    }
#endif

    // Input handler might need to start/stop keyboard grab after changing modes
    m_InputHandler->updateKeyboardGrabState();

    // Input handler might need stop/stop mouse grab after changing modes
    m_InputHandler->updatePointerRegionLock();
}

void Session::notifyMouseEmulationMode(bool enabled)
{
    m_MouseEmulationRefCount += enabled ? 1 : -1;
    SDL_assert(m_MouseEmulationRefCount >= 0);

    // We re-use the status update overlay for mouse mode notification
    if (m_MouseEmulationRefCount > 0) {
        m_OverlayManager.updateOverlayText(Overlay::OverlayStatusUpdate, "Gamepad mouse mode active\nLong press Start to deactivate");
        m_OverlayManager.setOverlayState(Overlay::OverlayStatusUpdate, true);
    }
    else {
        m_OverlayManager.setOverlayState(Overlay::OverlayStatusUpdate, false);
    }
}

void Session::showTransientStatusOverlay(const QString& text, Uint32 durationMs)
{
    if (text.isEmpty() || m_MouseEmulationRefCount > 0) {
        return;
    }
    const QByteArray existing(m_OverlayManager.getOverlayText(Overlay::OverlayStatusUpdate));
    if (m_OverlayManager.isOverlayEnabled(Overlay::OverlayStatusUpdate) &&
        existing != m_TransientOverlayText &&
        m_TransientOverlayHideAt == 0) {
        // Do not clobber another subsystem's active status message (e.g. poor connection warning)
        return;
    }

    m_TransientOverlayText = text.toUtf8().left(m_OverlayManager.getOverlayMaxTextLength() - 1);
    m_OverlayManager.updateOverlayText(Overlay::OverlayStatusUpdate, m_TransientOverlayText.constData());
    m_TransientOverlayText = QByteArray(m_OverlayManager.getOverlayText(Overlay::OverlayStatusUpdate));
    m_OverlayManager.setOverlayState(Overlay::OverlayStatusUpdate, true);
    m_TransientOverlayHideAt = SDL_GetTicks() + durationMs;
    if (m_TransientOverlayHideAt == 0) {
        m_TransientOverlayHideAt = 1;
    }
}

void Session::updateTransientStatusOverlay()
{
    if (m_TransientOverlayHideAt == 0) {
        return;
    }
    if (SDL_TICKS_PASSED(SDL_GetTicks(), m_TransientOverlayHideAt)) {
        m_TransientOverlayHideAt = 0;
        if (m_MouseEmulationRefCount == 0 &&
            m_OverlayManager.isOverlayEnabled(Overlay::OverlayStatusUpdate) &&
            qstrcmp(m_OverlayManager.getOverlayText(Overlay::OverlayStatusUpdate),
                    m_TransientOverlayText.constData()) == 0) {
            m_OverlayManager.setOverlayState(Overlay::OverlayStatusUpdate, false);
        }
        m_TransientOverlayText.clear();
    }
}

class AsyncConnectionStartThread : public QThread
{
public:
    AsyncConnectionStartThread(Session* session) :
        QThread(nullptr),
        m_Session(session)
    {
        setObjectName("Async Conn Start");
    }

    void run() override
    {
        m_Session->m_AsyncConnectionSuccess = m_Session->startConnectionAsync();
    }

    Session* m_Session;
};

// Called in a non-main thread
bool Session::startConnectionAsync()
{
    int currentGameId = 0;
    bool isNvidiaServerSoftware = false;
    bool hasHostEncoder = false;
    bool hasHostCaptureAdapter = false;
    bool hasHostResolution = false;
    bool hasHostDisplayBackend = false;
    QStringList sdsDisplayBackends;
    QStringList sdsEncoders;
    int maxPackedWidth = 0;
    int maxPackedHeight = 0;
    QVector<NvDisplayMode> displayModes;
    QVector<NvHostAdapter> sdsAdapters;
    NvAddress activeAddress;
    uint16_t activeHttpsPort = 0;
    QSslCertificate serverCert;
    {
        QReadLocker lock(&m_Computer->lock);
        currentGameId = m_Computer->currentGameId;
        isNvidiaServerSoftware = m_Computer->isNvidiaServerSoftware;
        hasHostEncoder = !isNvidiaServerSoftware && m_Computer->hasSdsFeature(QStringLiteral("host_encoder"));
        hasHostCaptureAdapter = !isNvidiaServerSoftware && m_Computer->hasSdsFeature(QStringLiteral("host_capture_adapter"));
        hasHostResolution = !isNvidiaServerSoftware && m_Computer->hasSdsFeature(QStringLiteral("host_resolution"));
        hasHostDisplayBackend = !isNvidiaServerSoftware &&
                                m_Computer->hasSdsFeature(QStringLiteral("host_display_backend")) &&
                                !m_Computer->sdsDisplayBackends.isEmpty();
        sdsDisplayBackends = m_Computer->sdsDisplayBackends;
        sdsEncoders = m_Computer->sdsEncoders;
        maxPackedWidth = m_Computer->maxPackedWidth;
        maxPackedHeight = m_Computer->maxPackedHeight;
        displayModes = m_Computer->displayModes;
        sdsAdapters = m_Computer->sdsAdapters;
        activeAddress = m_Computer->activeAddress;
        activeHttpsPort = m_Computer->activeHttpsPort;
        serverCert = m_Computer->serverCert;
    }

    // The UI should have ensured the old game was already quit
    // if we decide to stream a different game.
    Q_ASSERT(currentGameId == 0 ||
             currentGameId == m_App.id);

    if (!LanPolicy::isPermittedConnectionTarget(QHostAddress(activeAddress.address()))) {
        clearStreamSecrets();
        emit displayLaunchError(tr("Use a private LAN IP address or an SSH loopback tunnel"));
        return false;
    }

    const QString fingerprint = SdsLaunch::hostCertFingerprint(serverCert);
    const auto hostEncoderConfig = SdsLaunch::effectiveHostEncoder(
        m_Preferences->hostEncoderForHost(fingerprint), sdsEncoders);
    const bool hostGameOptimizations = m_Preferences->gameOptimizationsForHost(fingerprint);
    const bool hostPlayAudio = m_Preferences->playAudioOnHostForHost(fingerprint);

    bool enableGameOptimizations;
    if (isNvidiaServerSoftware) {
        // GFE will set all settings to 720p60 if it doesn't recognize
        // the chosen resolution. Avoid that by disabling SOPS when it
        // is not streaming a supported resolution.
        enableGameOptimizations = false;
        for (const NvDisplayMode &mode : std::as_const(displayModes)) {
            if (mode.width == m_StreamConfig.width &&
                    mode.height == m_StreamConfig.height) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Found host supported resolution: %dx%d",
                            mode.width, mode.height);
                enableGameOptimizations = hostGameOptimizations;
                break;
            }
        }
    }
    else {
        // Always send SOPS to Sunshine because we may repurpose the
        // option to control whether the display mode is adjusted
        enableGameOptimizations = hostGameOptimizations;
    }

    const QString selectedAdapterId = fingerprint.isEmpty()
            ? QString()
            : m_Preferences->hostAdapterOverride(fingerprint);
    const QString selectedCaptureAdapterId = fingerprint.isEmpty()
            ? QString()
            : m_Preferences->hostCaptureAdapterOverride(fingerprint);
    const QString selectedDisplayBackend = fingerprint.isEmpty()
            ? QString()
            : m_Preferences->hostDisplayBackendOverride(fingerprint);
    const bool hevcRequested = (m_StreamConfig.supportedVideoFormats & VIDEO_FORMAT_MASK_H265) != 0;
    const QString extraQueryParams = SdsLaunch::buildLaunchExtraQueryParams(
                isNvidiaServerSoftware,
                hasHostEncoder,
                hasHostResolution,
                hostEncoderConfig,
                sdsAdapters,
                selectedAdapterId,
                hevcRequested,
                m_AdaptiveRefinementActive
                    ? m_Preferences->effectiveMatchHostResolutionForHost(fingerprint)
                    : m_Preferences->matchHostResolutionForHost(fingerprint),
                m_AdaptiveRefinementActive
                    ? m_Preferences->effectiveRevertHostResolutionForHost(fingerprint)
                    : m_Preferences->revertHostResolutionForHost(fingerprint),
                hasHostCaptureAdapter,
                selectedCaptureAdapterId,
                hasHostDisplayBackend,
                sdsDisplayBackends,
                selectedDisplayBackend,
                sdsEncoders);

    QString rtspSessionUrl;

    if (m_LosslessModeActive) {
        m_LosslessHostAddress = activeAddress.address();
        m_LosslessHttpsPort = activeHttpsPort != 0 ? activeHttpsPort : DEFAULT_HTTPS_PORT;
        m_LosslessServerCert = serverCert;
    }

    const int tileRefinementThreshold = StreamingPreferences::adaptiveRefinementThresholdFromPercent(
                m_Preferences->adaptiveRefinementToleranceForHost(fingerprint));

    const int requestedStreamWidth = m_StreamConfig.width;
    const int requestedStreamHeight = m_StreamConfig.height;

    QByteArray combinedKemKey;
    const auto cleanseCombinedKemKey = [&combinedKemKey]() {
        if (!combinedKemKey.isEmpty()) {
            OPENSSL_cleanse(combinedKemKey.data(), static_cast<size_t>(combinedKemKey.size()));
            combinedKemKey.clear();
        }
    };

    try {
        NvHTTP http(activeAddress, activeHttpsPort, serverCert, !isNvidiaServerSoftware);
        QString sdsKemCt;
        if (!isNvidiaServerSoftware &&
            !serverCert.isNull() &&
            m_StreamConfig.remoteInputAesKeyLength == 32 &&
            Cnsa2Pqc::isRuntimeSupported()) {
            const QString manifestXml = http.getServerInfo(NvHTTP::NVLL_ERROR, false, true);
            Cnsa2Pqc::VerifiedPqcManifest manifest;
            QString manifestErr;
            const auto status = Cnsa2Pqc::parseAndVerifyManifest(manifestXml, serverCert, manifest, &manifestErr);
            if (status == Cnsa2Pqc::ManifestParseStatus::Invalid) {
                clearStreamSecrets();
                emit displayLaunchError(tr("Host PQC manifest verification failed: %1").arg(manifestErr));
                return false;
            }
            if (status == Cnsa2Pqc::ManifestParseStatus::Verified) {
                QByteArray rawRikey(reinterpret_cast<const char*>(m_StreamConfig.remoteInputAesKey256),
                                    sizeof(m_StreamConfig.remoteInputAesKey256));
                QByteArray rikeyHex = rawRikey.toHex();
                const bool ok = Cnsa2Pqc::encapsulateSessionKem(manifest, rawRikey, rikeyHex, sdsKemCt, combinedKemKey);
                OPENSSL_cleanse(rawRikey.data(), static_cast<size_t>(rawRikey.size()));
                OPENSSL_cleanse(rikeyHex.data(), static_cast<size_t>(rikeyHex.size()));
                if (!ok || combinedKemKey.size() != 32) {
                    cleanseCombinedKemKey();
                    clearStreamSecrets();
                    emit displayLaunchError(tr("Failed to encapsulate CNSA 2.0 hybrid session KEM"));
                    return false;
                }
                m_StreamConfig.enableChannelKdf = true;
            }
        }
        http.startApp(currentGameId != 0 ? "resume" : "launch",
                      isNvidiaServerSoftware,
                      m_App.id, &m_StreamConfig,
                      enableGameOptimizations,
                      hostPlayAudio,
                      m_InputHandler->getAttachedGamepadMask(),
                      !m_Preferences->multiController,
                      rtspSessionUrl,
                      m_UsePackedYCoCgRA1 ? QStringLiteral("ycocgr_p010_a1") : QString(),
                      extraQueryParams,
                      m_AdaptiveRefinementActive,
                      m_LosslessModeActive,
                      m_LosslessModeActive ? StreamingPreferences::losslessHashQueryValue(m_Preferences->losslessHashMode) : QString(),
                      m_LosslessModeActive ? StreamingPreferences::losslessHostEncoderQueryValue(m_Preferences->losslessHostEncoderMode) : QString(),
                      tileRefinementThreshold,
                      sdsKemCt);
        if (!sdsKemCt.isEmpty()) {
            memcpy(m_StreamConfig.remoteInputAesKey256, combinedKemKey.constData(), 32);
            memcpy(m_StreamConfig.remoteInputAesKey, combinedKemKey.constData(), sizeof(m_StreamConfig.remoteInputAesKey));
            cleanseCombinedKemKey();
        }
    } catch (const GfeHttpResponseException& e) {
        cleanseCombinedKemKey();
        clearStreamSecrets();
        emit displayLaunchError(tr("Host returned error: %1").arg(e.toQString()));
        return false;
    } catch (const QtNetworkReplyException& e) {
        cleanseCombinedKemKey();
        clearStreamSecrets();
        emit displayLaunchError(e.toQString());
        return false;
    }

    if (m_StreamConfig.width != requestedStreamWidth ||
        m_StreamConfig.height != requestedStreamHeight) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Host reported actual stream resolution %dx%d (requested %dx%d)",
                    m_StreamConfig.width, m_StreamConfig.height,
                    requestedStreamWidth, requestedStreamHeight);
        m_ActiveVideoWidth.store(m_StreamConfig.width, std::memory_order_release);
        m_ActiveVideoHeight.store(m_StreamConfig.height, std::memory_order_release);
        {
            QMutexLocker lk(&m_StreamSizeMutex);
            if (m_InputHandler != nullptr) {
                m_InputHandler->setStreamResolution(m_StreamConfig.width, m_StreamConfig.height);
            }
        }
        if (m_UsePackedYCoCgRA1 &&
            !reconcilePackedYCoCgRA1ForReportedResolution(m_UsePackedYCoCgRA1,
                                                          m_Packed444Layout,
                                                          m_StreamConfig.width,
                                                          m_StreamConfig.height,
                                                          maxPackedWidth,
                                                          maxPackedHeight)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Host reported %dx%d exceeding Packed YCoCg-R 4:4:4 decoder bounds after launch",
                         m_StreamConfig.width, m_StreamConfig.height);
            clearStreamSecrets();
            emit displayLaunchError(tr("Host stream resolution %1x%2 exceeds Packed YCoCg-R 4:4:4 decoder limits.")
                                        .arg(m_StreamConfig.width)
                                        .arg(m_StreamConfig.height));
            return false;
        }
    }

    QString siAppVersionStr;
    QString siGfeVersionStr;
    int serverCodecModeSupport = 0;
    {
        QReadLocker lock(&m_Computer->lock);
        activeAddress = m_Computer->activeAddress;
        siAppVersionStr = m_Computer->appVersion;
        siGfeVersionStr = m_Computer->gfeVersion;
        serverCodecModeSupport = SdsLaunch::effectiveServerCodecModeSupport(
                    m_Computer->isNvidiaServerSoftware,
                    hasHostEncoder,
                    m_Computer->serverCodecModeSupport,
                    m_Computer->sdsSoftwareCodecModeSupport,
                    hostEncoderConfig);
    }

    if (!LanPolicy::isPermittedConnectionTarget(QHostAddress(activeAddress.address()))) {
        clearStreamSecrets();
        emit displayLaunchError(tr("Use a private LAN IP address or an SSH loopback tunnel"));
        return false;
    }

    QByteArray hostnameStr = activeAddress.address().toUtf8();
    QByteArray siAppVersion = siAppVersionStr.toUtf8();

    SERVER_INFORMATION hostInfo;
    hostInfo.address = hostnameStr.data();
    hostInfo.serverInfoAppVersion = siAppVersion.data();
    hostInfo.serverCodecModeSupport = serverCodecModeSupport;

    // Older GFE versions didn't have this field
    QByteArray siGfeVersion;
    if (!siGfeVersionStr.isEmpty()) {
        siGfeVersion = siGfeVersionStr.toUtf8();
    }
    if (!siGfeVersion.isEmpty()) {
        hostInfo.serverInfoGfeVersion = siGfeVersion.data();
    }

    // Older GFE and Sunshine versions didn't have this field
    QByteArray rtspSessionUrlStr;
    if (!rtspSessionUrl.isEmpty()) {
        rtspSessionUrlStr = rtspSessionUrl.toUtf8();
        hostInfo.rtspSessionUrl = rtspSessionUrlStr.data();
    }

    if (m_Preferences->packetSize != 0) {
        // Override default packet size and remote streaming detection
        // NB: Using STREAM_CFG_AUTO will cap our packet size at 1024 for remote hosts.
        m_StreamConfig.streamingRemotely = STREAM_CFG_LOCAL;
        m_StreamConfig.packetSize = m_Preferences->packetSize;
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Using custom packet size: %d bytes",
                    m_Preferences->packetSize);
    }
    else {
        // Use 1392 byte video packets by default
        m_StreamConfig.packetSize = 1392;

        // getActiveAddressReachability() does network I/O, so we only attempt to check
        // reachability if we've already contacted the PC successfully.
        switch (m_Computer->getActiveAddressReachability()) {
        case NvComputer::RI_LAN:
            // This address is on-link, so treat it as a local address
            // even if it's not in RFC 1918 space or it's an IPv6 address.
            m_StreamConfig.streamingRemotely = STREAM_CFG_LOCAL;
            break;
        case NvComputer::RI_VPN:
            // It looks like our route to this PC is over a VPN, so cap at 1024 bytes.
            // Treat it as remote even if the target address is in RFC 1918 address space.
            m_StreamConfig.streamingRemotely = STREAM_CFG_REMOTE;
            m_StreamConfig.packetSize = 1024;
            break;
        default:
            // If we don't have reachability info, let moonlight-common-c decide.
            m_StreamConfig.streamingRemotely = STREAM_CFG_AUTO;
            break;
        }
    }

    // If the user has chosen YUV444 without adjusting the bitrate but the host doesn't
    // support YUV444 streaming, use the default non-444 bitrate for the stream instead.
    // This should provide equivalent image quality for YUV420 as the stream would have
    // had if the host supported YUV444 (though obviously with 4:2:0 subsampling).
    // If the user has adjusted the bitrate from default, we'll assume they really wanted
    // that value and not second guess them.
    if (m_EnableYUV444 &&
        !m_Packed444Decision.keep444Bitrate &&
        !(m_StreamConfig.supportedVideoFormats & VIDEO_FORMAT_MASK_YUV444) &&
        m_StreamConfig.bitrate == StreamingPreferences::getDefaultBitrate(requestedStreamWidth,
                                                                          requestedStreamHeight,
                                                                          m_StreamConfig.fps,
                                                                          true)) {
        m_StreamConfig.bitrate = StreamingPreferences::getDefaultBitrate(m_StreamConfig.width,
                                                                         m_StreamConfig.height,
                                                                         m_StreamConfig.fps,
                                                                         false);
    }

    int err = LiStartConnection(&hostInfo, &m_StreamConfig, &k_ConnCallbacks,
                                &m_VideoCallbacks, &m_AudioCallbacks,
                                NULL, 0, NULL, 0);
    if (err != 0) {
        // We already displayed an error dialog in the stage failure
        // listener.
        clearStreamSecrets();
        return false;
    }

    emit connectionStarted();
    return true;
}

void Session::flushWindowEvents()
{
    // Pump events to ensure all pending OS events are posted
    SDL_PumpEvents();

    // Insert a barrier to discard any additional window events.
    // We don't use SDL_FlushEvent() here because it could cause
    // important events to be lost.
    m_FlushingWindowEventsRef++;

    // This event will cause us to set m_FlushingWindowEvents back to false.
    SDL_Event flushEvent = {};
    flushEvent.type = SDL_USEREVENT;
    flushEvent.user.code = SDL_CODE_FLUSH_WINDOW_EVENT_BARRIER;
    SDL_PushEvent(&flushEvent);
}

void Session::setShouldExit(bool quitHostApp)
{
    // If the caller has explicitly asked us to quit the host app,
    // override whatever the preferences say and do it. If the
    // caller doesn't override to force quit, let the preferences
    // dictate what we do.
    if (quitHostApp) {
        m_ForceQuitHostApp = true;
    }

    m_ShouldExit = true;
}

void Session::start()
{
    // Wait for any old session to finish cleanup
    s_ActiveSessionSemaphore.acquire();

    // We're now active
    s_ActiveSession = this;

    // Initialize the gamepad code with our preferences
    // NB: m_InputHandler must be initialize before starting the connection.
    m_InputHandler = new SdlInputHandler(*m_Preferences, m_StreamConfig.width, m_StreamConfig.height);

    // Kick off the async connection thread then return to the caller to pump the event loop
    auto thread = new AsyncConnectionStartThread(this);
    QObject::connect(thread, &QThread::finished, this, &Session::exec);
    QObject::connect(thread, &QThread::finished, thread, &QThread::deleteLater);
    thread->start();
}

void Session::interrupt()
{
    // Stop any connection in progress
    LiInterruptConnection();

    // Inject a quit event to our SDL event loop
    SDL_Event event;
    event.type = SDL_QUIT;
    event.quit.timestamp = SDL_GetTicks();
    SDL_PushEvent(&event);
}

bool Session::requestFocus()
{
    std::lock_guard<std::mutex> lock(s_FocusMutex);
    if (s_FocusSession != nullptr) {
        SDL_Event ev = {};
        ev.type = SDL_USEREVENT;
        ev.user.code = SDL_CODE_FOCUS_WINDOW;
        SDL_PushEvent(&ev);
        return true;
    }
    s_FocusPending = true;
    return false;
}

void Session::clearPendingFocus()
{
    std::lock_guard<std::mutex> lock(s_FocusMutex);
    s_FocusPending = false;
}

void Session::focusWindowOnMainThread()
{
    if (m_Window == nullptr) {
        return;
    }

    const Uint32 flags = SDL_GetWindowFlags(m_Window);
    if (flags & SDL_WINDOW_MINIMIZED) {
        SDL_RestoreWindow(m_Window);
    }
    if (flags & SDL_WINDOW_HIDDEN) {
        SDL_ShowWindow(m_Window);
    }
    SDL_RaiseWindow(m_Window);
    WindowActivation::raiseSdlWindow(m_Window);

    if (m_SdsFilePicker.isOpen() && m_QtWindow != nullptr && m_QtWindow->isVisible()) {
#if QT_VERSION >= QT_VERSION_CHECK(5, 10, 0)
        if (m_QtWindow->windowStates() & Qt::WindowMinimized) {
            m_QtWindow->setWindowStates(m_QtWindow->windowStates() & ~Qt::WindowMinimized);
        }
#else
        if (m_QtWindow->windowState() == Qt::WindowMinimized) {
            m_QtWindow->showNormal();
        }
#endif
        m_QtWindow->raise();
        m_QtWindow->requestActivate();
    }
}

void Session::exec()
{
    struct PendingFocusGuard
    {
        bool armed = true;
        ~PendingFocusGuard()
        {
            if (armed) {
                std::lock_guard<std::mutex> lock(s_FocusMutex);
                s_FocusPending = false;
            }
        }
    } pendingFocusGuard;

    // If the connection failed, clean up and abort the connection.
    if (!m_AsyncConnectionSuccess) {
        delete m_InputHandler;
        m_InputHandler = nullptr;
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        QThreadPool::globalInstance()->start(new DeferredSessionCleanupTask(this));
        return;
    }

    // Pump the Qt event loop one last time before we create our SDL window
    // This is sometimes necessary for the QML code to process any signals
    // we've emitted from the async connection thread.
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
    QCoreApplication::sendPostedEvents();

    int x, y, width, height;
    getWindowDimensions(x, y, width, height);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "Initial window dimensions: %dx%d", width, height);

#ifdef STEAM_LINK
    // We need a little delay before creating the window or we will trigger some kind
    // of graphics driver bug on Steam Link that causes a jagged overlay to appear in
    // the top right corner randomly.
    SDL_Delay(500);
#endif

    // Request at least 8 bits per color for GL
    SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);

    // Disable depth and stencil buffers
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 0);

    // We always want a resizable window with High DPI enabled
    Uint32 defaultWindowFlags = SDL_WINDOW_ALLOW_HIGHDPI | SDL_WINDOW_RESIZABLE;

    // If we're starting in windowed mode and the Moonlight GUI is maximized or
    // minimized, match that with the streaming window.
    if (!m_IsFullScreen && m_QtWindow != nullptr) {
#if QT_VERSION >= QT_VERSION_CHECK(5, 10, 0)
        // Qt 5.10+ can propagate multiple states together
        if (m_QtWindow->windowStates() & Qt::WindowMaximized) {
            defaultWindowFlags |= SDL_WINDOW_MAXIMIZED;
        }
        if (m_QtWindow->windowStates() & Qt::WindowMinimized) {
            defaultWindowFlags |= SDL_WINDOW_MINIMIZED;
        }
#else
        // Qt 5.9 only supports a single state at a time
        if (m_QtWindow->windowState() == Qt::WindowMaximized) {
            defaultWindowFlags |= SDL_WINDOW_MAXIMIZED;
        }
        else if (m_QtWindow->windowState() == Qt::WindowMinimized) {
            defaultWindowFlags |= SDL_WINDOW_MINIMIZED;
        }
#endif
    }

    QString formattedWindowTitle = WindowActivation::formatPcWindowTitle(computerName());
    if (formattedWindowTitle.isEmpty()) {
        formattedWindowTitle = QStringLiteral("Moonlight");
    }
    const std::string windowName = formattedWindowTitle.toStdString();

    Uint32 windowFlags = defaultWindowFlags | StreamUtils::getPlatformWindowFlags();
#if defined(Q_OS_LINUX) && SDL_VERSION_ATLEAST(2, 0, 6)
    if (m_LosslessModeActive) {
        windowFlags |= SDL_WINDOW_VULKAN;
    }
#endif

    m_Window = SDL_CreateWindow(windowName.c_str(),
                                x,
                                y,
                                width,
                                height,
                                windowFlags);
    if (!m_Window) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "SDL_CreateWindow() failed with platform flags: %s",
                    SDL_GetError());

        m_Window = SDL_CreateWindow(windowName.c_str(),
                                    x,
                                    y,
                                    width,
                                    height,
                                    defaultWindowFlags);
        if (!m_Window) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "SDL_CreateWindow() failed: %s",
                         SDL_GetError());

            delete m_InputHandler;
            m_InputHandler = nullptr;
            SDL_QuitSubSystem(SDL_INIT_VIDEO);
            QThreadPool::globalInstance()->start(new DeferredSessionCleanupTask(this));
            return;
        }
    }

    m_InputHandler->setWindow(m_Window);
    m_InputHandler->configureShortcuts(*m_Preferences, m_Computer);

    QSvgRenderer svgIconRenderer(QString(":/res/moonlight.svg"));
    QImage svgImage(ICON_SIZE, ICON_SIZE, QImage::Format_RGBA8888);
    svgImage.fill(0);

    QPainter svgPainter(&svgImage);
    svgIconRenderer.render(&svgPainter);
    SDL_Surface* iconSurface = SDL_CreateRGBSurfaceWithFormatFrom((void*)svgImage.constBits(),
                                                                  svgImage.width(),
                                                                  svgImage.height(),
                                                                  32,
                                                                  4 * svgImage.width(),
                                                                  SDL_PIXELFORMAT_RGBA32);
#ifndef Q_OS_DARWIN
    // Other platforms seem to preserve our Qt icon when creating a new window.
    if (iconSurface != nullptr) {
        // This must be called before entering full-screen mode on Windows
        // or our icon will not persist when toggling to windowed mode
        SDL_SetWindowIcon(m_Window, iconSurface);
    }
#endif

    // Update the window display mode based on our current monitor
    // for if/when we enter full-screen mode.
    updateOptimalWindowDisplayMode();

    // Enter full screen if requested
    if (m_IsFullScreen) {
        SDL_SetWindowFullscreen(m_Window, m_FullScreenFlag);
    }

    SDL_SetWindowTitle(m_Window, windowName.c_str());

    FocusSessionRegistration focusRegistration(this);
    {
        std::lock_guard<std::mutex> lock(s_FocusMutex);
        s_FocusSession = this;
        s_FocusPending = false;
        pendingFocusGuard.armed = false;
    }
    focusWindowOnMainThread();

    bool needsFirstEnterCapture = false;
    bool needsPostDecoderCreationCapture = false;

    // Avoid capturing the mouse initially for windowed relative mode.
    // We still capture in windowed absolute mode because it doesn't
    // constrain the motion of the cursor. This allows the user to
    // easily reposition or resize the window.
    if (m_IsFullScreen || m_Preferences->absoluteMouseMode) {
        // HACK: For Wayland, we wait until we get the first SDL_WINDOWEVENT_ENTER
        // event where it seems to work consistently on GNOME. For other platforms,
        // especially where SDL may call SDL_RecreateWindow(), we must only capture
        // after the decoder is created.
        if (strcmp(SDL_GetCurrentVideoDriver(), "wayland") == 0) {
            // Native Wayland: Capture on SDL_WINDOWEVENT_ENTER
            needsFirstEnterCapture = true;
        }
        else {
            // X11/XWayland: Capture after decoder creation
            needsPostDecoderCreationCapture = true;
        }
    }

    // Disable the screen saver if requested
    if (m_Preferences->keepAwake) {
        SDL_DisableScreenSaver();
    }

    // Hide Qt's fake mouse cursor on EGLFS systems
    if (QGuiApplication::platformName() == "eglfs") {
        QGuiApplication::setOverrideCursor(QCursor(Qt::BlankCursor));
    }

    // Set timer resolution to 1 ms on Windows for greater
    // sleep precision and more accurate callback timing.
    SDL_SetHint(SDL_HINT_TIMER_RESOLUTION, "1");

    int currentDisplayIndex = SDL_GetWindowDisplayIndex(m_Window);

    // Now that we're about to stream, any SDL_QUIT event is expected
    // unless it comes from the connection termination callback where
    // (m_UnexpectedTermination is set back to true).
    m_UnexpectedTermination = false;

    // secure-desktop-stream: clipboard sync, file transfer, and focus_context while the stream is up
    std::unique_ptr<SdsSession> sds = SdsSession::create(m_Computer, m_Preferences, m_OverlayManager,
                                                         [this]() { return m_MouseEmulationRefCount > 0; },
                                                         [this]() {
                                                             return m_Window != nullptr &&
                                                                    SDL_GetKeyboardFocus() == m_Window;
                                                         },
                                                         [this](bool isTerminal) {
                                                             if (m_InputHandler != nullptr) {
                                                                 m_InputHandler->setHostFocusContext(isTerminal);
                                                             }
                                                         },
                                                         [this](const QString& hostOs) {
                                                             if (m_InputHandler != nullptr) {
                                                                 m_InputHandler->updateDetectedHostOs(hostOs);
                                                             }
                                                         });
    m_Sds = sds.get();

    // secure-desktop-stream: adaptive dirty-tile lossless refinement long-poll client
    std::unique_ptr<SdsTileRefinementClient> tileRefinement;
    if (m_AdaptiveRefinementActive && m_RefinementInbox) {
        SdsClient::Config tileCfg;
        {
            QReadLocker lock(&m_Computer->lock);
            tileCfg.host = m_Computer->activeAddress.address();
            tileCfg.httpsPort = m_Computer->activeHttpsPort != 0 ? m_Computer->activeHttpsPort : DEFAULT_HTTPS_PORT;
            tileCfg.serverCert = m_Computer->serverCert;
        }
        QSslConfiguration identity = IdentityManager::get()->getSslConfig();
        tileCfg.clientCert = identity.localCertificate();
        tileCfg.clientKey = identity.privateKey();
        tileCfg.longPollTimeoutSec = 25;
        if (!tileCfg.serverCert.isNull() && !tileCfg.host.isEmpty() && tileCfg.httpsPort != 0) {
            tileRefinement = std::make_unique<SdsTileRefinementClient>(tileCfg, m_RefinementInbox);
            tileRefinement->start();
        }
    }

    // Toggle the stats overlay if requested by the user
    m_OverlayManager.setOverlayState(Overlay::OverlayDebug, m_Preferences->showPerformanceOverlay);

    // secure-desktop-stream: start microphone passthrough now that the connection is up
    if (m_StreamConfig.enableMicrophone) {
        MicSession::Dependencies micDeps = MicSession::platformDependencies();
        micDeps.showStatus = [this](const std::string& text) {
            if (!text.empty()) {
                m_OverlayManager.updateOverlayText(Overlay::OverlayStatusUpdate, text.c_str());
            }
            m_OverlayManager.setOverlayState(Overlay::OverlayStatusUpdate, !text.empty());
        };
        m_Mic = new MicSession(m_Preferences->micEchoCancellation, std::move(micDeps));
        m_Mic->begin();
    }

    // Switch to async logging mode when we enter the SDL loop
    StreamUtils::enterAsyncLoggingMode();

    // Hijack this thread to be the SDL main thread. We have to do this
    // because we want to suspend all Qt processing until the stream is over.
    const auto isSdsFilePickerInputEvent = [](Uint32 type) {
        switch (type) {
        case SDL_KEYDOWN:
        case SDL_KEYUP:
        case SDL_MOUSEMOTION:
        case SDL_MOUSEBUTTONDOWN:
        case SDL_MOUSEBUTTONUP:
        case SDL_MOUSEWHEEL:
        case SDL_CONTROLLERAXISMOTION:
        case SDL_CONTROLLERBUTTONDOWN:
        case SDL_CONTROLLERBUTTONUP:
        case SDL_FINGERDOWN:
        case SDL_FINGERMOTION:
        case SDL_FINGERUP:
            return true;
#if SDL_VERSION_ATLEAST(2, 0, 14)
        case SDL_CONTROLLERSENSORUPDATE:
        case SDL_CONTROLLERTOUCHPADDOWN:
        case SDL_CONTROLLERTOUCHPADUP:
        case SDL_CONTROLLERTOUCHPADMOTION:
            return true;
#endif
        default:
            return false;
        }
    };
    std::optional<SessionQuitFilter> quitFilter;
    quitFilter.emplace(QCoreApplication::instance(), m_QtWindow, [this]() {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Application quit/close requested during active stream");
        setShouldExit();
        interrupt();
    });

    SDL_Event event;
    for (;;) {
        updateTransientStatusOverlay();
        if (m_InputHandler != nullptr) {
            m_InputHandler->pollShortcutCapture();
        }
        const auto overlays = m_PendingOverlays.take();
        if (!overlays.stats.isEmpty() && m_OverlayManager.isOverlayEnabled(Overlay::OverlayDebug)) {
            m_OverlayManager.updateOverlayText(Overlay::OverlayDebug, overlays.stats.constData());
        }
        if (overlays.status != -1 && m_Preferences->connectionWarnings && m_MouseEmulationRefCount == 0) {
            if (overlays.status == CONN_STATUS_POOR) {
                m_OverlayManager.updateOverlayText(Overlay::OverlayStatusUpdate,
                                                   "Video frames are being dropped\nCheck client load and network");
                m_OverlayManager.setOverlayState(Overlay::OverlayStatusUpdate, true);
            } else if (overlays.status == CONN_STATUS_OKAY) {
                m_OverlayManager.setOverlayState(Overlay::OverlayStatusUpdate, false);
            }
        }
        if (m_SdsFilePicker.isOpen()) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        }
#if SDL_VERSION_ATLEAST(2, 0, 18) && !defined(STEAM_LINK)
        // SDL 2.0.18 has a proper wait event implementation that uses platform
        // support to block on events rather than polling on Windows, macOS, X11,
        // and Wayland. It will fall back to 1 ms polling if a joystick is
        // connected, so we don't use it for STEAM_LINK to ensure we only poll
        // every 10 ms.
        //
        // NB: This behavior was introduced in SDL 2.0.16, but had a few critical
        // issues that could cause indefinite timeouts, delayed joystick detection,
        // and other problems.
        if (!SDL_WaitEventTimeout(&event, m_SdsFilePicker.isOpen() ? 10 : 1000)) {
            continue;
        }
#else
        // We explicitly use SDL_PollEvent() and SDL_Delay() because
        // SDL_WaitEvent() has an internal SDL_Delay(10) inside which
        // blocks this thread too long for high polling rate mice and high
        // refresh rate displays.
        if (!SDL_PollEvent(&event)) {
#ifndef STEAM_LINK
            SDL_Delay(1);
#else
            // Waking every 1 ms to process input is too much for the low performance
            // ARM core in the Steam Link, so we will wait 10 ms instead.
            SDL_Delay(10);
#endif
            continue;
        }
#endif
        if (m_SdsFilePicker.isOpen() && (event.type == SDL_DROPFILE || event.type == SDL_DROPTEXT)) {
            SDL_free(event.drop.file);
            continue;
        }
        if (m_SdsFilePicker.isOpen() && isSdsFilePickerInputEvent(event.type)) {
            continue;
        }
        switch (event.type) {
        case SDL_QUIT:
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Quit event received");
            goto DispatchDeferredCleanup;

        case SDL_USEREVENT:
            switch (event.user.code) {
            case SDL_CODE_FRAME_READY:
                if (m_VideoDecoder != nullptr) {
                    m_VideoDecoder->renderFrameOnMainThread();
                }
                break;
            case SDL_CODE_LOSSLESS_CURSOR:
                if (auto* losslessDec = dynamic_cast<LosslessVideoDecoder*>(m_VideoDecoder)) {
                    losslessDec->applyCursorOnMainThread(m_InputHandler);
                }
                break;
            case SDL_CODE_FLUSH_WINDOW_EVENT_BARRIER:
                m_FlushingWindowEventsRef--;
                break;
            case SDL_CODE_GAMECONTROLLER_RUMBLE:
                m_InputHandler->rumble((uint16_t)(uintptr_t)event.user.data1,
                                       (uint16_t)((uintptr_t)event.user.data2 >> 16),
                                       (uint16_t)((uintptr_t)event.user.data2 & 0xFFFF));
                break;
            case SDL_CODE_GAMECONTROLLER_RUMBLE_TRIGGERS:
                m_InputHandler->rumbleTriggers((uint16_t)(uintptr_t)event.user.data1,
                                               (uint16_t)((uintptr_t)event.user.data2 >> 16),
                                               (uint16_t)((uintptr_t)event.user.data2 & 0xFFFF));
                break;
            case SDL_CODE_GAMECONTROLLER_SET_MOTION_EVENT_STATE:
                m_InputHandler->setMotionEventState((uint16_t)(uintptr_t)event.user.data1,
                                                    (uint8_t)((uintptr_t)event.user.data2 >> 16),
                                                    (uint16_t)((uintptr_t)event.user.data2 & 0xFFFF));
                break;
            case SDL_CODE_GAMECONTROLLER_SET_CONTROLLER_LED:
                m_InputHandler->setControllerLED((uint16_t)(uintptr_t)event.user.data1,
                                                 (uint8_t)((uintptr_t)event.user.data2 >> 16),
                                                 (uint8_t)((uintptr_t)event.user.data2 >> 8),
                                                 (uint8_t)((uintptr_t)event.user.data2));
                break;
            case SDL_CODE_GAMECONTROLLER_SET_ADAPTIVE_TRIGGERS:
                m_InputHandler->setAdaptiveTriggers((uint16_t)(uintptr_t)event.user.data1,
                                                    (DualSenseOutputReport *)event.user.data2);
                break;
            case SDL_CODE_SDS_TICK:
            case SDL_CODE_SDS_WAKE:
                if (m_Sds != nullptr) {
                    m_Sds->handleUserEvent(event.user.code);
                }
                break;
            case SDL_CODE_MIC_PERMISSION_RESULT:
                // secure-desktop-stream: macOS microphone prompt answered
                if (m_Mic != nullptr) {
                    m_Mic->onPermissionResult(event.user.data1 != nullptr);
                }
                break;
            case SDL_CODE_SHORTCUT_TAP_DRAIN:
                if (m_InputHandler != nullptr) {
                    m_InputHandler->drainShortcutTapEvents();
                }
                break;
            case SDL_CODE_FOCUS_WINDOW:
                focusWindowOnMainThread();
                break;
            case SDL_CODE_STREAM_RESOLUTION_CHANGED:
                if (m_Window != nullptr) {
                    const Uint32 winFlags = SDL_GetWindowFlags(m_Window);
                    if ((winFlags & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_FULLSCREEN_DESKTOP |
                                     SDL_WINDOW_MAXIMIZED | SDL_WINDOW_MINIMIZED)) == 0) {
                        int dummyX = 0, dummyY = 0, newWinW = 0, newWinH = 0;
                        getWindowDimensions(dummyX, dummyY, newWinW, newWinH);
                        if (newWinW > 0 && newWinH > 0) {
                            SDL_SetWindowSize(m_Window, newWinW, newWinH);
                        }
                    }
                    updateOptimalWindowDisplayMode();
                }
                if (m_InputHandler != nullptr) {
                    m_InputHandler->updatePointerRegionLock();
                }
                break;
            default:
                SDL_assert(false);
            }
            break;

        case SDL_DROPBEGIN:
            m_DropBatchActive = true;
            m_PendingDropFiles.clear();
            break;
        case SDL_DROPFILE:
        case SDL_DROPCOMPLETE:
            if (event.type == SDL_DROPFILE) {
                if (event.drop.file != nullptr) {
                    const QString droppedPath = QString::fromUtf8(event.drop.file);
                    if (m_DropBatchActive) {
                        m_PendingDropFiles.append(droppedPath);
                    }
                    else {
                        m_PendingDropFiles = QStringList(droppedPath);
                    }
                }
                SDL_free(event.drop.file);
                if (m_DropBatchActive) {
                    break;
                }
            }
            if (m_Sds != nullptr && !m_PendingDropFiles.isEmpty()) {
                int winW = 0, winH = 0, winX = 0, winY = 0, globalX = 0, globalY = 0;
                SDL_GetWindowSize(m_Window, &winW, &winH);
                SDL_GetWindowPosition(m_Window, &winX, &winY);
                SDL_GetGlobalMouseState(&globalX, &globalY);
                double nx = 0.5, ny = 0.5;
                Sds::mapPointToNormalizedVideoRect(winW, winH,
                                                   m_ActiveVideoWidth, m_ActiveVideoHeight,
                                                   globalX - winX, globalY - winY,
                                                   &nx, &ny);
                m_Sds->handleDropFiles(nx, ny, m_PendingDropFiles);
            }
            m_PendingDropFiles.clear();
            m_DropBatchActive = false;
            break;
        case SDL_DROPTEXT:
            SDL_free(event.drop.file);
            break;

        case SDL_WINDOWEVENT:
            // Early handling of some events
            switch (event.window.event) {
            case SDL_WINDOWEVENT_CLOSE:
                if (m_Window == nullptr || event.window.windowID == SDL_GetWindowID(m_Window)) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "Window close event received");
                    goto DispatchDeferredCleanup;
                }
                break;
            case SDL_WINDOWEVENT_FOCUS_LOST:
                if (m_Preferences->muteOnFocusLoss) {
                    m_AudioMuted = true;
                }
                m_InputHandler->notifyFocusLost();
                break;
            case SDL_WINDOWEVENT_FOCUS_GAINED:
                if (m_Preferences->muteOnFocusLoss) {
                    m_AudioMuted = false;
                }
                m_InputHandler->notifyFocusGained();
                if (m_Sds != nullptr) {
                    m_Sds->notifyFocusGained();
                }
                break;
            case SDL_WINDOWEVENT_LEAVE:
                m_InputHandler->notifyMouseLeave();
                break;
            case SDL_WINDOWEVENT_SHOWN:
            case SDL_WINDOWEVENT_EXPOSED:
            case SDL_WINDOWEVENT_SIZE_CHANGED:
            case SDL_WINDOWEVENT_RESIZED:
            case SDL_WINDOWEVENT_MAXIMIZED:
            case SDL_WINDOWEVENT_RESTORED:
#if SDL_VERSION_ATLEAST(2, 0, 18)
            case SDL_WINDOWEVENT_DISPLAY_CHANGED:
#endif
                m_InputHandler->updateKeyboardGrabState();
                m_InputHandler->updatePointerRegionLock();
                break;
            }

            // Capture the mouse on SDL_WINDOWEVENT_ENTER if needed
            if (needsFirstEnterCapture && event.window.event == SDL_WINDOWEVENT_ENTER) {
                m_InputHandler->setCaptureActive(true);
                needsFirstEnterCapture = false;
            }

            // We want to recreate the decoder for resizes (full-screen toggles) and the initial shown event.
            // We use SDL_WINDOWEVENT_SIZE_CHANGED rather than SDL_WINDOWEVENT_RESIZED because the latter doesn't
            // seem to fire when switching from windowed to full-screen on X11.
            if (event.window.event != SDL_WINDOWEVENT_SIZE_CHANGED &&
                (event.window.event != SDL_WINDOWEVENT_SHOWN || m_VideoDecoder != nullptr)) {
                // Check that the window display hasn't changed. If it has, we want
                // to recreate the decoder to allow it to adapt to the new display.
                // This will allow Pacer to pull the new display refresh rate.
#if SDL_VERSION_ATLEAST(2, 0, 18)
                // On SDL 2.0.18+, there's an event for this specific situation
                if (event.window.event != SDL_WINDOWEVENT_DISPLAY_CHANGED) {
                    break;
                }
#else
                // Prior to SDL 2.0.18, we must check the display index for each window event
                if (SDL_GetWindowDisplayIndex(m_Window) == currentDisplayIndex) {
                    break;
                }
#endif
            }
#ifdef Q_OS_WIN32
            // We can get a resize event after being minimized. Recreating the renderer at that time can cause
            // us to start drawing on the screen even while our window is minimized. Minimizing on Windows also
            // moves the window to -32000, -32000 which can cause a false window display index change. Avoid
            // that whole mess by never recreating the decoder if we're minimized.
            else if (SDL_GetWindowFlags(m_Window) & SDL_WINDOW_MINIMIZED) {
                break;
            }
#endif

            if (m_FlushingWindowEventsRef > 0) {
                // Ignore window events for renderer reset if flushing
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Dropping window event during flush: %d (%d %d)",
                            event.window.event,
                            event.window.data1,
                            event.window.data2);
                break;
            }

            // Allow the renderer to handle the state change without being recreated
            if (m_VideoDecoder) {
                bool forceRecreation = false;

                WINDOW_STATE_CHANGE_INFO windowChangeInfo = {};
                windowChangeInfo.window = m_Window;

                if (event.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) {
                    windowChangeInfo.stateChangeFlags |= WINDOW_STATE_CHANGE_SIZE;

                    windowChangeInfo.width = event.window.data1;
                    windowChangeInfo.height = event.window.data2;
                }

                int newDisplayIndex = SDL_GetWindowDisplayIndex(m_Window);
                if (newDisplayIndex != currentDisplayIndex) {
                    windowChangeInfo.stateChangeFlags |= WINDOW_STATE_CHANGE_DISPLAY;

                    windowChangeInfo.displayIndex = newDisplayIndex;

                    // If the refresh rates have changed, we will need to go through the full
                    // decoder recreation path to ensure Pacer is switched to the new display
                    // and that we apply any V-Sync disablement rules that may be needed for
                    // this display.
                    SDL_DisplayMode oldMode, newMode;
                    if (SDL_GetCurrentDisplayMode(currentDisplayIndex, &oldMode) < 0 ||
                            SDL_GetCurrentDisplayMode(newDisplayIndex, &newMode) < 0 ||
                            oldMode.refresh_rate != newMode.refresh_rate) {
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                    "Forcing renderer recreation due to refresh rate change between displays");
                        forceRecreation = true;
                    }
                }

                if (!forceRecreation && m_VideoDecoder->notifyWindowChanged(&windowChangeInfo)) {
                    // Update the window display mode based on our current monitor
                    // NB: Avoid a useless modeset by only doing this if it changed.
                    if (newDisplayIndex != currentDisplayIndex) {
                        currentDisplayIndex = newDisplayIndex;
                        updateOptimalWindowDisplayMode();
                    }

                    break;
                }
            }

            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Recreating renderer for window event: %d (%d %d)",
                        event.window.event,
                        event.window.data1,
                        event.window.data2);

            // Fall through
        case SDL_RENDER_DEVICE_RESET:

            if (event.type != SDL_WINDOWEVENT) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "Recreating renderer by internal request: %d",
                            event.type);
            }

            SDL_LockMutex(m_DecoderLock);
            LiSetPullVideoDecoderReady(false);

            // Destroy the old decoder
            delete m_VideoDecoder;

            // Insert a barrier to discard any additional window events
            // that could cause the renderer to be and recreated again.
            // We don't use SDL_FlushEvent() here because it could cause
            // important events to be lost.
            flushWindowEvents();

            // Update the window display mode based on our current monitor
            // NB: Avoid a useless modeset by only doing this if it changed.
            if (currentDisplayIndex != SDL_GetWindowDisplayIndex(m_Window)) {
                currentDisplayIndex = SDL_GetWindowDisplayIndex(m_Window);
                updateOptimalWindowDisplayMode();
            }

            // Now that the old decoder is dead, flush any events it may
            // have queued to reset itself (if this reset was the result
            // of device loss or an internal error).
            SDL_PumpEvents();
            SDL_FlushEvent(SDL_RENDER_DEVICE_RESET);

            {
                // If the stream exceeds the display refresh rate (plus some slack),
                // forcefully disable V-sync to allow the stream to render faster
                // than the display.
                int displayHz = StreamUtils::getDisplayRefreshRate(m_Window);
                bool enableVsync = m_Preferences->enableVsync;
                if (displayHz + 5 < m_StreamConfig.fps) {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "Disabling V-sync because refresh rate limit exceeded");
                    enableVsync = false;
                }

                // Choose a new decoder (hopefully the same one, but possibly
                // not if a GPU was removed or something).
                if (!chooseDecoder(m_VideoDecoderSelection,
                                   m_RendererSelection,
                                   m_Window, m_ActiveVideoFormat,
                                   m_UsePackedYCoCgRA1 ? m_Packed444Layout.encW : m_ActiveVideoWidth.load(std::memory_order_acquire),
                                   m_UsePackedYCoCgRA1 ? m_Packed444Layout.encH : m_ActiveVideoHeight.load(std::memory_order_acquire),
                                   m_ActiveVideoFrameRate,
                                   enableVsync,
                                   enableVsync && !s_ActiveSession->m_LosslessModeActive && m_Preferences->framePacing,
                                   false,
                                   s_ActiveSession->m_VideoDecoder,
                                   m_UsePackedYCoCgRA1 ? 1 : 0,
                                   m_ActiveVideoWidth.load(std::memory_order_acquire),
                                   m_ActiveVideoHeight.load(std::memory_order_acquire),
                                   s_ActiveSession->m_AdaptiveRefinementActive,
                                   s_ActiveSession->m_RefinementInbox,
                                   s_ActiveSession->m_LosslessModeActive,
                                   m_LosslessDecoderMode,
                                   m_Preferences->losslessHashMode,
                                   s_ActiveSession->m_LosslessHostAddress,
                                   s_ActiveSession->m_LosslessHttpsPort,
                                   s_ActiveSession->m_LosslessServerCert,
                                   s_ActiveSession->m_LosslessClientCert,
                                   s_ActiveSession->m_LosslessClientKey,
                                   m_Preferences->absoluteMouseMode)) {
                    SDL_UnlockMutex(m_DecoderLock);
                    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                                 "Failed to recreate decoder after reset");
                    emit displayLaunchError(tr("Unable to initialize video decoder. Please check your streaming settings and try again."));
                    goto DispatchDeferredCleanup;
                }

                // Ensure the window title stays set if SDL recreated the window during decoder setup.
                SDL_SetWindowTitle(m_Window, windowName.c_str());

                // As of SDL 2.0.12, SDL_RecreateWindow() doesn't carry over mouse capture
                // or mouse hiding state to the new window. By capturing after the decoder
                // is set up, this ensures the window re-creation is already done.
                if (needsPostDecoderCreationCapture) {
                    m_InputHandler->setCaptureActive(true);
                    needsPostDecoderCreationCapture = false;
                }
            }

            // Request an IDR frame to complete the reset
            if (m_VideoCallbacks.capabilities & CAPABILITY_PULL_RENDERER) {
                LiSetPullVideoDecoderReady(true);
            } else {
                LiRequestIdrFrame();
            }

            // Set HDR mode. We may miss the callback if we're in the middle
            // of recreating our decoder at the time the HDR transition happens.
            m_VideoDecoder->setHdrMode(LiGetCurrentHostDisplayHdrMode());

            // After a window resize, we need to reset the pointer lock region
            m_InputHandler->updatePointerRegionLock();

            SDL_UnlockMutex(m_DecoderLock);
            break;

        case SDL_KEYUP:
        case SDL_KEYDOWN:
            m_InputHandler->handleKeyEvent(&event.key);
            break;
        case SDL_MOUSEBUTTONDOWN:
        case SDL_MOUSEBUTTONUP:
            m_InputHandler->handleMouseButtonEvent(&event.button);
            break;
        case SDL_MOUSEMOTION:
            m_InputHandler->handleMouseMotionEvent(&event.motion);
            if (auto* losslessDec = dynamic_cast<LosslessVideoDecoder*>(m_VideoDecoder)) {
                // A host cursor image is shown only while it fits inside the window
                losslessDec->notifyPointerMoved(event.motion.x, event.motion.y);
            }
            break;
        case SDL_MOUSEWHEEL:
            m_InputHandler->handleMouseWheelEvent(&event.wheel);
            break;
        case SDL_CONTROLLERAXISMOTION:
            m_InputHandler->handleControllerAxisEvent(&event.caxis);
            break;
        case SDL_CONTROLLERBUTTONDOWN:
        case SDL_CONTROLLERBUTTONUP:
            m_InputHandler->handleControllerButtonEvent(&event.cbutton);
            break;
#if SDL_VERSION_ATLEAST(2, 0, 14)
        case SDL_CONTROLLERSENSORUPDATE:
            m_InputHandler->handleControllerSensorEvent(&event.csensor);
            break;
        case SDL_CONTROLLERTOUCHPADDOWN:
        case SDL_CONTROLLERTOUCHPADUP:
        case SDL_CONTROLLERTOUCHPADMOTION:
            m_InputHandler->handleControllerTouchpadEvent(&event.ctouchpad);
            break;
#endif
#if SDL_VERSION_ATLEAST(2, 24, 0)
        case SDL_JOYBATTERYUPDATED:
            m_InputHandler->handleJoystickBatteryEvent(&event.jbattery);
            break;
#endif
        case SDL_CONTROLLERDEVICEADDED:
        case SDL_CONTROLLERDEVICEREMOVED:
            m_InputHandler->handleControllerDeviceEvent(&event.cdevice);
            break;
        case SDL_JOYDEVICEADDED:
            m_InputHandler->handleJoystickArrivalEvent(&event.jdevice);
            break;
        case SDL_FINGERDOWN:
        case SDL_FINGERMOTION:
        case SDL_FINGERUP:
            m_InputHandler->handleTouchFingerEvent(&event.tfinger);
            break;
        case SDL_DISPLAYEVENT:
            switch (event.display.event) {
            case SDL_DISPLAYEVENT_CONNECTED:
            case SDL_DISPLAYEVENT_DISCONNECTED:
                m_InputHandler->updatePointerRegionLock();
                break;
            }
            break;
        }
    }

DispatchDeferredCleanup:
    quitFilter.reset();
    // secure-desktop-stream: stop tile refinement and clipboard/file clients before LiStopConnection()
    tileRefinement.reset();
    if (m_RefinementInbox) {
        m_RefinementInbox->clear();
    }
    m_Sds = nullptr;
    m_SdsFilePicker.close();
    sds.reset();
    // secure-desktop-stream: stop capturing before LiStopConnection() in the cleanup task
    if (m_Mic != nullptr) {
        m_Mic->end();
        delete m_Mic;
        m_Mic = nullptr;
    }

    // Switch back to synchronous logging mode
    StreamUtils::exitAsyncLoggingMode();

    // Uncapture the mouse and hide the window immediately,
    // so we can return to the Qt GUI ASAP.
    m_InputHandler->setCaptureActive(false);
    SDL_EnableScreenSaver();
    SDL_SetHint(SDL_HINT_TIMER_RESOLUTION, "0");
    if (QGuiApplication::platformName() == "eglfs") {
        QGuiApplication::restoreOverrideCursor();
    }

    // Raise any keys that are still down
    m_InputHandler->raiseAllKeys();

    // Destroy the input handler now. This must be destroyed
    // before allowwing the UI to continue execution or it could
    // interfere with SDLGamepadKeyNavigation.
    {
        SdlInputHandler* inputToDelete = nullptr;
        {
            QMutexLocker lk(&m_StreamSizeMutex);
            inputToDelete = m_InputHandler;
            m_InputHandler = nullptr;
        }
        delete inputToDelete;
    }

    // Destroy the decoder, since this must be done on the main thread
    // NB: This must happen before LiStopConnection() for pull-based
    // decoders.
    SDL_LockMutex(m_DecoderLock);
    LiSetPullVideoDecoderReady(false);
    delete m_VideoDecoder;
    m_VideoDecoder = nullptr;
    SDL_UnlockMutex(m_DecoderLock);

    // Propagate state changes from the SDL window back to the Qt window
    //
    // NB: We're making a conscious decision not to propagate the maximized
    // or normal state of the window here. The thinking is that users may
    // routinely maximize the streaming window simply to view the stream
    // in a larger window, but they don't necessarily want the UI in such
    // a large window.
    if (!m_IsFullScreen && m_QtWindow != nullptr && m_Window != nullptr) {
#if QT_VERSION >= QT_VERSION_CHECK(5, 10, 0)
        if (SDL_GetWindowFlags(m_Window) & SDL_WINDOW_MINIMIZED) {
            m_QtWindow->setWindowStates(m_QtWindow->windowStates() | Qt::WindowMinimized);
        }
        else if (m_QtWindow->windowStates() & Qt::WindowMinimized) {
            m_QtWindow->setWindowStates(m_QtWindow->windowStates() & ~Qt::WindowMinimized);
        }
#else
        if (SDL_GetWindowFlags(m_Window) & SDL_WINDOW_MINIMIZED) {
            m_QtWindow->setWindowState(Qt::WindowMinimized);
        }
        else if (m_QtWindow->windowState() & Qt::WindowMinimized) {
            m_QtWindow->setWindowState(Qt::WindowNoState);
        }
#endif
    }

    {
        std::lock_guard<std::mutex> lock(s_FocusMutex);
        s_FocusSession = nullptr;
        s_FocusPending = false;
    }

    // This must be called after the decoder is deleted, because
    // the renderer may want to interact with the window
    SDL_DestroyWindow(m_Window);
    m_Window = nullptr;

    if (iconSurface != nullptr) {
        SDL_FreeSurface(iconSurface);
    }

    SDL_QuitSubSystem(SDL_INIT_VIDEO);

    // Cleanup can take a while, so dispatch it to a worker thread.
    // When it is complete, it will release our s_ActiveSessionSemaphore
    // reference.
    QThreadPool::globalInstance()->start(new DeferredSessionCleanupTask(this));
}
