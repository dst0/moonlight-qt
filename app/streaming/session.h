#pragma once

#include <QMutex>
#include <QPoint>
#include <QSemaphore>
#include <QSslCertificate>
#include <QSslKey>
#include <QQuickWindow>
#include <QUrl>

#include <atomic>

#include <Limelight.h>
#include <opus_multistream.h>
#include "settings/streamingpreferences.h"
#include "input/input.h"
#include "pendingoverlays.h"
#include "video/decoder.h"
#include "video/adaptiverefinement.h"
#include "video/adaptiverefinement_codec.h"
#include "video/packed444.h"
#include "audio/renderers/renderer.h"
#include "video/overlaymanager.h"
#include "sds/sdsfilepicker.h"

class SdsSession;

class SupportedVideoFormatList : public QList<int>
{
public:
    operator int() const
    {
        int value = 0;

        for (const int v : *this) {
            value |= v;
        }

        return value;
    }

    void
    removeByMask(int mask)
    {
        int i = 0;
        while (i < this->length()) {
            if (this->value(i) & mask) {
                this->removeAt(i);
            }
            else {
                i++;
            }
        }
    }

    void
    deprioritizeByMask(int mask)
    {
        QList<int> deprioritizedList;

        int i = 0;
        while (i < this->length()) {
            if (this->value(i) & mask) {
                deprioritizedList.append(this->takeAt(i));
            }
            else {
                i++;
            }
        }

        this->append(std::move(deprioritizedList));
    }

    int maskByServerCodecModes(int serverCodecModes)
    {
        int mask = 0;

        const QMap<int, int> mapping = {
            {SCM_H264, VIDEO_FORMAT_H264},
            {SCM_H264_HIGH8_444, VIDEO_FORMAT_H264_HIGH8_444},
            {SCM_HEVC, VIDEO_FORMAT_H265},
            {SCM_HEVC_MAIN10, VIDEO_FORMAT_H265_MAIN10},
            {SCM_HEVC_REXT8_444, VIDEO_FORMAT_H265_REXT8_444},
            {SCM_HEVC_REXT10_444, VIDEO_FORMAT_H265_REXT10_444},
            {SCM_AV1_MAIN8, VIDEO_FORMAT_AV1_MAIN8},
            {SCM_AV1_MAIN10, VIDEO_FORMAT_AV1_MAIN10},
            {SCM_AV1_HIGH8_444, VIDEO_FORMAT_AV1_HIGH8_444},
            {SCM_AV1_HIGH10_444, VIDEO_FORMAT_AV1_HIGH10_444},
        };

        for (QMap<int, int>::const_iterator it = mapping.cbegin(); it != mapping.cend(); ++it) {
            if (serverCodecModes & it.key()) {
                mask |= it.value();
                serverCodecModes &= ~it.key();
            }
        }

        // Make sure nobody forgets to update this for new SCM values
        SDL_assert(serverCodecModes == 0);

        int val = *this;
        return val & mask;
    }
};

class MicSession;

class Session : public QObject
{
    Q_OBJECT

    friend class SdlInputHandler;
    friend class DeferredSessionCleanupTask;
    friend class AsyncConnectionStartThread;

public:
    explicit Session(NvComputer* computer, NvApp& app, StreamingPreferences *preferences = nullptr);
    virtual ~Session();

    Q_INVOKABLE bool initialize(QQuickWindow* qtWindow);
    Q_INVOKABLE void start();
    Q_INVOKABLE void interrupt();
    Q_INVOKABLE void sendFilesToHost(const QList<QUrl>& fileUrls);
    Q_INVOKABLE void finishSdsFilePicker();
    void requestSdsFilePicker();
    static bool requestFocus();
    static void clearPendingFocus();
    Q_PROPERTY(QStringList launchWarnings MEMBER m_LaunchWarnings NOTIFY launchWarningsChanged);
    Q_PROPERTY(QString computerName READ computerName CONSTANT)

    QString computerName() const;

    static
    void getDecoderInfo(SDL_Window* window,
                        bool& isHardwareAccelerated, bool& isFullScreenOnly,
                        bool& isHdrSupported, QSize& maxResolution);

    static Session* get()
    {
        return s_ActiveSession;
    }

    Overlay::OverlayManager& getOverlayManager()
    {
        return m_OverlayManager;
    }

