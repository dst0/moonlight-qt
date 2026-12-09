#include "streamingpreferences.h"
#include "utils.h"
#include "streaming/audio/miccapture.h"

#include <QSettings>
#include <QTranslator>
#include <QCoreApplication>
#include <QLocale>
#include <QReadWriteLock>
#include <QSet>
#include <QtMath>

#include <QtDebug>

#include <utility>

#define SER_STREAMSETTINGS "streamsettings"
#define SER_WIDTH "width"
#define SER_HEIGHT "height"
#define SER_FPS "fps"
#define SER_BITRATE "bitrate"
#define SER_UNLOCK_BITRATE "unlockbitrate"
#define SER_AUTOADJUSTBITRATE "autoadjustbitrate"
#define SER_FULLSCREEN "fullscreen"
#define SER_VSYNC "vsync"
#define SER_GAMEOPTS "gameopts"
#define SER_HOSTAUDIO "hostaudio"
#define SER_MULTICONT "multicontroller"
#define SER_AUDIOCFG "audiocfg"
#define SER_VIDEOCFG "videocfg"
#define SER_HDR "hdr"
#define SER_YUV444 "yuv444"
#define SER_VIDEODEC "videodec"
#define SER_WINDOWMODE "windowmode"
#define SER_MDNS "mdns"
#define SER_QUITAPPAFTER "quitAppAfter"
#define SER_ABSMOUSEMODE "mouseacceleration"
#define SER_ABSTOUCHMODE "abstouchmode"
#define SER_STARTWINDOWED "startwindowed"
#define SER_FRAMEPACING "framepacing"
#define SER_CONNWARNINGS "connwarnings"
#define SER_CONFWARNINGS "confwarnings"
#define SER_UIDISPLAYMODE "uidisplaymode"
#define SER_SEPARATESTREAMWINDOW "separatestreamwindow"
#define SER_GAMEPADMOUSE "gamepadmouse"
#define SER_DEFAULTVER "defaultver"
#define SER_PACKETSIZE "packetsize"
#define SER_SHOWPERFOVERLAY "showperfoverlay"
#define SER_SWAPMOUSEBUTTONS "swapmousebuttons"
#define SER_SWAPCMDCTRL "swapcmdctrl"
#define SER_SHORTCUTTRANSLATION "shortcuttranslation"
#define SER_HOSTSHORTCUTTRANSLATION "hostshortcuttranslation"
#define SER_HOSTOSOVERRIDES "sdshostosoverrides"
#define SER_SHORTCUTMACMENUSUPPRESS "shortcutmacmenusuppress"
#define SER_SHORTCUTMACCAPTURECMDTAB "shortcutmaccapturecmdtab"
#define SER_SHORTCUTMACCAPTURECMDSPACE "shortcutmaccapturecmdspace"
#define SER_SHORTCUTIGNOREDCONFLICTS "shortcutignoredconflicts"
#define SER_MUTEONFOCUSLOSS "muteonfocusloss"
#define SER_BACKGROUNDGAMEPAD "backgroundgamepad"
#define SER_REVERSESCROLL "reversescroll"
#define SER_SWAPFACEBUTTONS "swapfacebuttons"
#define SER_CAPTURESYSKEYS "capturesyskeys"
#define SER_KEEPAWAKE "keepawake"
// secure-desktop-stream: microphone passthrough
#define SER_MICPASSTHROUGH "micpassthrough"
#define SER_MICECHOCANCEL "micechocancel"
#define SER_LANGUAGE "language"
#define SER_RENDERER "renderer"

// secure-desktop-stream: clipboard and file transfer
#define SER_SDSCLIPBOARD "sdsclipboard"
#define SER_SDSFILETRANSFER "sdsfiletransfer"
#define SER_SDSFILECLIPBOARD "sdsfileclipboard"
#define SER_SDSFILECLIPBOARDHOSTS "sdsfileclipboardhosts"
#define SER_SDSAUTODOWNLOAD "sdsautodownload"
// secure-desktop-stream: host encoder, per-host GPU adapter, and resolution matching
#define SER_SDSHOSTENCODER "sdshostencoder"
#define SER_SDSHOSTENCODEROVERRIDES "sdshostencoderoverrides"
#define SER_SDSHOSTADAPTERS "sdshostadapters"
#define SER_SDSHOSTCAPTUREADAPTERS "sdshostcaptureadapters"
#define SER_SDSHOSTDISPLAYBACKEND "sdshostdisplaybackend"
#define SER_SDSHOSTADAPTIVEREFINEMENT "sdshostadaptiverefinement"
#define SER_SDSHOSTADAPTIVEREFINEMENTTOLERANCE "sdshostadaptiverefinementtolerance"
#define SER_SDSHOSTMATCHRES "sdshostmatchres"
#define SER_SDSHOSTREVERTRES "sdshostrevertres"
#define SER_HOSTGAMEOPTS "hostgameopts"
#define SER_HOSTQUITAPPAFTER "hostquitappafter"
#define SER_HOSTPLAYAUDIO "hostplayaudio"
#define SER_SDSMATCHHOSTRES "sdsmatchhostres"
#define SER_SDSREVERTHOSTRES "sdsreverthostres"
#define SER_SDSLOSSLESSMODE "sdslosslessmode"
#define SER_SDSLOSSLESSDECODER "sdslosslessdecoder"
#define SER_SDSLOSSLESSHASH "sdslosslesshash"
#define SER_SDSLOSSLESSHOSTENC "sdslosslesshostenc"
#define SER_SDSHOSTLOSSLESSOVERRIDES "sdshostlosslessoverrides"
#define SER_HOSTVIDEODEC "hostvideodec"
#define SER_HOSTVIDEOCODEC "hostvideocodec"
#define SER_HOSTRENDERER "hostrenderer"
#define SER_HOSTLOSSLESSDEC "hostlosslessdec"
#define SER_HOSTHDR "hosthdr"
#define SER_HOSTYUV444 "hostyuv444"

#define CURRENT_DEFAULT_VER 2

static StreamingPreferences* s_GlobalPrefs;

Q_GLOBAL_STATIC(QReadWriteLock, s_GlobalPrefsLock)

StreamingPreferences::StreamingPreferences(QQmlEngine *qmlEngine)
    : m_QmlEngine(qmlEngine)
{
    reload();
}

StreamingPreferences* StreamingPreferences::get(QQmlEngine *qmlEngine)
{
    {
        QReadLocker readGuard(s_GlobalPrefsLock);

        // If we have a preference object and it's associated with a QML engine or
        // if the caller didn't specify a QML engine, return the existing object.
        if (s_GlobalPrefs && (s_GlobalPrefs->m_QmlEngine || !qmlEngine)) {
            // The lifetime logic here relies on the QML engine also being a singleton.
            Q_ASSERT(!qmlEngine || s_GlobalPrefs->m_QmlEngine == qmlEngine);
            return s_GlobalPrefs;
        }
    }

    {
        QWriteLocker writeGuard(s_GlobalPrefsLock);

        // If we already have an preference object but the QML engine is now available,
        // associate the QML engine with the preferences.
        if (s_GlobalPrefs) {
            if (!s_GlobalPrefs->m_QmlEngine) {
                s_GlobalPrefs->m_QmlEngine = qmlEngine;
            }
            else {
                // We could reach this codepath if another thread raced with us
                // and created the object while we were outside the pref lock.
                Q_ASSERT(!qmlEngine || s_GlobalPrefs->m_QmlEngine == qmlEngine);
            }
        }
        else {
            s_GlobalPrefs = new StreamingPreferences(qmlEngine);
        }

        return s_GlobalPrefs;
    }
}

