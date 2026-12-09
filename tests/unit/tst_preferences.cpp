#include "settings/streamingpreferences.h"
#include "streaming/audio/miccapture.h"
#include "tests.h"
#include "utils.h"

#include <QCoreApplication>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

namespace MicPermission {
Status status() { return Status::NotDetermined; }
void request(std::function<void(bool)> callback)
{
    if (callback) {
        callback(false);
    }
}
} // namespace MicPermission

namespace WMUtils {
bool isRunningWayland() { return false; }
bool isGpuSlow() { return false; }
} // namespace WMUtils

class TestPreferences : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase()
    {
        m_OrigOrg = QCoreApplication::organizationName();
        m_OrigApp = QCoreApplication::applicationName();
        m_OrigFormat = QSettings::defaultFormat();
    }

    void cleanup()
    {
        QSettings::setDefaultFormat(m_OrigFormat);
        QCoreApplication::setOrganizationName(m_OrigOrg);
        QCoreApplication::setApplicationName(m_OrigApp);
    }

    void defaultsAndPersistenceEdgeCases()
    {
        QTemporaryDir profileDir;
        QVERIFY(profileDir.isValid());
        QCoreApplication::setOrganizationName(QStringLiteral("SdsUnitTest"));
        QCoreApplication::setApplicationName(QStringLiteral("PrefsTest"));
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, profileDir.path());

        StreamingPreferences* prefs = StreamingPreferences::get();
        prefs->reload();

        // Fresh defaults: matchHostResolution & revertHostResolution both default to false
        QCOMPARE(prefs->hostEncoderConfig, StreamingPreferences::HEC_AUTO);
        QVERIFY(!prefs->matchHostResolution);
        QVERIFY(!prefs->revertHostResolution);
        QVERIFY(!prefs->effectiveRevertHostResolution());
        QVERIFY(prefs->hostAdapterOverrides.isEmpty());
        QVERIFY(prefs->hostCaptureAdapterOverrides.isEmpty());
        QVERIFY(prefs->hostDisplayBackendOverrides.isEmpty());
        QCOMPARE(StreamingPreferences::hostEncoderQueryValue(StreamingPreferences::HEC_AUTO), QStringLiteral("auto"));
        QCOMPARE(StreamingPreferences::hostEncoderQueryValue(StreamingPreferences::HEC_HARDWARE_VAAPI), QStringLiteral("vaapi"));
        QCOMPARE(StreamingPreferences::hostEncoderQueryValue(StreamingPreferences::HEC_HARDWARE_VULKAN), QStringLiteral("vulkan"));
        QCOMPARE(StreamingPreferences::hostEncoderQueryValue(StreamingPreferences::HEC_SOFTWARE), QStringLiteral("software"));

        // Per-host GPU adapter override trimming, persistence, and removal
        QSignalSpy adapterSpy(prefs, &StreamingPreferences::hostAdapterOverridesChanged);
        prefs->setHostAdapterOverride(QStringLiteral(""), QStringLiteral("/dev/dri/by-path/ignored"));
        QCOMPARE(adapterSpy.count(), 0);
        prefs->setHostAdapterOverride(QStringLiteral("fp_host_a"), QStringLiteral("  /dev/dri/by-path/pci-0000:01:00.0-render  "));
        QCOMPARE(adapterSpy.count(), 1);
        QCOMPARE(prefs->hostAdapterOverride(QStringLiteral("fp_host_a")), QStringLiteral("/dev/dri/by-path/pci-0000:01:00.0-render"));
        QCOMPARE(prefs->hostAdapterOverride(QStringLiteral("fp_other")), QString());

        // Setting identical value does not emit again
        prefs->setHostAdapterOverride(QStringLiteral("fp_host_a"), QStringLiteral("/dev/dri/by-path/pci-0000:01:00.0-render"));
        QCOMPARE(adapterSpy.count(), 1);

        QSignalSpy captureAdapterSpy(prefs, &StreamingPreferences::hostCaptureAdapterOverridesChanged);
        prefs->setHostCaptureAdapterOverride(QStringLiteral("fp_host_a"), QStringLiteral("  /dev/dri/by-path/pci-0000:02:00.0-render  "));
        QCOMPARE(captureAdapterSpy.count(), 1);
        QCOMPARE(prefs->hostCaptureAdapterOverride(QStringLiteral("fp_host_a")), QStringLiteral("/dev/dri/by-path/pci-0000:02:00.0-render"));
        QCOMPARE(prefs->hostAdapterOverride(QStringLiteral("fp_host_a")), QStringLiteral("/dev/dri/by-path/pci-0000:01:00.0-render"));

        QSignalSpy displayBackendSpy(prefs, &StreamingPreferences::hostDisplayBackendOverridesChanged);
        prefs->setHostDisplayBackendOverride(QStringLiteral("fp_host_a"), QStringLiteral("  WAYLAND  "));
        QCOMPARE(displayBackendSpy.count(), 1);
        QCOMPARE(prefs->hostDisplayBackendOverride(QStringLiteral("fp_host_a")), QStringLiteral("wayland"));
        prefs->setHostDisplayBackendOverride(QStringLiteral("fp_host_a"), QStringLiteral("x11"));
        QCOMPARE(displayBackendSpy.count(), 2);
        QCOMPARE(prefs->hostDisplayBackendOverride(QStringLiteral("fp_host_a")), QStringLiteral("x11"));
        prefs->setHostDisplayBackendOverride(QStringLiteral("fp_host_a"), QStringLiteral("invalid-backend"));
        QCOMPARE(displayBackendSpy.count(), 3);
        QCOMPARE(prefs->hostDisplayBackendOverride(QStringLiteral("fp_host_a")), QString());
        prefs->setHostDisplayBackendOverride(QStringLiteral("fp_host_a"), QStringLiteral("wayland"));
        QCOMPARE(displayBackendSpy.count(), 4);
        QCOMPARE(prefs->hostDisplayBackendOverride(QStringLiteral("fp_host_a")), QStringLiteral("wayland"));

        prefs->hostEncoderConfig = StreamingPreferences::HEC_SOFTWARE;
        prefs->matchHostResolution = true;
        prefs->revertHostResolution = false;
        QVERIFY(!prefs->effectiveRevertHostResolution());
        prefs->save();

        prefs->hostEncoderConfig = StreamingPreferences::HEC_AUTO;
        prefs->matchHostResolution = false;
        prefs->revertHostResolution = true;
        QVERIFY(!prefs->effectiveRevertHostResolution()); // match=false always guards revert=true!
        prefs->reload();

        QCOMPARE(prefs->hostEncoderConfig, StreamingPreferences::HEC_SOFTWARE);
        QVERIFY(prefs->matchHostResolution);
        QVERIFY(!prefs->revertHostResolution);
        QCOMPARE(prefs->hostAdapterOverride(QStringLiteral("fp_host_a")), QStringLiteral("/dev/dri/by-path/pci-0000:01:00.0-render"));
        QCOMPARE(prefs->hostCaptureAdapterOverride(QStringLiteral("fp_host_a")), QStringLiteral("/dev/dri/by-path/pci-0000:02:00.0-render"));
        QCOMPARE(prefs->hostDisplayBackendOverride(QStringLiteral("fp_host_a")), QStringLiteral("wayland"));

        // Clear adapter override with whitespace -> removed cleanly
        prefs->setHostAdapterOverride(QStringLiteral("fp_host_a"), QStringLiteral("   "));
        QCOMPARE(adapterSpy.count(), 2);
        QVERIFY(prefs->hostAdapterOverride(QStringLiteral("fp_host_a")).isEmpty());
        prefs->setHostAdapterOverride(QStringLiteral("fp_host_a"), QString());
        QCOMPARE(adapterSpy.count(), 2);

        prefs->setHostCaptureAdapterOverride(QStringLiteral("fp_host_a"), QStringLiteral("   "));
        QCOMPARE(captureAdapterSpy.count(), 2);
        QVERIFY(prefs->hostCaptureAdapterOverride(QStringLiteral("fp_host_a")).isEmpty());

        prefs->setHostDisplayBackendOverride(QStringLiteral("fp_host_a"), QString());
        QCOMPARE(displayBackendSpy.count(), 5);
        QVERIFY(prefs->hostDisplayBackendOverride(QStringLiteral("fp_host_a")).isEmpty());

        // Out-of-range host encoder enum in persisted settings clamps safely to HEC_AUTO
        {
            QSettings raw;
            raw.setValue(QStringLiteral("sdshostencoder"), 999);
            raw.setValue(QStringLiteral("sdsmatchhostres"), false);
            raw.setValue(QStringLiteral("sdsreverthostres"), true);
        }
        prefs->reload();
        QCOMPARE(prefs->hostEncoderConfig, StreamingPreferences::HEC_AUTO);
        QVERIFY(!prefs->matchHostResolution);
        QVERIFY(prefs->revertHostResolution);
        QVERIFY(!prefs->effectiveRevertHostResolution());

        // Per-PC adaptive dirty-tile refinement defaults false, persists keyed by cert fingerprint
        QSignalSpy adaptiveSpy(prefs, &StreamingPreferences::hostAdaptiveRefinementChanged);
        QVERIFY(!prefs->adaptiveRefinementForHost(QStringLiteral("fp_host_a")));
        QVERIFY(!prefs->adaptiveRefinementForHost(QString()));

        prefs->setAdaptiveRefinementForHost(QString(), true);
        QCOMPARE(adaptiveSpy.count(), 0);
        prefs->setAdaptiveRefinementForHost(QStringLiteral("fp_host_a"), true);
        QCOMPARE(adaptiveSpy.count(), 1);
        QVERIFY(prefs->adaptiveRefinementForHost(QStringLiteral("fp_host_a")));
        prefs->save();

        prefs->setAdaptiveRefinementForHost(QStringLiteral("fp_host_a"), false);
        QCOMPARE(adaptiveSpy.count(), 2);
        QVERIFY(!prefs->adaptiveRefinementForHost(QStringLiteral("fp_host_a")));
        prefs->reload();
        QVERIFY(prefs->adaptiveRefinementForHost(QStringLiteral("fp_host_a")));
        QVERIFY(!prefs->adaptiveRefinementForHost(QStringLiteral("fp_other")));

        // Clearing removes the map entry cleanly
        prefs->setAdaptiveRefinementForHost(QStringLiteral("fp_host_a"), false);
        QVERIFY(!prefs->hostAdaptiveRefinement.contains(QStringLiteral("fp_host_a")));
        prefs->save();
        prefs->reload();
        QVERIFY(!prefs->adaptiveRefinementForHost(QStringLiteral("fp_host_a")));

        // Per-PC host encoder & universal host overrides (Global Default / Enabled / Disabled)
        QSignalSpy hostEncSpy(prefs, &StreamingPreferences::hostEncoderOverridesChanged);
        QSignalSpy matchSpy(prefs, &StreamingPreferences::hostMatchResolutionOverridesChanged);
        QSignalSpy revertSpy(prefs, &StreamingPreferences::hostRevertResolutionOverridesChanged);
        QSignalSpy gameOptSpy(prefs, &StreamingPreferences::hostGameOptimizationsOverridesChanged);
        QSignalSpy quitSpy(prefs, &StreamingPreferences::hostQuitAppAfterOverridesChanged);
        QSignalSpy audioSpy(prefs, &StreamingPreferences::hostPlayAudioOverridesChanged);

        // Unset host inherits global defaults
        prefs->hostEncoderConfig = StreamingPreferences::HEC_AUTO;
        prefs->matchHostResolution = false;
        prefs->revertHostResolution = true;
        prefs->gameOptimizations = true;
        prefs->quitAppAfter = false;
        prefs->playAudioOnHost = false;
        QCOMPARE(prefs->hostEncoderForHost(QStringLiteral("fp_host_a")), StreamingPreferences::HEC_AUTO);
        QCOMPARE(prefs->matchHostResolutionOverrideState(QStringLiteral("fp_host_a")), -1);
        QVERIFY(!prefs->matchHostResolutionForHost(QStringLiteral("fp_host_a")));
        QVERIFY(!prefs->effectiveRevertHostResolutionForHost(QStringLiteral("fp_host_a")));
        QVERIFY(prefs->gameOptimizationsForHost(QStringLiteral("fp_host_a")));
        QVERIFY(!prefs->quitAppAfterForHost(QStringLiteral("fp_host_a")));
        QVERIFY(!prefs->playAudioOnHostForHost(QStringLiteral("fp_host_a")));

        // Override only host A
        prefs->setHostEncoderForHost(QStringLiteral("fp_host_a"), StreamingPreferences::HEC_HARDWARE_VAAPI);
        prefs->setMatchHostResolutionOverride(QStringLiteral("fp_host_a"), 1);
        prefs->setRevertHostResolutionOverride(QStringLiteral("fp_host_a"), 1);
        prefs->setGameOptimizationsOverride(QStringLiteral("fp_host_a"), 0);
        prefs->setQuitAppAfterOverride(QStringLiteral("fp_host_a"), 1);
        prefs->setPlayAudioOnHostOverride(QStringLiteral("fp_host_a"), 1);
        QCOMPARE(hostEncSpy.count(), 1);
        QCOMPARE(matchSpy.count(), 1);
        QCOMPARE(revertSpy.count(), 1);
        QCOMPARE(gameOptSpy.count(), 1);
        QCOMPARE(quitSpy.count(), 1);
        QCOMPARE(audioSpy.count(), 1);
        prefs->save();
        prefs->reload();

        QCOMPARE(prefs->hostEncoderForHost(QStringLiteral("fp_host_a")), StreamingPreferences::HEC_HARDWARE_VAAPI);
        QCOMPARE(prefs->hostEncoderForHost(QStringLiteral("fp_host_b")), StreamingPreferences::HEC_AUTO);
        QCOMPARE(prefs->matchHostResolutionOverrideState(QStringLiteral("fp_host_a")), 1);
        QVERIFY(prefs->matchHostResolutionForHost(QStringLiteral("fp_host_a")));
        QVERIFY(prefs->effectiveRevertHostResolutionForHost(QStringLiteral("fp_host_a")));
        QVERIFY(!prefs->matchHostResolutionForHost(QStringLiteral("fp_host_b")));
        QCOMPARE(prefs->gameOptimizationsOverrideState(QStringLiteral("fp_host_a")), 0);
        QVERIFY(!prefs->gameOptimizationsForHost(QStringLiteral("fp_host_a")));
        QVERIFY(prefs->gameOptimizationsForHost(QStringLiteral("fp_host_b")));
        QVERIFY(prefs->quitAppAfterForHost(QStringLiteral("fp_host_a")));
        QVERIFY(!prefs->quitAppAfterForHost(QStringLiteral("fp_host_b")));
        QVERIFY(prefs->playAudioOnHostForHost(QStringLiteral("fp_host_a")));
        QVERIFY(!prefs->playAudioOnHostForHost(QStringLiteral("fp_host_b")));

        // Reset back to global default (-1) and HEC_AUTO removes entries cleanly
        prefs->setHostEncoderForHost(QStringLiteral("fp_host_a"), StreamingPreferences::HEC_AUTO);
        prefs->setMatchHostResolutionOverride(QStringLiteral("fp_host_a"), -1);
        prefs->setRevertHostResolutionOverride(QStringLiteral("fp_host_a"), -1);
        prefs->setGameOptimizationsOverride(QStringLiteral("fp_host_a"), -1);
        prefs->setQuitAppAfterOverride(QStringLiteral("fp_host_a"), -1);
        prefs->setPlayAudioOnHostOverride(QStringLiteral("fp_host_a"), -1);
        QCOMPARE(prefs->matchHostResolutionOverrideState(QStringLiteral("fp_host_a")), -1);
        QVERIFY(!prefs->hostEncoderOverrides.contains(QStringLiteral("fp_host_a")));
        QVERIFY(!prefs->hostMatchResolutionOverrides.contains(QStringLiteral("fp_host_a")));

        // clearHostOverrides removes all per-PC overrides for deleted host without touching others
        prefs->setHostEncoderForHost(QStringLiteral("fp_host_a"), StreamingPreferences::HEC_SOFTWARE);
        prefs->setHostAdapterOverride(QStringLiteral("fp_host_a"), QStringLiteral("/dev/dri/renderD128"));
        prefs->setHostCaptureAdapterOverride(QStringLiteral("fp_host_a"), QStringLiteral("/dev/dri/renderD129"));
        prefs->setHostDisplayBackendOverride(QStringLiteral("fp_host_a"), QStringLiteral("x11"));
        prefs->setAdaptiveRefinementForHost(QStringLiteral("fp_host_a"), true);
        prefs->setMatchHostResolutionOverride(QStringLiteral("fp_host_a"), 1);
        prefs->setRevertHostResolutionOverride(QStringLiteral("fp_host_a"), 1);
        prefs->setGameOptimizationsOverride(QStringLiteral("fp_host_a"), 0);
        prefs->setQuitAppAfterOverride(QStringLiteral("fp_host_a"), 1);
        prefs->setPlayAudioOnHostOverride(QStringLiteral("fp_host_a"), 1);

        prefs->setHostEncoderForHost(QStringLiteral("fp_host_b"), StreamingPreferences::HEC_HARDWARE_VULKAN);
        prefs->setHostDisplayBackendOverride(QStringLiteral("fp_host_b"), QStringLiteral("wayland"));
        prefs->setAdaptiveRefinementForHost(QStringLiteral("fp_host_b"), true);
        prefs->setMatchHostResolutionOverride(QStringLiteral("fp_host_b"), 1);

        const int displayBackendSpyBeforeClear = displayBackendSpy.count();
        QVERIFY(prefs->clearHostOverrides(QStringLiteral("fp_host_a")));
        QCOMPARE(displayBackendSpy.count(), displayBackendSpyBeforeClear + 1);
        QVERIFY(!prefs->clearHostOverrides(QStringLiteral("fp_host_a")));
        prefs->save();
        prefs->reload();

        QCOMPARE(prefs->hostEncoderForHost(QStringLiteral("fp_host_a")), StreamingPreferences::HEC_AUTO);
        QVERIFY(prefs->hostAdapterOverride(QStringLiteral("fp_host_a")).isEmpty());
        QVERIFY(prefs->hostCaptureAdapterOverride(QStringLiteral("fp_host_a")).isEmpty());
        QVERIFY(prefs->hostDisplayBackendOverride(QStringLiteral("fp_host_a")).isEmpty());
        QVERIFY(!prefs->adaptiveRefinementForHost(QStringLiteral("fp_host_a")));
        QCOMPARE(prefs->matchHostResolutionOverrideState(QStringLiteral("fp_host_a")), -1);
        QCOMPARE(prefs->revertHostResolutionOverrideState(QStringLiteral("fp_host_a")), -1);
        QCOMPARE(prefs->gameOptimizationsOverrideState(QStringLiteral("fp_host_a")), -1);
        QCOMPARE(prefs->quitAppAfterOverrideState(QStringLiteral("fp_host_a")), -1);
        QCOMPARE(prefs->playAudioOnHostOverrideState(QStringLiteral("fp_host_a")), -1);

        QCOMPARE(prefs->hostEncoderForHost(QStringLiteral("fp_host_b")), StreamingPreferences::HEC_HARDWARE_VULKAN);
        QCOMPARE(prefs->hostDisplayBackendOverride(QStringLiteral("fp_host_b")), QStringLiteral("wayland"));
        QVERIFY(prefs->adaptiveRefinementForHost(QStringLiteral("fp_host_b")));
        QCOMPARE(prefs->matchHostResolutionOverrideState(QStringLiteral("fp_host_b")), 1);

        // clearHostOverrides returns true when hostDisplayBackendOverrides is the sole override
        prefs->setHostDisplayBackendOverride(QStringLiteral("fp_host_only"), QStringLiteral("wayland"));
        const int displayBackendSpyBeforeOnly = displayBackendSpy.count();
        QVERIFY(prefs->clearHostOverrides(QStringLiteral("fp_host_only")));
        QCOMPARE(displayBackendSpy.count(), displayBackendSpyBeforeOnly + 1);
        QVERIFY(!prefs->clearHostOverrides(QStringLiteral("fp_host_only")));
        prefs->save();
        prefs->reload();
        QVERIFY(prefs->hostDisplayBackendOverride(QStringLiteral("fp_host_only")).isEmpty());
        QCOMPARE(prefs->hostDisplayBackendOverride(QStringLiteral("fp_host_b")), QStringLiteral("wayland"));

        // Adaptive refinement tolerance defaults to 4%, clamps 0..10, persists per host, and clears with clearHostOverrides
        QSignalSpy toleranceSpy(prefs, &StreamingPreferences::hostAdaptiveRefinementToleranceChanged);
        QCOMPARE(prefs->adaptiveRefinementToleranceForHost(QStringLiteral("fp_host_a")), 4);
        QCOMPARE(prefs->adaptiveRefinementToleranceForHost(QString()), 4);

        prefs->setAdaptiveRefinementToleranceForHost(QString(), 0);
        QCOMPARE(toleranceSpy.count(), 0);

        prefs->setAdaptiveRefinementToleranceForHost(QStringLiteral("fp_host_a"), -3);
        QCOMPARE(toleranceSpy.count(), 1);
        QCOMPARE(prefs->adaptiveRefinementToleranceForHost(QStringLiteral("fp_host_a")), 0);

        prefs->setAdaptiveRefinementToleranceForHost(QStringLiteral("fp_host_b"), 42);
        QCOMPARE(toleranceSpy.count(), 2);
        QCOMPARE(prefs->adaptiveRefinementToleranceForHost(QStringLiteral("fp_host_b")), 10);

        // Redundant write does not emit signal
        prefs->setAdaptiveRefinementToleranceForHost(QStringLiteral("fp_host_b"), 10);
        QCOMPARE(toleranceSpy.count(), 2);

        prefs->save();
        prefs->reload();
        QCOMPARE(prefs->adaptiveRefinementToleranceForHost(QStringLiteral("fp_host_a")), 0);
        QCOMPARE(prefs->adaptiveRefinementToleranceForHost(QStringLiteral("fp_host_b")), 10);
        QCOMPARE(prefs->adaptiveRefinementToleranceForHost(QStringLiteral("fp_other")), 4);

        // Setting back to default 4 removes entry cleanly
        prefs->setAdaptiveRefinementToleranceForHost(QStringLiteral("fp_host_a"), 4);
        QVERIFY(!prefs->hostAdaptiveRefinementTolerance.contains(QStringLiteral("fp_host_a")));
        QCOMPARE(prefs->adaptiveRefinementToleranceForHost(QStringLiteral("fp_host_a")), 4);

        // clearHostOverrides removes host A tolerance without affecting host B
        prefs->setAdaptiveRefinementToleranceForHost(QStringLiteral("fp_host_a"), 2);
        QVERIFY(prefs->clearHostOverrides(QStringLiteral("fp_host_a")));
        prefs->save();
        prefs->reload();
        QCOMPARE(prefs->adaptiveRefinementToleranceForHost(QStringLiteral("fp_host_a")), 4);
        QCOMPARE(prefs->adaptiveRefinementToleranceForHost(QStringLiteral("fp_host_b")), 10);

        // Percent-to-threshold mapping contract
        QCOMPARE(StreamingPreferences::adaptiveRefinementThresholdFromPercent(-5), 0);
        QCOMPARE(StreamingPreferences::adaptiveRefinementThresholdFromPercent(0), 0);
        QCOMPARE(StreamingPreferences::adaptiveRefinementThresholdFromPercent(4), 10);
        QCOMPARE(StreamingPreferences::adaptiveRefinementThresholdFromPercent(10), 26);
        QCOMPARE(StreamingPreferences::adaptiveRefinementThresholdFromPercent(99), 26);
    }

    void separateStreamWindowDefaultsPersistenceAndConflicts()
    {
        QTemporaryDir profileDir;
        QVERIFY(profileDir.isValid());
        QCoreApplication::setOrganizationName(QStringLiteral("SdsUnitTest"));
        QCoreApplication::setApplicationName(QStringLiteral("SeparateWindowPrefsTest"));
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, profileDir.path());

        StreamingPreferences* prefs = StreamingPreferences::get();
        prefs->reload();

        // Enabled by default
        QVERIFY(prefs->separateStreamWindow);

        // Compatible combinations: Windowed or Borderless stream + Windowed or Maximized GUI
        prefs->windowMode = StreamingPreferences::WM_WINDOWED;
        prefs->uiDisplayMode = StreamingPreferences::UI_WINDOWED;
        QVERIFY(prefs->effectiveSeparateStreamWindow(true, false));

        prefs->windowMode = StreamingPreferences::WM_FULLSCREEN_DESKTOP;
        prefs->uiDisplayMode = StreamingPreferences::UI_MAXIMIZED;
        QVERIFY(prefs->effectiveSeparateStreamWindow(true, false));

        // Contradictions disable separate-window mode
        prefs->windowMode = StreamingPreferences::WM_FULLSCREEN;
        QVERIFY(!prefs->effectiveSeparateStreamWindow(true, false));

        prefs->windowMode = StreamingPreferences::WM_FULLSCREEN_DESKTOP;
        prefs->uiDisplayMode = StreamingPreferences::UI_FULLSCREEN;
        QVERIFY(!prefs->effectiveSeparateStreamWindow(true, false));

        prefs->uiDisplayMode = StreamingPreferences::UI_WINDOWED;
        QVERIFY(!prefs->effectiveSeparateStreamWindow(false, false));
        QVERIFY(!prefs->effectiveSeparateStreamWindow(true, true));

        // Persistence
        QSignalSpy separateSpy(prefs, &StreamingPreferences::separateStreamWindowChanged);
        prefs->separateStreamWindow = false;
        emit prefs->separateStreamWindowChanged();
        QCOMPARE(separateSpy.count(), 1);
        QVERIFY(!prefs->effectiveSeparateStreamWindow(true, false));
        prefs->save();

        prefs->separateStreamWindow = true;
        prefs->reload();
        QVERIFY(!prefs->separateStreamWindow);
    }

    void perHostDecoderCodecRendererHdrYuv444Overrides()
    {
        QTemporaryDir profileDir;
        QVERIFY(profileDir.isValid());
        QCoreApplication::setOrganizationName(QStringLiteral("SdsUnitTest"));
        QCoreApplication::setApplicationName(QStringLiteral("PerHostVideoOverridesTest"));
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, profileDir.path());

        StreamingPreferences* prefs = StreamingPreferences::get();
        prefs->reload();

        prefs->videoDecoderSelection = StreamingPreferences::VDS_AUTO;
        prefs->videoCodecConfig = StreamingPreferences::VCC_AUTO;
        prefs->rendererSelection = StreamingPreferences::RS_AUTO;
        prefs->losslessDecoderMode = StreamingPreferences::LDM_AUTO;
        prefs->enableHdr = false;
        prefs->enableYUV444 = false;

        const QString fpA = QStringLiteral("fp_host_a");
        const QString fpB = QStringLiteral("fp_host_b");

        // Defaults fall back to -1 (Global Default)
        QCOMPARE(prefs->videoDecoderOverrideState(fpA), -1);
        QCOMPARE(prefs->videoCodecOverrideState(fpA), -1);
        QCOMPARE(prefs->rendererOverrideState(fpA), -1);
        QCOMPARE(prefs->losslessDecoderOverrideState(fpA), -1);
        QCOMPARE(prefs->hdrOverrideState(fpA), -1);
        QCOMPARE(prefs->yuv444OverrideState(fpA), -1);
        QCOMPARE(prefs->videoDecoderForHost(fpA), StreamingPreferences::VDS_AUTO);
        QCOMPARE(prefs->videoCodecForHost(fpA), StreamingPreferences::VCC_AUTO);
        QCOMPARE(prefs->rendererForHost(fpA), StreamingPreferences::RS_AUTO);
        QCOMPARE(prefs->losslessDecoderForHost(fpA), StreamingPreferences::LDM_AUTO);
        QVERIFY(!prefs->hdrForHost(fpA));
        QVERIFY(!prefs->yuv444ForHost(fpA));

        // Configure Host A and Host B with distinct settings simultaneously
        prefs->setVideoDecoderOverride(fpA, StreamingPreferences::VDS_FORCE_HARDWARE);
        prefs->setVideoCodecOverride(fpA, StreamingPreferences::VCC_FORCE_HEVC);
        prefs->setRendererOverride(fpA, StreamingPreferences::RS_METAL);
        prefs->setLosslessDecoderOverride(fpA, StreamingPreferences::LDM_GPU);
        prefs->setHdrOverride(fpA, 1);
        prefs->setYuv444Override(fpA, 0);

        prefs->setVideoDecoderOverride(fpB, StreamingPreferences::VDS_FORCE_SOFTWARE);
        prefs->setVideoCodecOverride(fpB, StreamingPreferences::VCC_FORCE_AV1);
        prefs->setRendererOverride(fpB, StreamingPreferences::RS_VULKAN);
        prefs->setLosslessDecoderOverride(fpB, StreamingPreferences::LDM_CPU);
        prefs->setHdrOverride(fpB, 0);
        prefs->setYuv444Override(fpB, 1);

        QCOMPARE(prefs->videoDecoderForHost(fpA), StreamingPreferences::VDS_FORCE_HARDWARE);
        QCOMPARE(prefs->videoCodecForHost(fpA), StreamingPreferences::VCC_FORCE_HEVC);
        QCOMPARE(prefs->rendererForHost(fpA), StreamingPreferences::RS_METAL);
        QCOMPARE(prefs->losslessDecoderForHost(fpA), StreamingPreferences::LDM_GPU);
        QVERIFY(prefs->hdrForHost(fpA));
        QVERIFY(!prefs->yuv444ForHost(fpA));

        QCOMPARE(prefs->videoDecoderForHost(fpB), StreamingPreferences::VDS_FORCE_SOFTWARE);
        QCOMPARE(prefs->videoCodecForHost(fpB), StreamingPreferences::VCC_FORCE_AV1);
        QCOMPARE(prefs->rendererForHost(fpB), StreamingPreferences::RS_VULKAN);
        QCOMPARE(prefs->losslessDecoderForHost(fpB), StreamingPreferences::LDM_CPU);
        QVERIFY(!prefs->hdrForHost(fpB));
        QVERIFY(prefs->yuv444ForHost(fpB));

        // Out-of-range enum overrides clamp safely to Auto
        prefs->setVideoDecoderOverride(fpA, 999);
        prefs->setVideoCodecOverride(fpA, StreamingPreferences::VCC_FORCE_HEVC_HDR_DEPRECATED);
        prefs->setRendererOverride(fpA, 999);
        prefs->setLosslessDecoderOverride(fpA, 999);
        QCOMPARE(prefs->videoDecoderOverrideState(fpA), static_cast<int>(StreamingPreferences::VDS_AUTO));
        QCOMPARE(prefs->videoCodecOverrideState(fpA), static_cast<int>(StreamingPreferences::VCC_AUTO));
        QCOMPARE(prefs->rendererOverrideState(fpA), static_cast<int>(StreamingPreferences::RS_AUTO));
        QCOMPARE(prefs->losslessDecoderOverrideState(fpA), static_cast<int>(StreamingPreferences::LDM_AUTO));

        // Re-set valid values on Host A, persist, and reload
        prefs->setVideoDecoderOverride(fpA, StreamingPreferences::VDS_FORCE_HARDWARE);
        prefs->setVideoCodecOverride(fpA, StreamingPreferences::VCC_FORCE_H264);
        prefs->setRendererOverride(fpA, StreamingPreferences::RS_AVSBDL);
        prefs->setLosslessDecoderOverride(fpA, StreamingPreferences::LDM_GPU);
        prefs->save();

        prefs->hostVideoDecoderOverrides.clear();
        prefs->hostVideoCodecOverrides.clear();
        prefs->hostRendererOverrides.clear();
        prefs->hostLosslessDecoderOverrides.clear();
        prefs->hostHdrOverrides.clear();
        prefs->hostYuv444Overrides.clear();
        prefs->reload();

        QCOMPARE(prefs->videoDecoderForHost(fpA), StreamingPreferences::VDS_FORCE_HARDWARE);
        QCOMPARE(prefs->videoCodecForHost(fpA), StreamingPreferences::VCC_FORCE_H264);
        QCOMPARE(prefs->rendererForHost(fpA), StreamingPreferences::RS_AVSBDL);
        QCOMPARE(prefs->losslessDecoderForHost(fpA), StreamingPreferences::LDM_GPU);
        QVERIFY(prefs->hdrForHost(fpA));
        QVERIFY(!prefs->yuv444ForHost(fpA));

        QCOMPARE(prefs->videoDecoderForHost(fpB), StreamingPreferences::VDS_FORCE_SOFTWARE);
        QCOMPARE(prefs->videoCodecForHost(fpB), StreamingPreferences::VCC_FORCE_AV1);
        QCOMPARE(prefs->rendererForHost(fpB), StreamingPreferences::RS_VULKAN);
        QCOMPARE(prefs->losslessDecoderForHost(fpB), StreamingPreferences::LDM_CPU);
        QVERIFY(!prefs->hdrForHost(fpB));
        QVERIFY(prefs->yuv444ForHost(fpB));

        // Clearing Host A leaves Host B untouched
        QVERIFY(prefs->clearHostOverrides(fpA));
        QCOMPARE(prefs->videoDecoderOverrideState(fpA), -1);
        QCOMPARE(prefs->videoCodecOverrideState(fpA), -1);
        QCOMPARE(prefs->rendererOverrideState(fpA), -1);
        QCOMPARE(prefs->losslessDecoderOverrideState(fpA), -1);
        QCOMPARE(prefs->hdrOverrideState(fpA), -1);
        QCOMPARE(prefs->yuv444OverrideState(fpA), -1);

        QCOMPARE(prefs->videoDecoderForHost(fpB), StreamingPreferences::VDS_FORCE_SOFTWARE);
        QCOMPARE(prefs->videoCodecForHost(fpB), StreamingPreferences::VCC_FORCE_AV1);
        QCOMPARE(prefs->rendererForHost(fpB), StreamingPreferences::RS_VULKAN);
        QCOMPARE(prefs->losslessDecoderForHost(fpB), StreamingPreferences::LDM_CPU);
        QVERIFY(!prefs->hdrForHost(fpB));
        QVERIFY(prefs->yuv444ForHost(fpB));
    }

    void compositeModeMappersAndPrecedence()
    {
        QTemporaryDir profileDir;
        QVERIFY(profileDir.isValid());
        QCoreApplication::setOrganizationName(QStringLiteral("SdsUnitTest"));
        QCoreApplication::setApplicationName(QStringLiteral("CompositeModesTest"));
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, profileDir.path());

        StreamingPreferences* prefs = StreamingPreferences::get();
        prefs->reload();

        // 1. Legacy conflicting flags resolve according to Session runtime precedence
        prefs->enableLosslessMode = true;
        prefs->enableHdr = true;
        prefs->enableYUV444 = true;
        QCOMPARE(prefs->videoMode(), StreamingPreferences::VM_LOSSLESS);

        prefs->enableLosslessMode = false;
        QCOMPARE(prefs->videoMode(), StreamingPreferences::VM_HDR_YUV444);

        prefs->enableYUV444 = false;
        QCOMPARE(prefs->videoMode(), StreamingPreferences::VM_HDR);

        prefs->enableHdr = false;
        prefs->enableYUV444 = true;
        QCOMPARE(prefs->videoMode(), StreamingPreferences::VM_YUV444);

        prefs->enableYUV444 = false;
        QCOMPARE(prefs->videoMode(), StreamingPreferences::VM_STANDARD);

        // 2. Global setVideoMode atomically clears mutually exclusive flags
        struct VideoModeCase {
            StreamingPreferences::VideoMode input;
            StreamingPreferences::VideoMode expectedMode;
            bool lossless;
            bool hdr;
            bool yuv444;
        };
        const VideoModeCase cases[] = {
            { StreamingPreferences::VM_LOSSLESS,            StreamingPreferences::VM_LOSSLESS,   true,  false, false },
            { StreamingPreferences::VM_HDR_YUV444,          StreamingPreferences::VM_HDR_YUV444, false, true,  true  },
            { StreamingPreferences::VM_HDR,                 StreamingPreferences::VM_HDR,        false, true,  false },
            { StreamingPreferences::VM_YUV444,              StreamingPreferences::VM_YUV444,     false, false, true  },
            { StreamingPreferences::VM_ADAPTIVE_REFINEMENT, StreamingPreferences::VM_STANDARD,   false, false, false },
            { StreamingPreferences::VM_STANDARD,            StreamingPreferences::VM_STANDARD,   false, false, false },
        };
        for (const auto& tc : cases) {
            prefs->enableLosslessMode = true;
            prefs->enableHdr = true;
            prefs->enableYUV444 = true;
            prefs->setVideoMode(tc.input);
            QCOMPARE(prefs->videoMode(), tc.expectedMode);
            QCOMPARE(prefs->enableLosslessMode, tc.lossless);
            QCOMPARE(prefs->enableHdr, tc.hdr);
            QCOMPARE(prefs->enableYUV444, tc.yuv444);
        }

        // 3. Per-host VideoMode overrides Global without leakage
        const QString fpA = QStringLiteral("fp_composite_a");
        const QString fpB = QStringLiteral("fp_composite_b");
        const QString fpC = QStringLiteral("fp_composite_c");

        prefs->setVideoMode(StreamingPreferences::VM_LOSSLESS);
        QCOMPARE(prefs->videoModeOverrideState(fpB), -1);
        QCOMPARE(prefs->effectiveVideoModeForHost(fpB), StreamingPreferences::VM_LOSSLESS);

        // Host A explicitly forces Standard even while Global is Lossless
        prefs->setVideoModeForHost(fpA, StreamingPreferences::VM_STANDARD);
        QCOMPARE(prefs->videoModeOverrideState(fpA), static_cast<int>(StreamingPreferences::VM_STANDARD));
        QCOMPARE(prefs->effectiveVideoModeForHost(fpA), StreamingPreferences::VM_STANDARD);
        QVERIFY(!prefs->losslessModeForHost(fpA));
        QVERIFY(!prefs->hdrForHost(fpA));
        QVERIFY(!prefs->yuv444ForHost(fpA));
        QVERIFY(!prefs->adaptiveRefinementForHost(fpA));

        // Host C selects Adaptive Refinement (macOS per-PC mode) even while Global is Lossless
        prefs->setVideoModeForHost(fpC, StreamingPreferences::VM_ADAPTIVE_REFINEMENT);
        QCOMPARE(prefs->videoModeOverrideState(fpC), static_cast<int>(StreamingPreferences::VM_ADAPTIVE_REFINEMENT));
        QCOMPARE(prefs->effectiveVideoModeForHost(fpC), StreamingPreferences::VM_ADAPTIVE_REFINEMENT);
        QVERIFY(prefs->adaptiveRefinementForHost(fpC));
        QVERIFY(!prefs->losslessModeForHost(fpC));
        QVERIFY(!prefs->hdrForHost(fpC));
        QVERIFY(!prefs->yuv444ForHost(fpC));

        prefs->save();
        prefs->reload();
        QCOMPARE(prefs->videoMode(), StreamingPreferences::VM_LOSSLESS);
        QCOMPARE(prefs->effectiveVideoModeForHost(fpA), StreamingPreferences::VM_STANDARD);
        QCOMPARE(prefs->videoModeOverrideState(fpB), -1);
        QCOMPARE(prefs->effectiveVideoModeForHost(fpB), StreamingPreferences::VM_LOSSLESS);
        QCOMPARE(prefs->effectiveVideoModeForHost(fpC), StreamingPreferences::VM_ADAPTIVE_REFINEMENT);

        // Resetting Host A to -1 returns it to Global Default
        prefs->setVideoModeForHost(fpA, -1);
        QCOMPARE(prefs->videoModeOverrideState(fpA), -1);
        QCOMPARE(prefs->effectiveVideoModeForHost(fpA), StreamingPreferences::VM_LOSSLESS);

        // clearHostOverrides clears Host C cleanly
        QVERIFY(prefs->clearHostOverrides(fpC));
        QCOMPARE(prefs->videoModeOverrideState(fpC), -1);
        QCOMPARE(prefs->effectiveVideoModeForHost(fpC), StreamingPreferences::VM_LOSSLESS);

        // 4. VsyncMode transitions
        prefs->setVsyncMode(StreamingPreferences::VSM_VSYNC_FRAME_PACING);
        QCOMPARE(prefs->vsyncMode(), StreamingPreferences::VSM_VSYNC_FRAME_PACING);
        QVERIFY(prefs->enableVsync);
        QVERIFY(prefs->framePacing);

        prefs->setVsyncMode(StreamingPreferences::VSM_VSYNC);
        QCOMPARE(prefs->vsyncMode(), StreamingPreferences::VSM_VSYNC);
        QVERIFY(prefs->enableVsync);
        QVERIFY(!prefs->framePacing);

        prefs->setVsyncMode(StreamingPreferences::VSM_OFF);
        QCOMPARE(prefs->vsyncMode(), StreamingPreferences::VSM_OFF);
        QVERIFY(!prefs->enableVsync);
        QVERIFY(!prefs->framePacing);

        // 5. HostResolutionMode (global + per-host)
        prefs->setHostResolutionMode(StreamingPreferences::HRM_MATCH_REVERT);
        QCOMPARE(prefs->hostResolutionMode(), StreamingPreferences::HRM_MATCH_REVERT);
        QVERIFY(prefs->matchHostResolution);
        QVERIFY(prefs->revertHostResolution);

        QCOMPARE(prefs->hostResolutionModeOverrideState(fpA), -1);
        prefs->setHostResolutionModeForHost(fpA, StreamingPreferences::HRM_OFF);
        QCOMPARE(prefs->hostResolutionModeOverrideState(fpA), static_cast<int>(StreamingPreferences::HRM_OFF));
        QVERIFY(!prefs->matchHostResolutionForHost(fpA));
        QVERIFY(!prefs->effectiveRevertHostResolutionForHost(fpA));

        prefs->setHostResolutionModeForHost(fpA, StreamingPreferences::HRM_MATCH_KEEP);
        QCOMPARE(prefs->hostResolutionModeOverrideState(fpA), static_cast<int>(StreamingPreferences::HRM_MATCH_KEEP));
        QVERIFY(prefs->matchHostResolutionForHost(fpA));
        QVERIFY(!prefs->effectiveRevertHostResolutionForHost(fpA));

        prefs->setHostResolutionModeForHost(fpA, -1);
        QCOMPARE(prefs->hostResolutionModeOverrideState(fpA), -1);
        QVERIFY(prefs->effectiveRevertHostResolutionForHost(fpA));

        prefs->setHostResolutionMode(StreamingPreferences::HRM_OFF);
        QCOMPARE(prefs->hostResolutionMode(), StreamingPreferences::HRM_OFF);
        QVERIFY(!prefs->matchHostResolution);
        QVERIFY(!prefs->revertHostResolution);

        // 6. MicMode transitions
        prefs->setMicMode(StreamingPreferences::MM_ON_ECHO_CANCEL);
        QCOMPARE(prefs->micMode(), StreamingPreferences::MM_ON_ECHO_CANCEL);
        QVERIFY(prefs->micPassthrough);
        QVERIFY(prefs->micEchoCancellation);

        prefs->setMicMode(StreamingPreferences::MM_ON_RAW);
        QCOMPARE(prefs->micMode(), StreamingPreferences::MM_ON_RAW);
        QVERIFY(prefs->micPassthrough);
        QVERIFY(!prefs->micEchoCancellation);

        prefs->setMicMode(StreamingPreferences::MM_OFF);
        QCOMPARE(prefs->micMode(), StreamingPreferences::MM_OFF);
        QVERIFY(!prefs->micPassthrough);

        // 7. FileTransferMode transitions + persistence
        prefs->setFileTransferMode(StreamingPreferences::FTM_AUTO_DOWNLOAD);
        QCOMPARE(prefs->fileTransferMode(), StreamingPreferences::FTM_AUTO_DOWNLOAD);
        QVERIFY(prefs->fileTransfer);
        QVERIFY(prefs->autoDownloadOutbox);

        prefs->setFileTransferMode(StreamingPreferences::FTM_MANUAL);
        QCOMPARE(prefs->fileTransferMode(), StreamingPreferences::FTM_MANUAL);
        QVERIFY(prefs->fileTransfer);
        QVERIFY(!prefs->autoDownloadOutbox);

        prefs->setFileTransferMode(StreamingPreferences::FTM_OFF);
        QCOMPARE(prefs->fileTransferMode(), StreamingPreferences::FTM_OFF);
        QVERIFY(!prefs->fileTransfer);

        prefs->save();
        prefs->reload();
        QCOMPARE(prefs->vsyncMode(), StreamingPreferences::VSM_OFF);
        QCOMPARE(prefs->hostResolutionMode(), StreamingPreferences::HRM_OFF);
        QCOMPARE(prefs->micMode(), StreamingPreferences::MM_OFF);
        QCOMPARE(prefs->fileTransferMode(), StreamingPreferences::FTM_OFF);
    }

    void exclusivityOverridesAndPerPcCounts()
    {
        QTemporaryDir profileDir;
        QVERIFY(profileDir.isValid());
        QCoreApplication::setOrganizationName(QStringLiteral("SdsUnitTest"));
        QCoreApplication::setApplicationName(QStringLiteral("ExclusivityOverridesTest"));
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, profileDir.path());

        StreamingPreferences* prefs = StreamingPreferences::get();
        prefs->reload();
        prefs->hostLosslessModeOverrides.clear();
        prefs->hostAdaptiveRefinement.clear();
        prefs->hostMatchResolutionOverrides.clear();
        prefs->hostRevertResolutionOverrides.clear();
        prefs->hostLosslessDecoderOverrides.clear();
        prefs->hostPlayAudioOverrides.clear();
        prefs->hostGameOptimizationsOverrides.clear();
        prefs->hostQuitAppAfterOverrides.clear();
        prefs->hostVideoDecoderOverrides.clear();
        prefs->hostVideoCodecOverrides.clear();
        prefs->hostRendererOverrides.clear();
        prefs->hostEncoderOverrides.clear();
        prefs->hostHdrOverrides.clear();
        prefs->hostYuv444Overrides.clear();

        // 1. 10-bit HDR modes auto-override global and per-PC H.264 codec selection
        prefs->setVideoMode(StreamingPreferences::VM_STANDARD);
        prefs->videoCodecConfig = StreamingPreferences::VCC_FORCE_H264;
        QSignalSpy codecSpy(prefs, &StreamingPreferences::videoCodecConfigChanged);
        prefs->setVideoMode(StreamingPreferences::VM_HDR);
        QCOMPARE(prefs->videoCodecConfig, StreamingPreferences::VCC_AUTO);
        QCOMPARE(codecSpy.count(), 1);

        prefs->videoCodecConfig = StreamingPreferences::VCC_FORCE_H264;
        prefs->setVideoMode(StreamingPreferences::VM_HDR_YUV444);
        QCOMPARE(prefs->videoCodecConfig, StreamingPreferences::VCC_AUTO);
        QCOMPARE(codecSpy.count(), 2);

        const QString fpHdr = QStringLiteral("fp_excl_hdr");
        prefs->setVideoCodecOverride(fpHdr, StreamingPreferences::VCC_FORCE_H264);
        QCOMPARE(prefs->videoCodecOverrideState(fpHdr), static_cast<int>(StreamingPreferences::VCC_FORCE_H264));
        prefs->setVideoModeForHost(fpHdr, StreamingPreferences::VM_HDR);
        QVERIFY(prefs->videoCodecForHost(fpHdr) != StreamingPreferences::VCC_FORCE_H264);

        // Inherited global VCC_FORCE_H264 is also overridden to VCC_AUTO when per-PC HDR is enabled
        const QString fpGlobalHdr = QStringLiteral("fp_excl_global_hdr");
        prefs->setVideoMode(StreamingPreferences::VM_STANDARD);
        prefs->videoCodecConfig = StreamingPreferences::VCC_FORCE_H264;
        QCOMPARE(prefs->videoCodecOverrideState(fpGlobalHdr), -1);
        QCOMPARE(prefs->videoCodecForHost(fpGlobalHdr), StreamingPreferences::VCC_FORCE_H264);
        prefs->setVideoModeForHost(fpGlobalHdr, StreamingPreferences::VM_HDR);
        QCOMPARE(prefs->videoCodecOverrideState(fpGlobalHdr), static_cast<int>(StreamingPreferences::VCC_AUTO));
        QCOMPARE(prefs->videoCodecForHost(fpGlobalHdr), StreamingPreferences::VCC_AUTO);
        QVERIFY(prefs->clearHostOverrides(fpGlobalHdr));
        prefs->videoCodecConfig = StreamingPreferences::VCC_AUTO;

        // 2. Adaptive Lossless Text forces effective host resolution matching on Darwin
        //    (and defaults to revert=true when HRM_OFF was selected, while preserving HRM_MATCH_KEEP -> revert=false)
        const QString fpAdapt = QStringLiteral("fp_excl_adapt");
        prefs->setHostResolutionMode(StreamingPreferences::HRM_OFF);
        prefs->setVideoModeForHost(fpAdapt, StreamingPreferences::VM_ADAPTIVE_REFINEMENT);