    void flushWindowEvents();
    void postVideoStats(QByteArray stats) { m_PendingOverlays.setStats(std::move(stats)); }

    void setShouldExit(bool quitHostApp = false);

    void notifyStreamResolutionChanged(int width, int height);

    void terminateWithError(const QString& message);

signals:
    void stageStarting(QString stage);

    void stageFailed(QString stage, int errorCode, QString failingPorts);

    void connectionStarted();

    void sdsFilePickerRequested();

    void displayLaunchError(QString text);

    void quitStarting();

    void sessionFinished(int portTestResult);

    // Emitted after sessionFinished() when the session is ready to be destroyed
    void readyForDeletion();

    void launchWarningsChanged();

private:
    void exec();

    void clearStreamSecrets();

    bool startConnectionAsync();

    bool validateLaunch(SDL_Window* testWindow);

    void emitLaunchWarning(QString text);

    bool populateDecoderProperties(SDL_Window* window);

    IAudioRenderer* createAudioRenderer(const POPUS_MULTISTREAM_CONFIGURATION opusConfig);

    bool initializeAudioRenderer();

    bool testAudio(int audioConfiguration);

    int getAudioRendererCapabilities(int audioConfiguration);

    void getWindowDimensions(int& x, int& y,
                             int& width, int& height);

    void getWindowDimensions(int desiredWidth, int desiredHeight, bool onlyPixelPerfect,
                             int& x, int& y,
                             int& width, int& height);

    void toggleFullscreen();

    void focusWindowOnMainThread();

    void notifyMouseEmulationMode(bool enabled);

    void showTransientStatusOverlay(const QString& text, Uint32 durationMs);

    void updateTransientStatusOverlay();

    void updateOptimalWindowDisplayMode();

    enum class DecoderAvailability {
        None,
        Software,
        Hardware
    };

    static
    DecoderAvailability getDecoderAvailability(SDL_Window* window,
                                               StreamingPreferences::VideoDecoderSelection vds,
                                               int videoFormat, int width, int height, int frameRate,
                                               StreamingPreferences::RendererSelection renderer = StreamingPreferences::RS_PROBE_ONLY,
                                               int packedYCoCgRMode = 0,
                                               int logicalWidth = 0,
                                               int logicalHeight = 0);

    static
    bool chooseDecoder(StreamingPreferences::VideoDecoderSelection vds,
                       StreamingPreferences::RendererSelection renderer,
                       SDL_Window* window, int videoFormat, int width, int height,
                       int frameRate, bool enableVsync, bool enableFramePacing,
                       bool testOnly,
                       IVideoDecoder*& chosenDecoder,
                       int packedYCoCgRMode = 0,
                       int logicalWidth = 0,
                       int logicalHeight = 0,
                       bool adaptiveTileRefinement = false,
                       std::shared_ptr<AdaptiveTileInbox> refinementInbox = {},
                       bool losslessMode = false,
                       StreamingPreferences::LosslessDecoderMode losslessDecoderMode = StreamingPreferences::LDM_AUTO,
                       StreamingPreferences::LosslessHashMode losslessHashMode = StreamingPreferences::LHM_CRC32C,
                       const QString& losslessHostAddress = QString(),
                       quint16 losslessHttpsPort = 0,
                       const QSslCertificate& losslessServerCert = QSslCertificate(),
                       const QSslCertificate& losslessClientCert = QSslCertificate(),
                       const QSslKey& losslessClientKey = QSslKey(),
                       bool losslessClientCursor = false);

    static
    void clStageStarting(int stage);

    static
    void clStageFailed(int stage, int errorCode);

    static
    void clConnectionTerminated(int errorCode);

    static
    void clLogMessage(const char* format, ...);

    static
    void clRumble(unsigned short controllerNumber, unsigned short lowFreqMotor, unsigned short highFreqMotor);

    static
    void clConnectionStatusUpdate(int connectionStatus);

    static
    void clSetHdrMode(bool enabled);

    static
    void clRumbleTriggers(uint16_t controllerNumber, uint16_t leftTrigger, uint16_t rightTrigger);

    static
    void clSetMotionEventState(uint16_t controllerNumber, uint8_t motionType, uint16_t reportRateHz);

    static
    void clSetControllerLED(uint16_t controllerNumber, uint8_t r, uint8_t g, uint8_t b);