void StreamingPreferences::reload()
{
    QSettings settings;

    int defaultVer = settings.value(SER_DEFAULTVER, 0).toInt();

#ifdef Q_OS_DARWIN
    recommendedFullScreenMode = WindowMode::WM_FULLSCREEN_DESKTOP;
#else
    // Wayland doesn't support modesetting, so use fullscreen desktop mode
    // unless we have a slow GPU (which can take advantage of wp_viewporter
    // to reduce GPU load with lower resolution video streams).
    if (WMUtils::isRunningWayland() && !WMUtils::isGpuSlow()) {
        recommendedFullScreenMode = WindowMode::WM_FULLSCREEN_DESKTOP;
    }
    else {
        recommendedFullScreenMode = WindowMode::WM_FULLSCREEN;
    }
#endif

    width = settings.value(SER_WIDTH, 1920).toInt();
    height = settings.value(SER_HEIGHT, 1080).toInt();
    fps = settings.value(SER_FPS, 60).toInt();
    enableYUV444 = settings.value(SER_YUV444, false).toBool();
    bitrateKbps = settings.value(SER_BITRATE, getDefaultBitrate(width, height, fps, enableYUV444)).toInt();
    unlockBitrate = settings.value(SER_UNLOCK_BITRATE, false).toBool();
    autoAdjustBitrate = settings.value(SER_AUTOADJUSTBITRATE, true).toBool();
    enableVsync = settings.value(SER_VSYNC, true).toBool();
    gameOptimizations = settings.value(SER_GAMEOPTS, true).toBool();
    playAudioOnHost = settings.value(SER_HOSTAUDIO, false).toBool();
    multiController = settings.value(SER_MULTICONT, true).toBool();
    enableMdns = settings.value(SER_MDNS, true).toBool();
    quitAppAfter = settings.value(SER_QUITAPPAFTER, false).toBool();
    absoluteMouseMode = settings.value(SER_ABSMOUSEMODE, false).toBool();
    absoluteTouchMode = settings.value(SER_ABSTOUCHMODE, true).toBool();
    framePacing = settings.value(SER_FRAMEPACING, false).toBool();
    connectionWarnings = settings.value(SER_CONNWARNINGS, true).toBool();
    configurationWarnings = settings.value(SER_CONFWARNINGS, true).toBool();
    gamepadMouse = settings.value(SER_GAMEPADMOUSE, true).toBool();
    showPerformanceOverlay = settings.value(SER_SHOWPERFOVERLAY, false).toBool();
    packetSize = settings.value(SER_PACKETSIZE, 0).toInt();
    swapMouseButtons = settings.value(SER_SWAPMOUSEBUTTONS, false).toBool();
    swapCmdCtrl = settings.value(SER_SWAPCMDCTRL, false).toBool();
    if (settings.contains(SER_SHORTCUTTRANSLATION)) {
        int rawStm = settings.value(SER_SHORTCUTTRANSLATION, static_cast<int>(ShortcutTranslationMode::STM_AUTO)).toInt();
        if (rawStm < static_cast<int>(ShortcutTranslationMode::STM_OFF) ||
            rawStm > static_cast<int>(ShortcutTranslationMode::STM_SWAP_CMD_CTRL)) {
            rawStm = static_cast<int>(ShortcutTranslationMode::STM_AUTO);
        }
        shortcutTranslationMode = static_cast<ShortcutTranslationMode>(rawStm);
    }
    else {
        shortcutTranslationMode = swapCmdCtrl
                ? ShortcutTranslationMode::STM_SWAP_CMD_CTRL
                : ShortcutTranslationMode::STM_AUTO;
    }
    hostShortcutTranslationOverrides = settings.value(SER_HOSTSHORTCUTTRANSLATION, QVariantMap()).toMap();
    hostOsOverrides = settings.value(SER_HOSTOSOVERRIDES, QVariantMap()).toMap();
    macMenuShortcutSuppression = settings.value(SER_SHORTCUTMACMENUSUPPRESS, true).toBool();
    macCaptureCmdTab = settings.value(SER_SHORTCUTMACCAPTURECMDTAB, false).toBool();
    macCaptureCmdSpace = settings.value(SER_SHORTCUTMACCAPTURECMDSPACE, false).toBool();
    ignoredShortcutConflicts = settings.value(SER_SHORTCUTIGNOREDCONFLICTS, QVariantMap()).toMap();
    muteOnFocusLoss = settings.value(SER_MUTEONFOCUSLOSS, false).toBool();
    backgroundGamepad = settings.value(SER_BACKGROUNDGAMEPAD, false).toBool();
    reverseScrollDirection = settings.value(SER_REVERSESCROLL, false).toBool();
    swapFaceButtons = settings.value(SER_SWAPFACEBUTTONS, false).toBool();
    keepAwake = settings.value(SER_KEEPAWAKE, true).toBool();
    // secure-desktop-stream: microphone passthrough
    micPassthrough = settings.value(SER_MICPASSTHROUGH, false).toBool();
    micEchoCancellation = settings.value(SER_MICECHOCANCEL, true).toBool();
    enableHdr = settings.value(SER_HDR, false).toBool();
    captureSysKeysMode = static_cast<CaptureSysKeysMode>(settings.value(SER_CAPTURESYSKEYS,
                                                         static_cast<int>(CaptureSysKeysMode::CSK_OFF)).toInt());
    audioConfig = static_cast<AudioConfig>(settings.value(SER_AUDIOCFG,
                                                  static_cast<int>(AudioConfig::AC_STEREO)).toInt());
    videoCodecConfig = static_cast<VideoCodecConfig>(settings.value(SER_VIDEOCFG,
                                                  static_cast<int>(VideoCodecConfig::VCC_AUTO)).toInt());
    videoDecoderSelection = static_cast<VideoDecoderSelection>(settings.value(SER_VIDEODEC,
                                                  static_cast<int>(VideoDecoderSelection::VDS_AUTO)).toInt());
    rendererSelection = static_cast<RendererSelection>(settings.value(SER_RENDERER,
                                                  static_cast<int>(RendererSelection::RS_AUTO)).toInt());
    windowMode = static_cast<WindowMode>(settings.value(SER_WINDOWMODE,
                                                        // Try to load from the old preference value too
                                                        static_cast<int>(settings.value(SER_FULLSCREEN, true).toBool() ?
                                                                             recommendedFullScreenMode : WindowMode::WM_WINDOWED)).toInt());
    uiDisplayMode = static_cast<UIDisplayMode>(settings.value(SER_UIDISPLAYMODE,
                                               static_cast<int>(settings.value(SER_STARTWINDOWED, true).toBool() ? UIDisplayMode::UI_WINDOWED
                                                                                                                 : UIDisplayMode::UI_MAXIMIZED)).toInt());
    separateStreamWindow = settings.value(SER_SEPARATESTREAMWINDOW, true).toBool();
    language = static_cast<Language>(settings.value(SER_LANGUAGE,
                                                    static_cast<int>(Language::LANG_AUTO)).toInt());

    // secure-desktop-stream: clipboard and file transfer
    clipboardSync = settings.value(SER_SDSCLIPBOARD, true).toBool();
    fileTransfer = settings.value(SER_SDSFILETRANSFER, true).toBool();
    fileClipboard = settings.value(SER_SDSFILECLIPBOARD, false).toBool();
    fileClipboardHosts = settings.value(SER_SDSFILECLIPBOARDHOSTS, QStringList()).toStringList();
    autoDownloadOutbox = settings.value(SER_SDSAUTODOWNLOAD, true).toBool();

    // secure-desktop-stream: host encoder, per-host GPU adapter, and resolution matching
    int rawHostEnc = settings.value(SER_SDSHOSTENCODER, static_cast<int>(HostEncoderConfig::HEC_AUTO)).toInt();
    if (rawHostEnc < static_cast<int>(HostEncoderConfig::HEC_AUTO) || rawHostEnc > static_cast<int>(HostEncoderConfig::HEC_SOFTWARE)) {
        rawHostEnc = static_cast<int>(HostEncoderConfig::HEC_AUTO);
    }
    hostEncoderConfig = static_cast<HostEncoderConfig>(rawHostEnc);
    hostEncoderOverrides = settings.value(SER_SDSHOSTENCODEROVERRIDES, QVariantMap()).toMap();
    hostAdapterOverrides = settings.value(SER_SDSHOSTADAPTERS, QVariantMap()).toMap();
    hostCaptureAdapterOverrides = settings.value(SER_SDSHOSTCAPTUREADAPTERS, QVariantMap()).toMap();
    hostDisplayBackendOverrides = settings.value(SER_SDSHOSTDISPLAYBACKEND, QVariantMap()).toMap();
    hostAdaptiveRefinement = settings.value(SER_SDSHOSTADAPTIVEREFINEMENT, QVariantMap()).toMap();
    hostAdaptiveRefinementTolerance = settings.value(SER_SDSHOSTADAPTIVEREFINEMENTTOLERANCE, QVariantMap()).toMap();
    hostMatchResolutionOverrides = settings.value(SER_SDSHOSTMATCHRES, QVariantMap()).toMap();
    hostRevertResolutionOverrides = settings.value(SER_SDSHOSTREVERTRES, QVariantMap()).toMap();
    hostGameOptimizationsOverrides = settings.value(SER_HOSTGAMEOPTS, QVariantMap()).toMap();
    hostQuitAppAfterOverrides = settings.value(SER_HOSTQUITAPPAFTER, QVariantMap()).toMap();
    hostPlayAudioOverrides = settings.value(SER_HOSTPLAYAUDIO, QVariantMap()).toMap();
    matchHostResolution = settings.value(SER_SDSMATCHHOSTRES, false).toBool();
    revertHostResolution = settings.value(SER_SDSREVERTHOSTRES, false).toBool();

    // secure-desktop-stream: true bit-exact SDLL v1 lossless video mode
    enableLosslessMode = settings.value(SER_SDSLOSSLESSMODE, false).toBool();
    int rawLosslessDec = settings.value(SER_SDSLOSSLESSDECODER, static_cast<int>(LosslessDecoderMode::LDM_AUTO)).toInt();
    if (rawLosslessDec < static_cast<int>(LosslessDecoderMode::LDM_AUTO) || rawLosslessDec > static_cast<int>(LosslessDecoderMode::LDM_CPU)) {
        rawLosslessDec = static_cast<int>(LosslessDecoderMode::LDM_AUTO);
    }
    losslessDecoderMode = static_cast<LosslessDecoderMode>(rawLosslessDec);
    int rawLosslessHash = settings.value(SER_SDSLOSSLESSHASH, static_cast<int>(LosslessHashMode::LHM_CRC32C)).toInt();
    if (rawLosslessHash < static_cast<int>(LosslessHashMode::LHM_CRC32C) || rawLosslessHash > static_cast<int>(LosslessHashMode::LHM_OFF)) {
        rawLosslessHash = static_cast<int>(LosslessHashMode::LHM_CRC32C);
    }
    losslessHashMode = static_cast<LosslessHashMode>(rawLosslessHash);
    int rawLosslessHostEnc = settings.value(SER_SDSLOSSLESSHOSTENC, static_cast<int>(LosslessHostEncoderMode::LHEM_AUTO)).toInt();
    if (rawLosslessHostEnc < static_cast<int>(LosslessHostEncoderMode::LHEM_AUTO) || rawLosslessHostEnc > static_cast<int>(LosslessHostEncoderMode::LHEM_CPU)) {
        rawLosslessHostEnc = static_cast<int>(LosslessHostEncoderMode::LHEM_AUTO);
    }
    losslessHostEncoderMode = static_cast<LosslessHostEncoderMode>(rawLosslessHostEnc);
    hostLosslessModeOverrides = settings.value(SER_SDSHOSTLOSSLESSOVERRIDES, QVariantMap()).toMap();
    hostVideoDecoderOverrides = settings.value(SER_HOSTVIDEODEC, QVariantMap()).toMap();
    hostVideoCodecOverrides = settings.value(SER_HOSTVIDEOCODEC, QVariantMap()).toMap();
    hostRendererOverrides = settings.value(SER_HOSTRENDERER, QVariantMap()).toMap();
    hostLosslessDecoderOverrides = settings.value(SER_HOSTLOSSLESSDEC, QVariantMap()).toMap();
    hostHdrOverrides = settings.value(SER_HOSTHDR, QVariantMap()).toMap();
    hostYuv444Overrides = settings.value(SER_HOSTYUV444, QVariantMap()).toMap();


    // Perform default settings updates as required based on last default version
    if (defaultVer < 1) {
#ifdef Q_OS_DARWIN
        // Update window mode setting on macOS from full-screen (old default) to borderless windowed (new default)
        if (windowMode == WindowMode::WM_FULLSCREEN) {
            windowMode = WindowMode::WM_FULLSCREEN_DESKTOP;
        }
#endif
    }
    if (defaultVer < 2) {
        if (windowMode == WindowMode::WM_FULLSCREEN && WMUtils::isRunningWayland()) {
            windowMode = WindowMode::WM_FULLSCREEN_DESKTOP;
        }
    }

    // Fixup VCC value to the new settings format with codec and HDR separate
    if (videoCodecConfig == VCC_FORCE_HEVC_HDR_DEPRECATED) {
        videoCodecConfig = VCC_AUTO;
        enableHdr = true;
    }

    notifyPerPcOverridesChanged();
}

