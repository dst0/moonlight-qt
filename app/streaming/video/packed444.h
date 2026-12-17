#pragma once

#include <QString>

#include "packed444_layout.h"
#include "settings/streamingpreferences.h"

/**
 * @brief Inputs controlling packed YCoCg-R 4:4:4 negotiation and edge-case resolution.
 */
struct Packed444Inputs
{
    enum class ClientPlatform
    {
        MacOS,
        Windows,
        Linux,
    };

    static constexpr ClientPlatform defaultClientPlatform()
    {
#if defined(Q_OS_DARWIN)
        return ClientPlatform::MacOS;
#elif defined(Q_OS_WIN32)
        return ClientPlatform::Windows;
#else
        return ClientPlatform::Linux;
#endif
    }

    bool enableYUV444 = false;
    bool enableHdr = false;
    StreamingPreferences::VideoCodecConfig videoCodecConfig = StreamingPreferences::VCC_AUTO;
    StreamingPreferences::VideoDecoderSelection videoDecoderSelection = StreamingPreferences::VDS_AUTO;
    StreamingPreferences::RendererSelection rendererSelection = StreamingPreferences::RS_AUTO;
    StreamingPreferences::HostEncoderConfig hostEncoderConfig = StreamingPreferences::HEC_AUTO;
    bool hostEncoderIsSoftware = false;
    bool hostSupportsHwYCoCgR444 = false;
    bool hostNativeYuv444Supported = false;
    int maxPackedW = 8192;
    int maxPackedH = 4352;
    int logicalW = 0;
    int logicalH = 0;
    bool clientPacked444RendererAvailable = false;
    ClientPlatform clientPlatform = defaultClientPlatform();
};

/**
 * @brief Resolved packed YCoCg-R 4:4:4 decision, codec/bitrate overrides, and user-facing warning.
 */
struct Packed444Decision
{
    bool usePackedYCoCgRA1 = false;
    bool forceHevcMain10 = false;
    bool keep444Bitrate = false;
    QString userWarning;
    QString fallbackReason;
};

/**
 * @brief Resolves whether hardware packed YCoCg-R P010 4:4:4 streaming should be used
 *        for the given host capabilities and client settings.
 */
Packed444Decision resolvePacked444Decision(const Packed444Inputs& in);
