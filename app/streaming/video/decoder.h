#pragma once

#include <Limelight.h>
#include "SDL_compat.h"
#include "settings/streamingpreferences.h"

#include <QSslCertificate>
#include <QSslKey>
#include <QString>
#include <memory>

class AdaptiveTileInbox;

#define SDL_CODE_FRAME_READY 0

#define MAX_SLICES 4

typedef struct _VIDEO_STATS {
    uint32_t receivedFrames;
    uint32_t decodedFrames;
    uint32_t renderedFrames;
    uint32_t totalFrames;
    uint32_t networkDroppedFrames;
    uint32_t pacerDroppedFrames;
    uint16_t minHostProcessingLatency;         // low-res from RTP
    uint16_t maxHostProcessingLatency;         // low-res from RTP
    uint32_t totalHostProcessingLatency;       // low-res from RTP
    uint32_t framesWithHostProcessingLatency;  // low-res from RTP
    uint64_t totalReassemblyTimeUs;            // high-res (1us)
    uint64_t totalDecodeTimeUs;                // high-res (1us)
    uint64_t totalPacerTimeUs;                 // high-res (1us)
    uint64_t totalRenderTimeUs;                // high-res (1us)
    uint32_t lastRtt;                          // low-res from enet (1ms)
    uint32_t lastRttVariance;                  // low-res from enet (1ms)
    double totalFps;                           // high-res
    double receivedFps;                        // high-res
    double decodedFps;                         // high-res
    double renderedFps;                        // high-res
    double videoMegabitsPerSec;                // current video bitrate in Mbps, not including FEC overhead
    uint64_t measurementStartUs;               // microseconds
} VIDEO_STATS, *PVIDEO_STATS;

typedef struct _DECODER_PARAMETERS {
    SDL_Window* window = nullptr;
    StreamingPreferences::VideoDecoderSelection vds = StreamingPreferences::VDS_AUTO;
    StreamingPreferences::RendererSelection renderer = StreamingPreferences::RS_AUTO;

    int videoFormat = 0;
    int width = 0;
    int height = 0;
    int frameRate = 0;
    bool enableVsync = false;
    bool enableFramePacing = false;
    bool testOnly = false;
    int packedYCoCgRMode = 0;
    int logicalWidth = 0;
    int logicalHeight = 0;
    bool adaptiveTileRefinement = false;
    std::shared_ptr<AdaptiveTileInbox> refinementInbox;

    // secure-desktop-stream: true bit-exact SDLL v1 lossless video mode
    bool losslessMode = false;
    StreamingPreferences::LosslessDecoderMode losslessDecoderMode = StreamingPreferences::LDM_AUTO;
    StreamingPreferences::LosslessHashMode losslessHashMode = StreamingPreferences::LHM_CRC32C;
    QString losslessHostAddress;
    quint16 losslessHttpsPort = 0;
    QSslCertificate losslessServerCert = QSslCertificate();
    QSslCertificate losslessClientCert = QSslCertificate();
    QSslKey losslessClientKey = QSslKey();
    bool losslessClientCursor = false;
} DECODER_PARAMETERS, *PDECODER_PARAMETERS;

#define WINDOW_STATE_CHANGE_SIZE 0x01
#define WINDOW_STATE_CHANGE_DISPLAY 0x02

typedef struct _WINDOW_STATE_CHANGE_INFO {
    SDL_Window* window;
    uint32_t stateChangeFlags;

    // Populated if WINDOW_STATE_CHANGE_SIZE is set
    int width;
    int height;

    // Populated if WINDOW_STATE_CHANGE_DISPLAY is set
    int displayIndex;
} WINDOW_STATE_CHANGE_INFO, *PWINDOW_STATE_CHANGE_INFO;

class IVideoDecoder {
public:
    virtual ~IVideoDecoder() {}
    virtual bool initialize(PDECODER_PARAMETERS params) = 0;
    virtual bool isHardwareAccelerated() = 0;
    virtual bool isAlwaysFullScreen() = 0;
    virtual bool isHdrSupported() = 0;
    virtual int getDecoderCapabilities() = 0;
    virtual int getDecoderColorspace() = 0;
    virtual int getDecoderColorRange() = 0;
    virtual QSize getDecoderMaxResolution() = 0;
    virtual int submitDecodeUnit(PDECODE_UNIT du) = 0;
    virtual void renderFrameOnMainThread() = 0;
    virtual void setHdrMode(bool enabled) = 0;
    virtual bool notifyWindowChanged(PWINDOW_STATE_CHANGE_INFO info) = 0;
};