void StreamingPreferences::notifyPerPcOverridesChanged()
{
    ++m_PerPcOverridesRevision;
    emit perPcOverridesChanged();
}

bool StreamingPreferences::retranslate()
{
    static QTranslator* translator = nullptr;

#if QT_VERSION < QT_VERSION_CHECK(5, 10, 0)
    if (m_QmlEngine != nullptr) {
        // Dynamic retranslation is not supported until Qt 5.10
        return false;
    }
#endif

    QTranslator* newTranslator = new QTranslator();
    QString languageSuffix = getSuffixFromLanguage(language);

    // Remove the old translator, even if we can't load a new one.
    // Otherwise we'll be stuck with the old translated values instead
    // of defaulting to English.
    if (translator != nullptr) {
        QCoreApplication::removeTranslator(translator);
        delete translator;
        translator = nullptr;
    }

    if (newTranslator->load(QString(":/languages/qml_") + languageSuffix)) {
        qInfo() << "Successfully loaded translation for" << languageSuffix;

        translator = newTranslator;
        QCoreApplication::installTranslator(translator);
    }
    else {
        qInfo() << "No translation available for" << languageSuffix;
        delete newTranslator;
    }

    if (m_QmlEngine != nullptr) {
#if QT_VERSION >= QT_VERSION_CHECK(5, 10, 0)
        // This is a dynamic retranslation from the settings page.
        // We have to kick the QML engine into reloading our text.
        m_QmlEngine->retranslate();
#else
        // Unreachable below Qt 5.10 due to the check above
        Q_ASSERT(false);
#endif
    }
    else {
        // This is a translation from a non-QML context, which means
        // it is probably app startup. There's nothing to refresh.
    }

    return true;
}

QString StreamingPreferences::getSuffixFromLanguage(StreamingPreferences::Language lang)
{
    switch (lang)
    {
    case LANG_DE:
        return "de";
    case LANG_EN:
        return "en";
    case LANG_FR:
        return "fr";
    case LANG_ZH_CN:
        return "zh_CN";
    case LANG_NB_NO:
        return "nb_NO";
    case LANG_RU:
        return "ru";
    case LANG_ES:
        return "es";
    case LANG_JA:
        return "ja";
    case LANG_VI:
        return "vi";
    case LANG_TH:
        return "th";
    case LANG_KO:
        return "ko";
    case LANG_HU:
        return "hu";
    case LANG_NL:
        return "nl";
    case LANG_SV:
        return "sv";
    case LANG_TR:
        return "tr";
    case LANG_UK:
        return "uk";
    case LANG_ZH_TW:
        return "zh_TW";
    case LANG_PT:
        return "pt";
    case LANG_PT_BR:
        return "pt_BR";
    case LANG_EL:
        return "el";
    case LANG_IT:
        return "it";
    case LANG_HI:
        return "hi";
    case LANG_PL:
        return "pl";
    case LANG_CS:
        return "cs";
    case LANG_HE:
        return "he";
    case LANG_CKB:
        return "ckb";
    case LANG_LT:
        return "lt";
    case LANG_ET:
        return "et";
    case LANG_BG:
        return "bg";
    case LANG_EO:
        return "eo";
    case LANG_TA:
        return "ta";
    case LANG_AUTO:
    default:
        return QLocale::system().name();
    }
}