#ifdef Q_OS_DARWIN
        QVERIFY(prefs->effectiveMatchHostResolutionForHost(fpAdapt));
        QVERIFY(prefs->effectiveRevertHostResolutionForHost(fpAdapt));
#else
        QCOMPARE(prefs->effectiveMatchHostResolutionForHost(fpAdapt), prefs->matchHostResolutionForHost(fpAdapt));
#endif
        prefs->setHostResolutionModeForHost(fpAdapt, StreamingPreferences::HRM_MATCH_KEEP);
        QVERIFY(prefs->effectiveMatchHostResolutionForHost(fpAdapt));
        QVERIFY(!prefs->effectiveRevertHostResolutionForHost(fpAdapt));

        prefs->setHostResolutionModeForHost(fpAdapt, StreamingPreferences::HRM_MATCH_REVERT);
        QVERIFY(prefs->effectiveMatchHostResolutionForHost(fpAdapt));
        QVERIFY(prefs->effectiveRevertHostResolutionForHost(fpAdapt));

        QVERIFY(prefs->clearHostOverrides(fpHdr));
        QVERIFY(prefs->clearHostOverrides(fpAdapt));

        // 3. Per-PC override counts, hasAnyPerPcLossyOverride, and perPcOverridesChanged signal
        QSignalSpy perPcSpy(prefs, &StreamingPreferences::perPcOverridesChanged);
        const int revBefore = prefs->perPcOverridesRevision();

        QCOMPARE(prefs->perPcOverrideCount(QStringLiteral("videoMode")), 0);
        QVERIFY(!prefs->hasAnyPerPcLossyOverride());

        const QString fp1 = QStringLiteral("fp_count_1");
        const QString fp2 = QStringLiteral("fp_count_2");

        prefs->setVideoMode(StreamingPreferences::VM_LOSSLESS);
        prefs->setVideoModeForHost(fp1, StreamingPreferences::VM_LOSSLESS);
        QCOMPARE(prefs->perPcOverrideCount(QStringLiteral("videoMode")), 1);
        QVERIFY(!prefs->hasAnyPerPcLossyOverride());
        QVERIFY(perPcSpy.count() >= 1);
        QVERIFY(prefs->perPcOverridesRevision() > revBefore);

        prefs->setVideoModeForHost(fp2, StreamingPreferences::VM_STANDARD);
        QCOMPARE(prefs->perPcOverrideCount(QStringLiteral("videoMode")), 2);
        QVERIFY(prefs->hasAnyPerPcLossyOverride());

        prefs->setHostResolutionModeForHost(fp1, StreamingPreferences::HRM_MATCH_REVERT);
        prefs->setLosslessDecoderOverride(fp1, StreamingPreferences::LDM_GPU);
        prefs->setPlayAudioOnHostOverride(fp1, 1);
        prefs->setGameOptimizationsOverride(fp1, 1);
        prefs->setQuitAppAfterOverride(fp1, 1);
        prefs->setVideoDecoderOverride(fp1, StreamingPreferences::VDS_FORCE_HARDWARE);
        prefs->setVideoCodecOverride(fp1, StreamingPreferences::VCC_FORCE_HEVC);
        prefs->setRendererOverride(fp1, StreamingPreferences::RS_METAL);
        prefs->setHostEncoderForHost(fp1, StreamingPreferences::HEC_SOFTWARE);

        QCOMPARE(prefs->perPcOverrideCount(QStringLiteral("hostResolution")), 1);
        QCOMPARE(prefs->perPcOverrideCount(QStringLiteral("losslessDecoder")), 1);
        QCOMPARE(prefs->perPcOverrideCount(QStringLiteral("muteHostSpeakers")), 1);
        QCOMPARE(prefs->perPcOverrideCount(QStringLiteral("gameOptimizations")), 1);
        QCOMPARE(prefs->perPcOverrideCount(QStringLiteral("quitAppAfter")), 1);
        QCOMPARE(prefs->perPcOverrideCount(QStringLiteral("videoDecoder")), 1);
        QCOMPARE(prefs->perPcOverrideCount(QStringLiteral("videoCodec")), 1);
        QCOMPARE(prefs->perPcOverrideCount(QStringLiteral("renderer")), 1);
        QCOMPARE(prefs->perPcOverrideCount(QStringLiteral("hostEncoder")), 1);
        QCOMPARE(prefs->perPcOverrideCount(QStringLiteral("unknownCategory")), 0);

        QVERIFY(prefs->clearHostOverrides(fp1));
        QVERIFY(prefs->clearHostOverrides(fp2));
        QCOMPARE(prefs->perPcOverrideCount(QStringLiteral("videoMode")), 0);
        QVERIFY(!prefs->hasAnyPerPcLossyOverride());

        // 4. Toggling global VideoMode to/from VM_LOSSLESS emits perPcOverridesChanged and
        //    recomputes hasAnyPerPcLossyOverride() when a PC only overrides codec/decoder/renderer
        const QString fpCodecOnly = QStringLiteral("fp_codec_only");
        prefs->setVideoMode(StreamingPreferences::VM_STANDARD);
        prefs->setVideoCodecOverride(fpCodecOnly, StreamingPreferences::VCC_FORCE_HEVC);
        QVERIFY(prefs->hasAnyPerPcLossyOverride());

        QSignalSpy losslessFlipSpy(prefs, &StreamingPreferences::perPcOverridesChanged);
        const int revBeforeLosslessFlip = prefs->perPcOverridesRevision();
        prefs->setVideoMode(StreamingPreferences::VM_LOSSLESS);
        QCOMPARE(losslessFlipSpy.count(), 1);
        QVERIFY(prefs->perPcOverridesRevision() > revBeforeLosslessFlip);
        QVERIFY(!prefs->hasAnyPerPcLossyOverride());

        const int revBeforeStandardFlip = prefs->perPcOverridesRevision();
        prefs->setVideoMode(StreamingPreferences::VM_STANDARD);
        QCOMPARE(losslessFlipSpy.count(), 2);
        QVERIFY(prefs->perPcOverridesRevision() > revBeforeStandardFlip);
        QVERIFY(prefs->hasAnyPerPcLossyOverride());

        QVERIFY(prefs->clearHostOverrides(fpCodecOnly));
        QVERIFY(!prefs->hasAnyPerPcLossyOverride());
    }

    void shortcutTranslationDefaultsMigrationAndOverrides()
    {
        QTemporaryDir dir1;
        QVERIFY(dir1.isValid());
        QCoreApplication::setOrganizationName(QStringLiteral("SdsUnitTest"));
        QCoreApplication::setApplicationName(QStringLiteral("ShortcutPrefsFresh"));
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir1.path());

        StreamingPreferences* prefs = StreamingPreferences::get();
        prefs->reload();

        // Locked A1 default: STM_AUTO ("Match remote OS (Idiomatic)")
        QCOMPARE(prefs->shortcutTranslationMode, StreamingPreferences::STM_AUTO);
        QVERIFY(prefs->macMenuShortcutSuppression);
        // Locked A3 defaults: Cmd+Tab & Cmd+Space stay local on macOS
        QVERIFY(!prefs->macCaptureCmdTab);
        QVERIFY(!prefs->macCaptureCmdSpace);

        // Per-PC translation & host OS overrides + clearHostOverrides() + perPcOverrideCount()
        const QString fp = QStringLiteral("fp_shortcut_pc");
        QCOMPARE(prefs->effectiveShortcutTranslationMode(fp), StreamingPreferences::STM_AUTO);
        prefs->setShortcutTranslationOverride(fp, StreamingPreferences::STM_OFF);
        QCOMPARE(prefs->effectiveShortcutTranslationMode(fp), StreamingPreferences::STM_OFF);
        prefs->setHostOsOverride(fp, QStringLiteral("WINDOWS"));
        QCOMPARE(prefs->hostOsOverride(fp), QStringLiteral("windows"));
        QCOMPARE(prefs->effectiveHostOs(fp, QStringLiteral("linux")), QStringLiteral("windows"));
        QCOMPARE(prefs->perPcOverrideCount(QStringLiteral("shortcutTranslation")), 1);

        QVERIFY(prefs->clearHostOverrides(fp));
        QCOMPARE(prefs->perPcOverrideCount(QStringLiteral("shortcutTranslation")), 0);
        QCOMPARE(prefs->effectiveShortcutTranslationMode(fp), StreamingPreferences::STM_AUTO);
        QCOMPARE(prefs->effectiveHostOs(fp, QStringLiteral("linux")), QStringLiteral("linux"));

        // Conflict snoozing map
        prefs->setShortcutConflictIgnored(QStringLiteral("macos.sym_79"), QStringLiteral("sym:79:123:4096"), true);
        QCOMPARE(prefs->ignoredShortcutConflicts.value(QStringLiteral("macos.sym_79")).toString(),
                 QStringLiteral("sym:79:123:4096"));
        prefs->setShortcutConflictIgnored(QStringLiteral("macos.sym_79"), QStringLiteral("sym:79:123:4096"), false);
        QVERIFY(!prefs->ignoredShortcutConflicts.contains(QStringLiteral("macos.sym_79")));

        // Legacy swapcmdctrl=true without shortcuttranslation migrates to STM_SWAP_CMD_CTRL
        QTemporaryDir dirLegacy;
        QVERIFY(dirLegacy.isValid());
        QCoreApplication::setApplicationName(QStringLiteral("ShortcutPrefsLegacySwap"));
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dirLegacy.path());
        {
            QSettings legacySettings;
            legacySettings.setValue(QStringLiteral("swapcmdctrl"), true);
            legacySettings.sync();
        }
        prefs->reload();
        QCOMPARE(prefs->shortcutTranslationMode, StreamingPreferences::STM_SWAP_CMD_CTRL);
    }

private:
    QString m_OrigOrg;
    QString m_OrigApp;
    QSettings::Format m_OrigFormat = QSettings::NativeFormat;
};

int runPreferencesTests(int argc, char** argv)
{
    TestPreferences test;
    return QTest::qExec(&test, argc, argv);
}

#include "tst_preferences.moc"