    static
    void clSetAdaptiveTriggers(uint16_t controllerNumber, uint8_t eventFlags, uint8_t typeLeft, uint8_t typeRight, uint8_t *left, uint8_t *right);

    static
    int arInit(int audioConfiguration,
               const POPUS_MULTISTREAM_CONFIGURATION opusConfig,
               void* arContext, int arFlags);

    static
    void arCleanup();

    static
    void arDecodeAndPlaySample(char* sampleData, int sampleLength);

    static
    int drSetup(int videoFormat, int width, int height, int frameRate, void*, int);

    static
    void drCleanup();

    static
    int drSubmitDecodeUnit(PDECODE_UNIT du);

    StreamingPreferences* m_Preferences;
    StreamingPreferences::VideoDecoderSelection m_VideoDecoderSelection;
    StreamingPreferences::VideoCodecConfig m_VideoCodecConfig;
    StreamingPreferences::RendererSelection m_RendererSelection;
    StreamingPreferences::LosslessDecoderMode m_LosslessDecoderMode;
    bool m_EnableHdr;
    bool m_EnableYUV444;
    bool m_IsFullScreen;
    SupportedVideoFormatList m_SupportedVideoFormats; // Sorted in order of descending priority
    STREAM_CONFIGURATION m_StreamConfig;
    DECODER_RENDERER_CALLBACKS m_VideoCallbacks;
    AUDIO_RENDERER_CALLBACKS m_AudioCallbacks;
    NvComputer* m_Computer;
    NvApp m_App;
    SDL_Window* m_Window;
    IVideoDecoder* m_VideoDecoder;
    SDL_mutex* m_DecoderLock;
    bool m_AudioMuted;
    Uint32 m_FullScreenFlag;
    QQuickWindow* m_QtWindow;
    bool m_HasInitialDisplayOrigin = false;
    QPoint m_InitialDisplayOrigin;
    bool m_UnexpectedTermination;
    SdlInputHandler* m_InputHandler;
    int m_MouseEmulationRefCount;
    PendingStreamOverlays m_PendingOverlays;
    int m_FlushingWindowEventsRef;
    QStringList m_LaunchWarnings;
    bool m_ShouldExit;
    bool m_ForceQuitHostApp;

    bool m_AsyncConnectionSuccess;
    int m_PortTestResults;

    mutable QMutex m_StreamSizeMutex;
    int m_ActiveVideoFormat;
    std::atomic<int> m_ActiveVideoWidth;
    std::atomic<int> m_ActiveVideoHeight;
    int m_ActiveVideoFrameRate;
    Packed444Decision m_Packed444Decision;
    PackedYCoCgRLayout m_Packed444Layout;
    bool m_UsePackedYCoCgRA1;
    AdaptiveRefinementDecision m_AdaptiveRefinementDecision;
    bool m_AdaptiveRefinementActive;
    std::shared_ptr<AdaptiveTileInbox> m_RefinementInbox;

    // secure-desktop-stream: true bit-exact SDLL v1 lossless video mode
    bool m_LosslessModeActive;
    QString m_LosslessHostAddress;
    quint16 m_LosslessHttpsPort;
    QSslCertificate m_LosslessServerCert;
    QSslCertificate m_LosslessClientCert;
    QSslKey m_LosslessClientKey;

    OpusMSDecoder* m_OpusDecoder;
    IAudioRenderer* m_AudioRenderer;
    OPUS_MULTISTREAM_CONFIGURATION m_ActiveAudioConfig;
    OPUS_MULTISTREAM_CONFIGURATION m_OriginalAudioConfig;
    int m_AudioSampleCount;
    Uint32 m_DropAudioEndTime;

    Overlay::OverlayManager m_OverlayManager;

    // secure-desktop-stream: clipboard and file transfer, valid only inside exec()'s SDL loop
    SdsSession* m_Sds = nullptr;
    Sds::FilePickerGate m_SdsFilePicker;
    bool m_DropBatchActive = false;
    QStringList m_PendingDropFiles;
    // secure-desktop-stream: microphone passthrough, alive between connection start and cleanup
    MicSession* m_Mic;
    QByteArray m_TransientOverlayText;
    Uint32 m_TransientOverlayHideAt;

    static CONNECTION_LISTENER_CALLBACKS k_ConnCallbacks;
    static Session* s_ActiveSession;
    static QSemaphore s_ActiveSessionSemaphore;
};