void StreamingPreferences::save()
{
    QSettings settings;

    settings.setValue(SER_WIDTH, width);
    settings.setValue(SER_HEIGHT, height);
    settings.setValue(SER_FPS, fps);
    settings.setValue(SER_BITRATE, bitrateKbps);
    settings.setValue(SER_UNLOCK_BITRATE, unlockBitrate);
    settings.setValue(SER_AUTOADJUSTBITRATE, autoAdjustBitrate);
    settings.setValue(SER_VSYNC, enableVsync);
    settings.setValue(SER_GAMEOPTS, gameOptimizations);
    settings.setValue(SER_HOSTAUDIO, playAudioOnHost);
    settings.setValue(SER_MULTICONT, multiController);
    settings.setValue(SER_MDNS, enableMdns);
    settings.setValue(SER_QUITAPPAFTER, quitAppAfter);
    settings.setValue(SER_ABSMOUSEMODE, absoluteMouseMode);
    settings.setValue(SER_ABSTOUCHMODE, absoluteTouchMode);
    settings.setValue(SER_FRAMEPACING, framePacing);
    settings.setValue(SER_CONNWARNINGS, connectionWarnings);
    settings.setValue(SER_CONFWARNINGS, configurationWarnings);
    settings.setValue(SER_GAMEPADMOUSE, gamepadMouse);
    settings.setValue(SER_PACKETSIZE, packetSize);
    settings.setValue(SER_SHOWPERFOVERLAY, showPerformanceOverlay);
    // secure-desktop-stream: microphone passthrough
    settings.setValue(SER_MICPASSTHROUGH, micPassthrough);
    settings.setValue(SER_MICECHOCANCEL, micEchoCancellation);
    settings.setValue(SER_AUDIOCFG, static_cast<int>(audioConfig));
    settings.setValue(SER_HDR, enableHdr);
    settings.setValue(SER_YUV444, enableYUV444);
    settings.setValue(SER_VIDEOCFG, static_cast<int>(videoCodecConfig));
    settings.setValue(SER_VIDEODEC, static_cast<int>(videoDecoderSelection));
    settings.setValue(SER_RENDERER, static_cast<int>(rendererSelection));
    settings.setValue(SER_WINDOWMODE, static_cast<int>(windowMode));
    settings.setValue(SER_UIDISPLAYMODE, static_cast<int>(uiDisplayMode));
    settings.setValue(SER_SEPARATESTREAMWINDOW, separateStreamWindow);
    settings.setValue(SER_LANGUAGE, static_cast<int>(language));
    settings.setValue(SER_DEFAULTVER, CURRENT_DEFAULT_VER);
    settings.setValue(SER_SWAPMOUSEBUTTONS, swapMouseButtons);
    settings.setValue(SER_SWAPCMDCTRL, swapCmdCtrl);
    settings.setValue(SER_SHORTCUTTRANSLATION, static_cast<int>(shortcutTranslationMode));
    settings.setValue(SER_HOSTSHORTCUTTRANSLATION, hostShortcutTranslationOverrides);
    settings.setValue(SER_HOSTOSOVERRIDES, hostOsOverrides);
    settings.setValue(SER_SHORTCUTMACMENUSUPPRESS, macMenuShortcutSuppression);
    settings.setValue(SER_SHORTCUTMACCAPTURECMDTAB, macCaptureCmdTab);
    settings.setValue(SER_SHORTCUTMACCAPTURECMDSPACE, macCaptureCmdSpace);
    settings.setValue(SER_SHORTCUTIGNOREDCONFLICTS, ignoredShortcutConflicts);
    settings.setValue(SER_MUTEONFOCUSLOSS, muteOnFocusLoss);
    settings.setValue(SER_BACKGROUNDGAMEPAD, backgroundGamepad);
    settings.setValue(SER_REVERSESCROLL, reverseScrollDirection);
    settings.setValue(SER_SWAPFACEBUTTONS, swapFaceButtons);
    settings.setValue(SER_CAPTURESYSKEYS, captureSysKeysMode);
    settings.setValue(SER_KEEPAWAKE, keepAwake);

    // secure-desktop-stream: clipboard and file transfer
    settings.setValue(SER_SDSCLIPBOARD, clipboardSync);
    settings.setValue(SER_SDSFILETRANSFER, fileTransfer);
    settings.setValue(SER_SDSFILECLIPBOARD, fileClipboard);
    settings.setValue(SER_SDSFILECLIPBOARDHOSTS, fileClipboardHosts);
    settings.setValue(SER_SDSAUTODOWNLOAD, autoDownloadOutbox);

    // secure-desktop-stream: host encoder, per-host GPU adapter, and resolution matching
    settings.setValue(SER_SDSHOSTENCODER, static_cast<int>(hostEncoderConfig));
    settings.setValue(SER_SDSHOSTENCODEROVERRIDES, hostEncoderOverrides);
    settings.setValue(SER_SDSHOSTADAPTERS, hostAdapterOverrides);
    settings.setValue(SER_SDSHOSTCAPTUREADAPTERS, hostCaptureAdapterOverrides);
    settings.setValue(SER_SDSHOSTDISPLAYBACKEND, hostDisplayBackendOverrides);
    settings.setValue(SER_SDSHOSTADAPTIVEREFINEMENT, hostAdaptiveRefinement);
    settings.setValue(SER_SDSHOSTADAPTIVEREFINEMENTTOLERANCE, hostAdaptiveRefinementTolerance);
    settings.setValue(SER_SDSHOSTMATCHRES, hostMatchResolutionOverrides);
    settings.setValue(SER_SDSHOSTREVERTRES, hostRevertResolutionOverrides);
    settings.setValue(SER_HOSTGAMEOPTS, hostGameOptimizationsOverrides);
    settings.setValue(SER_HOSTQUITAPPAFTER, hostQuitAppAfterOverrides);
    settings.setValue(SER_HOSTPLAYAUDIO, hostPlayAudioOverrides);
    settings.setValue(SER_SDSMATCHHOSTRES, matchHostResolution);
    settings.setValue(SER_SDSREVERTHOSTRES, revertHostResolution);

    // secure-desktop-stream: true bit-exact SDLL v1 lossless video mode
    settings.setValue(SER_SDSLOSSLESSMODE, enableLosslessMode);
    settings.setValue(SER_SDSLOSSLESSDECODER, static_cast<int>(losslessDecoderMode));
    settings.setValue(SER_SDSLOSSLESSHASH, static_cast<int>(losslessHashMode));
    settings.setValue(SER_SDSLOSSLESSHOSTENC, static_cast<int>(losslessHostEncoderMode));
    settings.setValue(SER_SDSHOSTLOSSLESSOVERRIDES, hostLosslessModeOverrides);
    settings.setValue(SER_HOSTVIDEODEC, hostVideoDecoderOverrides);
    settings.setValue(SER_HOSTVIDEOCODEC, hostVideoCodecOverrides);
    settings.setValue(SER_HOSTRENDERER, hostRendererOverrides);
    settings.setValue(SER_HOSTLOSSLESSDEC, hostLosslessDecoderOverrides);
    settings.setValue(SER_HOSTHDR, hostHdrOverrides);
    settings.setValue(SER_HOSTYUV444, hostYuv444Overrides);
}

namespace {
QString lookupPerHostOverride(const QVariantMap& map, const QString& fingerprint)
{
    if (fingerprint.isEmpty()) {
        return QString();
    }
    return map.value(fingerprint).toString();
}

bool updatePerHostOverride(QVariantMap& map, const QString& fingerprint, const QString& adapterId)
{
    if (fingerprint.isEmpty()) {
        return false;
    }
    QString trimmed = adapterId.trimmed();
    if (trimmed.isEmpty()) {
        if (!map.contains(fingerprint)) {
            return false;
        }
        map.remove(fingerprint);
        return true;
    }
    if (map.value(fingerprint).toString() == trimmed) {
        return false;
    }
    map.insert(fingerprint, trimmed);
    return true;
}

int lookupBoolOverrideState(const QVariantMap& map, const QString& fingerprint)
{
    if (fingerprint.isEmpty() || !map.contains(fingerprint)) {
        return -1;
    }
    return map.value(fingerprint).toBool() ? 1 : 0;
}

bool resolveBoolOverride(const QVariantMap& map, const QString& fingerprint, bool globalDefault)
{
    if (!fingerprint.isEmpty() && map.contains(fingerprint)) {
        return map.value(fingerprint).toBool();
    }
    return globalDefault;
}

bool updateBoolOverrideState(QVariantMap& map, const QString& fingerprint, int state)
{
    if (fingerprint.isEmpty()) {
        return false;
    }
    if (state < 0) {
        if (!map.contains(fingerprint)) {
            return false;
        }
        map.remove(fingerprint);
        return true;
    }
    const bool value = (state > 0);
    if (map.contains(fingerprint) && map.value(fingerprint).toBool() == value) {
        return false;
    }
    map.insert(fingerprint, value);
    return true;
}

template <typename Validator>
int lookupEnumOverrideState(const QVariantMap& map, const QString& fingerprint, Validator isValid)
{
    if (fingerprint.isEmpty() || !map.contains(fingerprint)) {
        return -1;
    }
    bool ok = false;
    const int value = map.value(fingerprint).toInt(&ok);
    return (ok && isValid(value)) ? value : -1;
}

template <typename Validator>
bool updateEnumOverrideState(QVariantMap& map, const QString& fingerprint, int state, int fallbackValue, Validator isValid)
{
    if (fingerprint.isEmpty()) {
        return false;
    }
    if (state < 0) {
        if (!map.contains(fingerprint)) {
            return false;
        }
        map.remove(fingerprint);
        return true;
    }
    const int normalized = isValid(state) ? state : fallbackValue;
    if (map.contains(fingerprint)) {
        bool ok = false;
        if (map.value(fingerprint).toInt(&ok) == normalized && ok) {
            return false;
        }
    }
    map.insert(fingerprint, normalized);
    return true;
}

template <typename EnumType, typename Validator>
EnumType resolveEnumOverride(const QVariantMap& map, const QString& fingerprint, EnumType globalDefault, Validator isValid)
{
    const int state = lookupEnumOverrideState(map, fingerprint, isValid);
    return state >= 0 ? static_cast<EnumType>(state) : globalDefault;
}

bool isValidVideoDecoder(int value)
{
    return value >= static_cast<int>(StreamingPreferences::VDS_AUTO) &&
           value <= static_cast<int>(StreamingPreferences::VDS_FORCE_SOFTWARE);
}

bool isValidVideoCodec(int value)
{
    return value == static_cast<int>(StreamingPreferences::VCC_AUTO) ||
           value == static_cast<int>(StreamingPreferences::VCC_FORCE_H264) ||
           value == static_cast<int>(StreamingPreferences::VCC_FORCE_HEVC) ||
           value == static_cast<int>(StreamingPreferences::VCC_FORCE_AV1);
}

bool isValidRenderer(int value)
{
    return value >= static_cast<int>(StreamingPreferences::RS_AUTO) &&
           value <= static_cast<int>(StreamingPreferences::RS_AVSBDL);
}

bool isValidLosslessDecoder(int value)
{
    return value >= static_cast<int>(StreamingPreferences::LDM_AUTO) &&
           value <= static_cast<int>(StreamingPreferences::LDM_CPU);
}
} // namespace

StreamingPreferences::HostEncoderConfig StreamingPreferences::hostEncoderForHost(const QString& fingerprint) const
{
    if (!fingerprint.isEmpty() && hostEncoderOverrides.contains(fingerprint)) {
        int raw = hostEncoderOverrides.value(fingerprint).toInt();
        if (raw >= static_cast<int>(HEC_AUTO) && raw <= static_cast<int>(HEC_SOFTWARE)) {
            return static_cast<HostEncoderConfig>(raw);
        }
        return HEC_AUTO;
    }
    return hostEncoderConfig;
}

void StreamingPreferences::setHostEncoderForHost(const QString& fingerprint, HostEncoderConfig config)
{
    if (fingerprint.isEmpty()) {
        return;
    }
    int clamped = static_cast<int>(config);
    if (clamped < static_cast<int>(HEC_AUTO) || clamped > static_cast<int>(HEC_SOFTWARE)) {
        clamped = static_cast<int>(HEC_AUTO);
    }
    // Remove key when matching default HEC_AUTO unless global legacy config differs
    if (clamped == static_cast<int>(HEC_AUTO) && hostEncoderConfig == HEC_AUTO) {
        if (!hostEncoderOverrides.contains(fingerprint)) {
            return;
        }
        hostEncoderOverrides.remove(fingerprint);
        emit hostEncoderOverridesChanged();
        notifyPerPcOverridesChanged();
        return;
    }
    if (hostEncoderOverrides.contains(fingerprint) && hostEncoderOverrides.value(fingerprint).toInt() == clamped) {
        return;
    }
    hostEncoderOverrides.insert(fingerprint, clamped);
    emit hostEncoderOverridesChanged();
    notifyPerPcOverridesChanged();
}

QString StreamingPreferences::hostAdapterOverride(const QString& fingerprint) const
{
    return lookupPerHostOverride(hostAdapterOverrides, fingerprint);
}

void StreamingPreferences::setHostAdapterOverride(const QString& fingerprint, const QString& adapterId)
{
    if (updatePerHostOverride(hostAdapterOverrides, fingerprint, adapterId)) {
        emit hostAdapterOverridesChanged();
        notifyPerPcOverridesChanged();
    }
}

QString StreamingPreferences::hostCaptureAdapterOverride(const QString& fingerprint) const
{
    return lookupPerHostOverride(hostCaptureAdapterOverrides, fingerprint);
}

void StreamingPreferences::setHostCaptureAdapterOverride(const QString& fingerprint, const QString& adapterId)
{
    if (updatePerHostOverride(hostCaptureAdapterOverrides, fingerprint, adapterId)) {
        emit hostCaptureAdapterOverridesChanged();
        notifyPerPcOverridesChanged();
    }
}

QString StreamingPreferences::hostDisplayBackendOverride(const QString& fingerprint) const
{
    const QString value = lookupPerHostOverride(hostDisplayBackendOverrides, fingerprint).trimmed().toLower();
    if (value == QLatin1String("wayland") || value == QLatin1String("x11")) {
        return value;
    }
    return QString();
}

void StreamingPreferences::setHostDisplayBackendOverride(const QString& fingerprint, const QString& backend)
{
    const QString trimmed = backend.trimmed().toLower();
    const QString normalized = (trimmed == QLatin1String("wayland") || trimmed == QLatin1String("x11"))
            ? trimmed
            : QString();
    if (updatePerHostOverride(hostDisplayBackendOverrides, fingerprint, normalized)) {
        emit hostDisplayBackendOverridesChanged();
        notifyPerPcOverridesChanged();
    }
}

bool StreamingPreferences::adaptiveRefinementForHost(const QString& fingerprint) const
{
    if (fingerprint.isEmpty()) {
        return false;
    }
    return hostAdaptiveRefinement.value(fingerprint, false).toBool();
}

void StreamingPreferences::setAdaptiveRefinementForHost(const QString& fingerprint, bool enabled)
{
    if (fingerprint.isEmpty()) {
        return;
    }
    if (!enabled) {
        if (!hostAdaptiveRefinement.contains(fingerprint)) {
            return;
        }
        hostAdaptiveRefinement.remove(fingerprint);
        emit hostAdaptiveRefinementChanged();
        notifyPerPcOverridesChanged();
        return;
    }
    if (hostAdaptiveRefinement.value(fingerprint, false).toBool()) {
        return;
    }
    hostAdaptiveRefinement.insert(fingerprint, true);
    emit hostAdaptiveRefinementChanged();
    notifyPerPcOverridesChanged();
}

int StreamingPreferences::adaptiveRefinementToleranceForHost(const QString& fingerprint) const
{
    if (fingerprint.isEmpty() || !hostAdaptiveRefinementTolerance.contains(fingerprint)) {
        return 4;
    }
    bool ok = false;
    const int val = hostAdaptiveRefinementTolerance.value(fingerprint).toInt(&ok);
    if (!ok) {
        return 4;
    }
    return qBound(0, val, 10);
}

void StreamingPreferences::setAdaptiveRefinementToleranceForHost(const QString& fingerprint, int percent)
{
    if (fingerprint.isEmpty()) {
        return;
    }
    const int clamped = qBound(0, percent, 10);
    if (clamped == 4) {
        if (!hostAdaptiveRefinementTolerance.contains(fingerprint)) {
            return;
        }
        hostAdaptiveRefinementTolerance.remove(fingerprint);
        emit hostAdaptiveRefinementToleranceChanged();
        notifyPerPcOverridesChanged();
        return;
    }
    if (hostAdaptiveRefinementTolerance.contains(fingerprint)) {
        bool ok = false;
        const int existing = hostAdaptiveRefinementTolerance.value(fingerprint).toInt(&ok);
        if (ok && existing == clamped) {
            return;
        }
    }
    hostAdaptiveRefinementTolerance.insert(fingerprint, clamped);
    emit hostAdaptiveRefinementToleranceChanged();
    notifyPerPcOverridesChanged();
}

int StreamingPreferences::adaptiveRefinementThresholdFromPercent(int percent)
{
    const int clamped = qBound(0, percent, 10);
    return (clamped * 255 + 50) / 100;
}

int StreamingPreferences::matchHostResolutionOverrideState(const QString& fingerprint) const
{
    return lookupBoolOverrideState(hostMatchResolutionOverrides, fingerprint);
}

void StreamingPreferences::setMatchHostResolutionOverride(const QString& fingerprint, int state)
{
    if (updateBoolOverrideState(hostMatchResolutionOverrides, fingerprint, state)) {
        emit hostMatchResolutionOverridesChanged();
        notifyPerPcOverridesChanged();
    }
}

bool StreamingPreferences::matchHostResolutionForHost(const QString& fingerprint) const
{
    return resolveBoolOverride(hostMatchResolutionOverrides, fingerprint, matchHostResolution);
}

bool StreamingPreferences::effectiveMatchHostResolutionForHost(const QString& fingerprint) const
{
#ifdef Q_OS_DARWIN
    if (!fingerprint.isEmpty() && effectiveVideoModeForHost(fingerprint) == VM_ADAPTIVE_REFINEMENT) {
        return true;
    }
#endif
    return matchHostResolutionForHost(fingerprint);
}

int StreamingPreferences::revertHostResolutionOverrideState(const QString& fingerprint) const
{
    return lookupBoolOverrideState(hostRevertResolutionOverrides, fingerprint);
}

void StreamingPreferences::setRevertHostResolutionOverride(const QString& fingerprint, int state)
{
    if (updateBoolOverrideState(hostRevertResolutionOverrides, fingerprint, state)) {
        emit hostRevertResolutionOverridesChanged();
        notifyPerPcOverridesChanged();
    }
}

bool StreamingPreferences::revertHostResolutionForHost(const QString& fingerprint) const
{
    return resolveBoolOverride(hostRevertResolutionOverrides, fingerprint, revertHostResolution);
}

bool StreamingPreferences::effectiveRevertHostResolutionForHost(const QString& fingerprint) const
{
    if (matchHostResolutionForHost(fingerprint)) {
        return revertHostResolutionForHost(fingerprint);
    }
#ifdef Q_OS_DARWIN
    if (!fingerprint.isEmpty() && effectiveVideoModeForHost(fingerprint) == VM_ADAPTIVE_REFINEMENT) {
        return true;
    }
#endif
    return false;
}

int StreamingPreferences::gameOptimizationsOverrideState(const QString& fingerprint) const
{
    return lookupBoolOverrideState(hostGameOptimizationsOverrides, fingerprint);
}

void StreamingPreferences::setGameOptimizationsOverride(const QString& fingerprint, int state)
{
    if (updateBoolOverrideState(hostGameOptimizationsOverrides, fingerprint, state)) {
        emit hostGameOptimizationsOverridesChanged();
        notifyPerPcOverridesChanged();
    }
}

bool StreamingPreferences::gameOptimizationsForHost(const QString& fingerprint) const
{
    return resolveBoolOverride(hostGameOptimizationsOverrides, fingerprint, gameOptimizations);
}

int StreamingPreferences::quitAppAfterOverrideState(const QString& fingerprint) const
{
    return lookupBoolOverrideState(hostQuitAppAfterOverrides, fingerprint);
}

void StreamingPreferences::setQuitAppAfterOverride(const QString& fingerprint, int state)
{
    if (updateBoolOverrideState(hostQuitAppAfterOverrides, fingerprint, state)) {
        emit hostQuitAppAfterOverridesChanged();
        notifyPerPcOverridesChanged();
    }
}

bool StreamingPreferences::quitAppAfterForHost(const QString& fingerprint) const
{
    return resolveBoolOverride(hostQuitAppAfterOverrides, fingerprint, quitAppAfter);
}

int StreamingPreferences::playAudioOnHostOverrideState(const QString& fingerprint) const
{
    return lookupBoolOverrideState(hostPlayAudioOverrides, fingerprint);
}

void StreamingPreferences::setPlayAudioOnHostOverride(const QString& fingerprint, int state)
{
    if (updateBoolOverrideState(hostPlayAudioOverrides, fingerprint, state)) {
        emit hostPlayAudioOverridesChanged();
        notifyPerPcOverridesChanged();
    }
}

bool StreamingPreferences::playAudioOnHostForHost(const QString& fingerprint) const
{
    return resolveBoolOverride(hostPlayAudioOverrides, fingerprint, playAudioOnHost);
}

bool StreamingPreferences::clearHostOverrides(const QString& fingerprint)
{
    if (fingerprint.isEmpty()) {
        return false;
    }
    bool changed = false;
    auto removeMapEntry = [&fingerprint, &changed](QVariantMap& map, auto signalFn) {
        if (map.remove(fingerprint) > 0) {
            signalFn();
            changed = true;
        }
    };
    removeMapEntry(hostEncoderOverrides, [this]() { emit hostEncoderOverridesChanged(); });
    removeMapEntry(hostAdapterOverrides, [this]() { emit hostAdapterOverridesChanged(); });
    removeMapEntry(hostCaptureAdapterOverrides, [this]() { emit hostCaptureAdapterOverridesChanged(); });
    removeMapEntry(hostDisplayBackendOverrides, [this]() { emit hostDisplayBackendOverridesChanged(); });
    removeMapEntry(hostAdaptiveRefinement, [this]() { emit hostAdaptiveRefinementChanged(); });
    removeMapEntry(hostAdaptiveRefinementTolerance, [this]() { emit hostAdaptiveRefinementToleranceChanged(); });
    removeMapEntry(hostMatchResolutionOverrides, [this]() { emit hostMatchResolutionOverridesChanged(); });
    removeMapEntry(hostRevertResolutionOverrides, [this]() { emit hostRevertResolutionOverridesChanged(); });
    removeMapEntry(hostGameOptimizationsOverrides, [this]() { emit hostGameOptimizationsOverridesChanged(); });
    removeMapEntry(hostQuitAppAfterOverrides, [this]() { emit hostQuitAppAfterOverridesChanged(); });
    removeMapEntry(hostPlayAudioOverrides, [this]() { emit hostPlayAudioOverridesChanged(); });
    removeMapEntry(hostLosslessModeOverrides, [this]() { emit hostLosslessModeOverridesChanged(); });
    removeMapEntry(hostVideoDecoderOverrides, [this]() { emit hostVideoDecoderOverridesChanged(); });
    removeMapEntry(hostVideoCodecOverrides, [this]() { emit hostVideoCodecOverridesChanged(); });
    removeMapEntry(hostRendererOverrides, [this]() { emit hostRendererOverridesChanged(); });
    removeMapEntry(hostLosslessDecoderOverrides, [this]() { emit hostLosslessDecoderOverridesChanged(); });
    removeMapEntry(hostHdrOverrides, [this]() { emit hostHdrOverridesChanged(); });
    removeMapEntry(hostYuv444Overrides, [this]() { emit hostYuv444OverridesChanged(); });
    removeMapEntry(hostShortcutTranslationOverrides, [this]() { emit hostShortcutTranslationOverridesChanged(); });
    removeMapEntry(hostOsOverrides, [this]() { emit hostOsOverridesChanged(); });
    if (changed) {
        notifyPerPcOverridesChanged();
    }
    return changed;
}

int StreamingPreferences::losslessModeOverrideState(const QString& fingerprint) const
{
    return lookupBoolOverrideState(hostLosslessModeOverrides, fingerprint);
}

void StreamingPreferences::setLosslessModeOverride(const QString& fingerprint, int state)
{
    if (updateBoolOverrideState(hostLosslessModeOverrides, fingerprint, state)) {
        emit hostLosslessModeOverridesChanged();
        notifyPerPcOverridesChanged();
    }
}

bool StreamingPreferences::losslessModeForHost(const QString& fingerprint) const
{
    return resolveBoolOverride(hostLosslessModeOverrides, fingerprint, enableLosslessMode);
}

int StreamingPreferences::videoDecoderOverrideState(const QString& fingerprint) const
{
    return lookupEnumOverrideState(hostVideoDecoderOverrides, fingerprint, isValidVideoDecoder);
}

void StreamingPreferences::setVideoDecoderOverride(const QString& fingerprint, int state)
{
    if (updateEnumOverrideState(hostVideoDecoderOverrides, fingerprint, state, static_cast<int>(VDS_AUTO), isValidVideoDecoder)) {
        emit hostVideoDecoderOverridesChanged();
        notifyPerPcOverridesChanged();
    }
}

StreamingPreferences::VideoDecoderSelection StreamingPreferences::videoDecoderForHost(const QString& fingerprint) const
{
    return resolveEnumOverride(hostVideoDecoderOverrides, fingerprint, videoDecoderSelection, isValidVideoDecoder);
}

int StreamingPreferences::videoCodecOverrideState(const QString& fingerprint) const
{
    return lookupEnumOverrideState(hostVideoCodecOverrides, fingerprint, isValidVideoCodec);
}

void StreamingPreferences::setVideoCodecOverride(const QString& fingerprint, int state)
{
    if (updateEnumOverrideState(hostVideoCodecOverrides, fingerprint, state, static_cast<int>(VCC_AUTO), isValidVideoCodec)) {
        emit hostVideoCodecOverridesChanged();
        notifyPerPcOverridesChanged();
    }
}

StreamingPreferences::VideoCodecConfig StreamingPreferences::videoCodecForHost(const QString& fingerprint) const
{
    return resolveEnumOverride(hostVideoCodecOverrides, fingerprint, videoCodecConfig, isValidVideoCodec);
}

int StreamingPreferences::rendererOverrideState(const QString& fingerprint) const
{
    return lookupEnumOverrideState(hostRendererOverrides, fingerprint, isValidRenderer);
}

void StreamingPreferences::setRendererOverride(const QString& fingerprint, int state)
{
    if (updateEnumOverrideState(hostRendererOverrides, fingerprint, state, static_cast<int>(RS_AUTO), isValidRenderer)) {
        emit hostRendererOverridesChanged();
        notifyPerPcOverridesChanged();
    }
}

StreamingPreferences::RendererSelection StreamingPreferences::rendererForHost(const QString& fingerprint) const
{
    return resolveEnumOverride(hostRendererOverrides, fingerprint, rendererSelection, isValidRenderer);
}

int StreamingPreferences::losslessDecoderOverrideState(const QString& fingerprint) const
{
    return lookupEnumOverrideState(hostLosslessDecoderOverrides, fingerprint, isValidLosslessDecoder);
}

void StreamingPreferences::setLosslessDecoderOverride(const QString& fingerprint, int state)
{
    if (updateEnumOverrideState(hostLosslessDecoderOverrides, fingerprint, state, static_cast<int>(LDM_AUTO), isValidLosslessDecoder)) {
        emit hostLosslessDecoderOverridesChanged();
        notifyPerPcOverridesChanged();
    }
}

StreamingPreferences::LosslessDecoderMode StreamingPreferences::losslessDecoderForHost(const QString& fingerprint) const
{
    return resolveEnumOverride(hostLosslessDecoderOverrides, fingerprint, losslessDecoderMode, isValidLosslessDecoder);
}

int StreamingPreferences::hdrOverrideState(const QString& fingerprint) const
{
    return lookupBoolOverrideState(hostHdrOverrides, fingerprint);
}

void StreamingPreferences::setHdrOverride(const QString& fingerprint, int state)
{
    if (updateBoolOverrideState(hostHdrOverrides, fingerprint, state)) {
        emit hostHdrOverridesChanged();
        notifyPerPcOverridesChanged();
    }
}

bool StreamingPreferences::hdrForHost(const QString& fingerprint) const
{
    return resolveBoolOverride(hostHdrOverrides, fingerprint, enableHdr);
}

int StreamingPreferences::yuv444OverrideState(const QString& fingerprint) const
{
    return lookupBoolOverrideState(hostYuv444Overrides, fingerprint);
}

void StreamingPreferences::setYuv444Override(const QString& fingerprint, int state)
{
    if (updateBoolOverrideState(hostYuv444Overrides, fingerprint, state)) {
        emit hostYuv444OverridesChanged();
        notifyPerPcOverridesChanged();
    }
}

bool StreamingPreferences::yuv444ForHost(const QString& fingerprint) const
{
    return resolveBoolOverride(hostYuv444Overrides, fingerprint, enableYUV444);
}

bool StreamingPreferences::effectiveSeparateStreamWindow(bool hasDesktopEnvironment, bool rendererAlwaysFullScreen) const
{
    if (!separateStreamWindow || !hasDesktopEnvironment || rendererAlwaysFullScreen) {
        return false;
    }

    if (windowMode == WindowMode::WM_FULLSCREEN || uiDisplayMode == UIDisplayMode::UI_FULLSCREEN) {
        return false;
    }

    return true;
}

namespace {
template <typename SignalFn>
void setBoolAndNotify(bool& field, bool value, SignalFn emitSignal)
{
    if (field != value) {
        field = value;
        emitSignal();
    }
}
} // namespace

StreamingPreferences::VideoMode StreamingPreferences::videoMode() const
{
    if (enableLosslessMode) {
        return VM_LOSSLESS;
    }
    if (enableHdr) {
        return enableYUV444 ? VM_HDR_YUV444 : VM_HDR;
    }
    if (enableYUV444) {
        return VM_YUV444;
    }
    return VM_STANDARD;
}

void StreamingPreferences::setVideoMode(VideoMode mode)
{
    bool lossless = false;
    bool hdr = false;
    bool yuv444 = false;

    switch (mode) {
    case VM_LOSSLESS:
        lossless = true;
        break;
    case VM_HDR_YUV444:
        hdr = true;
        yuv444 = true;
        break;
    case VM_HDR:
        hdr = true;
        break;
    case VM_YUV444:
        yuv444 = true;
        break;
    case VM_ADAPTIVE_REFINEMENT:
    case VM_STANDARD:
    default:
        break;
    }

    const bool prevLossless = enableLosslessMode;
    setBoolAndNotify(enableLosslessMode, lossless, [this]() { emit enableLosslessModeChanged(); });
    setBoolAndNotify(enableHdr, hdr, [this]() { emit enableHdrChanged(); });
    setBoolAndNotify(enableYUV444, yuv444, [this]() { emit enableYUV444Changed(); });
    if (enableLosslessMode != prevLossless) {
        notifyPerPcOverridesChanged();
    }

    if (hdr && videoCodecConfig == VCC_FORCE_H264) {
        videoCodecConfig = VCC_AUTO;
        emit videoCodecConfigChanged();
    }
}

StreamingPreferences::VsyncMode StreamingPreferences::vsyncMode() const
{
    if (!enableVsync) {
        return VSM_OFF;
    }
    return framePacing ? VSM_VSYNC_FRAME_PACING : VSM_VSYNC;
}

void StreamingPreferences::setVsyncMode(VsyncMode mode)
{
    bool vsync = false;
    bool pacing = false;

    switch (mode) {
    case VSM_VSYNC_FRAME_PACING:
        vsync = true;
        pacing = true;
        break;
    case VSM_VSYNC:
        vsync = true;
        break;
    case VSM_OFF:
    default:
        break;
    }

    setBoolAndNotify(enableVsync, vsync, [this]() { emit enableVsyncChanged(); });
    setBoolAndNotify(framePacing, pacing, [this]() { emit framePacingChanged(); });
}

StreamingPreferences::HostResolutionMode StreamingPreferences::hostResolutionMode() const
{
    if (!matchHostResolution) {
        return HRM_OFF;
    }
    return revertHostResolution ? HRM_MATCH_REVERT : HRM_MATCH_KEEP;
}

void StreamingPreferences::setHostResolutionMode(HostResolutionMode mode)
{
    bool match = false;
    bool revert = false;

    switch (mode) {
    case HRM_MATCH_REVERT:
        match = true;
        revert = true;
        break;
    case HRM_MATCH_KEEP:
        match = true;
        break;
    case HRM_OFF:
    default:
        break;
    }

    setBoolAndNotify(matchHostResolution, match, [this]() { emit matchHostResolutionChanged(); });
    setBoolAndNotify(revertHostResolution, revert, [this]() { emit revertHostResolutionChanged(); });
}

StreamingPreferences::MicMode StreamingPreferences::micMode() const
{
    if (!micPassthrough) {
        return MM_OFF;
    }
    return micEchoCancellation ? MM_ON_ECHO_CANCEL : MM_ON_RAW;
}

void StreamingPreferences::setMicMode(MicMode mode)
{
    switch (mode) {
    case MM_ON_ECHO_CANCEL:
        setBoolAndNotify(micPassthrough, true, [this]() { emit micPassthroughChanged(); });
        setBoolAndNotify(micEchoCancellation, true, [this]() { emit micEchoCancellationChanged(); });
        break;
    case MM_ON_RAW:
        setBoolAndNotify(micPassthrough, true, [this]() { emit micPassthroughChanged(); });
        setBoolAndNotify(micEchoCancellation, false, [this]() { emit micEchoCancellationChanged(); });
        break;
    case MM_OFF:
    default:
        setBoolAndNotify(micPassthrough, false, [this]() { emit micPassthroughChanged(); });
        break;
    }
}

StreamingPreferences::FileTransferMode StreamingPreferences::fileTransferMode() const
{
    if (!fileTransfer) {
        return FTM_OFF;
    }
    return autoDownloadOutbox ? FTM_AUTO_DOWNLOAD : FTM_MANUAL;
}

void StreamingPreferences::setFileTransferMode(FileTransferMode mode)
{
    switch (mode) {
    case FTM_AUTO_DOWNLOAD:
        setBoolAndNotify(fileTransfer, true, [this]() { emit fileTransferChanged(); });
        setBoolAndNotify(autoDownloadOutbox, true, [this]() { emit autoDownloadOutboxChanged(); });
        break;
    case FTM_MANUAL:
        setBoolAndNotify(fileTransfer, true, [this]() { emit fileTransferChanged(); });
        setBoolAndNotify(autoDownloadOutbox, false, [this]() { emit autoDownloadOutboxChanged(); });
        break;
    case FTM_OFF:
    default:
        setBoolAndNotify(fileTransfer, false, [this]() { emit fileTransferChanged(); });
        break;
    }
}

int StreamingPreferences::videoModeOverrideState(const QString& fingerprint) const
{
    if (fingerprint.isEmpty()) {
        return -1;
    }
    if (losslessModeOverrideState(fingerprint) < 0 &&
        hdrOverrideState(fingerprint) < 0 &&
        yuv444OverrideState(fingerprint) < 0 &&
        !adaptiveRefinementForHost(fingerprint)) {
        return -1;
    }
    return static_cast<int>(effectiveVideoModeForHost(fingerprint));
}

StreamingPreferences::VideoMode StreamingPreferences::effectiveVideoModeForHost(const QString& fingerprint) const
{
    if (losslessModeForHost(fingerprint)) {
        return VM_LOSSLESS;
    }
    if (hdrForHost(fingerprint)) {
        return yuv444ForHost(fingerprint) ? VM_HDR_YUV444 : VM_HDR;
    }
    if (!fingerprint.isEmpty() && adaptiveRefinementForHost(fingerprint)) {
        return VM_ADAPTIVE_REFINEMENT;
    }
    if (yuv444ForHost(fingerprint)) {
        return VM_YUV444;
    }
    return VM_STANDARD;
}

void StreamingPreferences::setVideoModeForHost(const QString& fingerprint, int state)
{
    if (fingerprint.isEmpty()) {
        return;
    }
    if (state < 0) {
        setLosslessModeOverride(fingerprint, -1);
        setHdrOverride(fingerprint, -1);
        setYuv444Override(fingerprint, -1);
        setAdaptiveRefinementForHost(fingerprint, false);
        return;
    }

    int lossless = 0;
    int hdr = 0;
    int yuv444 = 0;
    bool adaptive = false;

    switch (static_cast<VideoMode>(state)) {
    case VM_LOSSLESS:
        lossless = 1;
        break;
    case VM_HDR_YUV444:
        hdr = 1;
        yuv444 = 1;
        break;
    case VM_HDR:
        hdr = 1;
        break;
    case VM_ADAPTIVE_REFINEMENT:
        adaptive = true;
        break;
    case VM_YUV444:
        yuv444 = 1;
        break;
    case VM_STANDARD:
    default:
        break;
    }

    setLosslessModeOverride(fingerprint, lossless);
    setHdrOverride(fingerprint, hdr);
    setYuv444Override(fingerprint, yuv444);
    setAdaptiveRefinementForHost(fingerprint, adaptive);

    if (hdr == 1 && videoCodecForHost(fingerprint) == VCC_FORCE_H264) {
        setVideoCodecOverride(fingerprint,
                              videoCodecConfig == VCC_FORCE_H264 ? static_cast<int>(VCC_AUTO) : -1);
    }
}

int StreamingPreferences::hostResolutionModeOverrideState(const QString& fingerprint) const
{
    if (fingerprint.isEmpty()) {
        return -1;
    }
    if (matchHostResolutionOverrideState(fingerprint) < 0 &&
        revertHostResolutionOverrideState(fingerprint) < 0) {
        return -1;
    }
    if (!matchHostResolutionForHost(fingerprint)) {
        return static_cast<int>(HRM_OFF);
    }
    return static_cast<int>(effectiveRevertHostResolutionForHost(fingerprint) ? HRM_MATCH_REVERT : HRM_MATCH_KEEP);
}

void StreamingPreferences::setHostResolutionModeForHost(const QString& fingerprint, int state)
{
    if (fingerprint.isEmpty()) {
        return;
    }
    if (state < 0) {
        setMatchHostResolutionOverride(fingerprint, -1);
        setRevertHostResolutionOverride(fingerprint, -1);
        return;
    }

    int match = 0;
    int revert = 0;
    switch (static_cast<HostResolutionMode>(state)) {
    case HRM_MATCH_REVERT:
        match = 1;
        revert = 1;
        break;
    case HRM_MATCH_KEEP:
        match = 1;
        break;
    case HRM_OFF:
    default:
        break;
    }

    setMatchHostResolutionOverride(fingerprint, match);
    setRevertHostResolutionOverride(fingerprint, revert);
}

int StreamingPreferences::perPcOverrideCount(const QString& category) const
{
    auto countKeysWhere = [](const QList<const QVariantMap*>& maps, auto predicate) -> int {
        QSet<QString> seen;
        for (const QVariantMap* map : maps) {
            if (!map) {
                continue;
            }
            for (auto it = map->constBegin(); it != map->constEnd(); ++it) {
                const QString& fp = it.key();
                if (!fp.isEmpty() && !seen.contains(fp) && predicate(fp)) {
                    seen.insert(fp);
                }
            }
        }
        return seen.size();
    };

    if (category == QLatin1String("hostResolution")) {
        return countKeysWhere({&hostMatchResolutionOverrides, &hostRevertResolutionOverrides},
                              [this](const QString& fp) { return hostResolutionModeOverrideState(fp) >= 0; });
    }
    if (category == QLatin1String("videoMode")) {
        return countKeysWhere({&hostLosslessModeOverrides, &hostHdrOverrides, &hostYuv444Overrides, &hostAdaptiveRefinement},
                              [this](const QString& fp) { return videoModeOverrideState(fp) >= 0; });
    }
    if (category == QLatin1String("losslessDecoder")) {
        return countKeysWhere({&hostLosslessDecoderOverrides},
                              [this](const QString& fp) { return losslessDecoderOverrideState(fp) >= 0; });
    }
    if (category == QLatin1String("muteHostSpeakers") || category == QLatin1String("playAudioOnHost")) {
        return countKeysWhere({&hostPlayAudioOverrides},
                              [this](const QString& fp) { return playAudioOnHostOverrideState(fp) >= 0; });
    }
    if (category == QLatin1String("gameOptimizations")) {
        return countKeysWhere({&hostGameOptimizationsOverrides},
                              [this](const QString& fp) { return gameOptimizationsOverrideState(fp) >= 0; });
    }
    if (category == QLatin1String("quitAppAfter")) {
        return countKeysWhere({&hostQuitAppAfterOverrides},
                              [this](const QString& fp) { return quitAppAfterOverrideState(fp) >= 0; });
    }
    if (category == QLatin1String("videoDecoder")) {
        return countKeysWhere({&hostVideoDecoderOverrides},
                              [this](const QString& fp) { return videoDecoderOverrideState(fp) >= 0; });
    }
    if (category == QLatin1String("videoCodec")) {
        return countKeysWhere({&hostVideoCodecOverrides},
                              [this](const QString& fp) { return videoCodecOverrideState(fp) >= 0; });
    }
    if (category == QLatin1String("renderer")) {
        return countKeysWhere({&hostRendererOverrides},
                              [this](const QString& fp) { return rendererOverrideState(fp) >= 0; });
    }
    if (category == QLatin1String("hostEncoder")) {
        return countKeysWhere({&hostEncoderOverrides},
                              [](const QString&) { return true; });
    }
    if (category == QLatin1String("shortcutTranslation")) {
        return countKeysWhere({&hostShortcutTranslationOverrides, &hostOsOverrides},
                              [this](const QString& fp) {
                                  return shortcutTranslationOverrideState(fp) >= 0 || !hostOsOverride(fp).isEmpty();
                              });
    }
    return 0;
}

bool StreamingPreferences::hasAnyPerPcLossyOverride() const
{
    QSet<QString> candidates;
    const QList<const QVariantMap*> maps = {
        &hostLosslessModeOverrides,
        &hostHdrOverrides,
        &hostYuv444Overrides,
        &hostAdaptiveRefinement,
        &hostVideoDecoderOverrides,
        &hostVideoCodecOverrides,
        &hostRendererOverrides
    };
    for (const QVariantMap* map : maps) {
        for (auto it = map->constBegin(); it != map->constEnd(); ++it) {
            if (!it.key().isEmpty()) {
                candidates.insert(it.key());
            }
        }
    }
    for (const QString& fp : std::as_const(candidates)) {
        const int vmState = videoModeOverrideState(fp);
        if (vmState >= 0 && vmState != static_cast<int>(VM_LOSSLESS)) {
            return true;
        }
        if (!losslessModeForHost(fp) &&
            (videoDecoderOverrideState(fp) >= 0 ||
             videoCodecOverrideState(fp) >= 0 ||
             rendererOverrideState(fp) >= 0)) {
            return true;
        }
    }
    return false;
}

void StreamingPreferences::requestMicrophonePermission()
{
    MicPermission::request([](bool granted) {
        qInfo() << "Microphone access" << (granted ? "granted" : "not granted");
    });
}

bool StreamingPreferences::isMicCaptureSupported() const
{
    return MicPermission::status() != MicPermission::Status::Unsupported;
}

int StreamingPreferences::getDefaultBitrate(int width, int height, int fps, bool yuv444)
{
    // Don't scale bitrate linearly beyond 60 FPS. It's definitely not a linear
    // bitrate increase for frame rate once we get to values that high.
    float frameRateFactor = (fps <= 60 ? fps : (qSqrt(fps / 60.f) * 60.f)) / 30.f;

    // TODO: Collect some empirical data to see if these defaults make sense.
    // We're just using the values that the Shield used, as we have for years.
    static const struct resTable {
        int pixels;
        int factor;
    } resTable[] {
        { 640 * 360, 1 },
        { 854 * 480, 2 },
        { 1280 * 720, 5 },
        { 1920 * 1080, 10 },
        { 2560 * 1440, 20 },
        { 3840 * 2160, 40 },
        { -1, -1 },
    };

    // Calculate the resolution factor by linear interpolation of the resolution table
    float resolutionFactor;
    int pixels = width * height;
    for (int i = 0;; i++) {
        if (pixels == resTable[i].pixels) {
            // We can bail immediately for exact matches
            resolutionFactor = resTable[i].factor;
            break;
        }
        else if (pixels < resTable[i].pixels) {
            if (i == 0) {
                // Never go below the lowest resolution entry
                resolutionFactor = resTable[i].factor;
            }
            else {
                // Interpolate between the entry greater than the chosen resolution (i) and the entry less than the chosen resolution (i-1)
                resolutionFactor = ((float)(pixels - resTable[i-1].pixels) / (resTable[i].pixels - resTable[i-1].pixels)) * (resTable[i].factor - resTable[i-1].factor) + resTable[i-1].factor;
            }
            break;
        }
        else if (resTable[i].pixels == -1) {
            // Never go above the highest resolution entry
            resolutionFactor = resTable[i-1].factor;
            break;
        }
    }

    if (yuv444) {
        // This is rough estimation based on the fact that 4:4:4 doubles the amount of raw YUV data compared to 4:2:0
        resolutionFactor *= 2;
    }

    return qRound(resolutionFactor * frameRateFactor) * 1000;
}

namespace {
bool isValidShortcutTranslationMode(int value)
{
    return value >= static_cast<int>(StreamingPreferences::STM_OFF) &&
           value <= static_cast<int>(StreamingPreferences::STM_SWAP_CMD_CTRL);
}

QString normalizeHostOsOverride(const QString& raw)
{
    const QString clean = raw.trimmed().toLower();
    if (clean == QLatin1String("linux") ||
        clean == QLatin1String("windows") ||
        clean == QLatin1String("macos")) {
        return clean;
    }
    return QString();
}
}

int StreamingPreferences::shortcutTranslationOverrideState(const QString& fingerprint) const
{
    return lookupEnumOverrideState(hostShortcutTranslationOverrides, fingerprint, isValidShortcutTranslationMode);
}

void StreamingPreferences::setShortcutTranslationOverride(const QString& fingerprint, int state)
{
    if (updateEnumOverrideState(hostShortcutTranslationOverrides,
                                fingerprint,
                                state,
                                static_cast<int>(ShortcutTranslationMode::STM_AUTO),
                                isValidShortcutTranslationMode)) {
        emit hostShortcutTranslationOverridesChanged();
        notifyPerPcOverridesChanged();
    }
}

StreamingPreferences::ShortcutTranslationMode StreamingPreferences::effectiveShortcutTranslationMode(const QString& fingerprint) const
{
    return resolveEnumOverride<ShortcutTranslationMode>(hostShortcutTranslationOverrides,
                                                        fingerprint,
                                                        shortcutTranslationMode,
                                                        isValidShortcutTranslationMode);
}

QString StreamingPreferences::hostOsOverride(const QString& fingerprint) const
{
    return normalizeHostOsOverride(lookupPerHostOverride(hostOsOverrides, fingerprint));
}

void StreamingPreferences::setHostOsOverride(const QString& fingerprint, const QString& os)
{
    const QString normalized = normalizeHostOsOverride(os);
    if (updatePerHostOverride(hostOsOverrides, fingerprint, normalized)) {
        emit hostOsOverridesChanged();
        notifyPerPcOverridesChanged();
    }
}

QString StreamingPreferences::effectiveHostOs(const QString& fingerprint, const QString& detectedOs) const
{
    const QString overrideOs = hostOsOverride(fingerprint);
    if (!overrideOs.isEmpty()) {
        return overrideOs;
    }
    const QString normalizedDetected = normalizeHostOsOverride(detectedOs);
    return normalizedDetected.isEmpty() ? QStringLiteral("unknown") : normalizedDetected;
}

void StreamingPreferences::setShortcutConflictIgnored(const QString& conflictId, const QString& fingerprint, bool ignored)
{
    const QString cleanId = conflictId.trimmed();
    if (cleanId.isEmpty()) {
        return;
    }
    if (!ignored) {
        if (ignoredShortcutConflicts.remove(cleanId) > 0) {
            emit ignoredShortcutConflictsChanged();
        }
        return;
    }
    const QString fp = fingerprint.trimmed();
    if (ignoredShortcutConflicts.value(cleanId).toString() != fp || !ignoredShortcutConflicts.contains(cleanId)) {
        ignoredShortcutConflicts.insert(cleanId, fp);
        emit ignoredShortcutConflictsChanged();
    }
}
