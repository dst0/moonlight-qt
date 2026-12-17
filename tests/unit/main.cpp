#include <QAtomicInt>
#include <QGuiApplication>
#include <QSslSocket>
#include <QtGlobal>

#include "tests.h"

QAtomicInt g_AsyncLoggingEnabled;

int main(int argc, char** argv)
{
    // Child mode for tst_qmlsafety: the QML disk cache setting is per process
    if (argc == 5 && qstrcmp(argv[1], "--sds-qml-cache-probe") == 0) {
        return runQmlCacheProbe(argv[2], argv[3], qstrcmp(argv[4], "policy") == 0);
    }
    if (argc == 5 && qstrcmp(argv[1], "--sds-plugin-probe") == 0) {
        return runPluginPathProbe(argv[2], argv[3], argv[4]);
    }
    if (argc >= 4 && qstrcmp(argv[1], "--sds-stream-window-probe") == 0) {
        return runStreamWindowProbe(argc, argv);
    }
    if ((argc == 4 || argc == 5) && qstrcmp(argv[1], "--sds-openssl-probe") == 0) {
        return runOpenSslProbe(argv[2], qstrcmp(argv[3], "policy") == 0, argc == 5 ? argv[4] : "");
    }

    // Qt Quick tests (tst_qmlsafety) need a QGuiApplication; never open a window.
    if (!qEnvironmentVariableIsSet("QT_QPA_PLATFORM")) {
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }
    QGuiApplication app(argc, argv);
#if defined(Q_OS_DARWIN) && QT_VERSION >= QT_VERSION_CHECK(6, 1, 0)
    if (QSslSocket::availableBackends().contains(QStringLiteral("openssl"))) {
        QSslSocket::setActiveBackend(QStringLiteral("openssl"));
    }
#endif

    int failures = 0;
    failures += runLanPolicyTests(argc, argv) != 0;
    failures += runKeyMappingTests(argc, argv) != 0;
    failures += runShortcutTranslatorTests(argc, argv) != 0;
    failures += runShortcutConflictsTests(argc, argv) != 0;
    failures += runCertPinningTests(argc, argv) != 0;
    failures += runSourcePolicyTests(argc, argv) != 0;
#ifdef Q_OS_DARWIN
    failures += runKeychainTests(argc, argv) != 0;
    failures += runMetalYCoCgRTests(argc, argv) != 0;
    failures += runMetalRefinementTests(argc, argv) != 0;
#ifdef SDS_HAVE_SUNSHINE_METAL_SHADER
    failures += runMetalLosslessTests(argc, argv) != 0;
#endif
#endif
#ifdef Q_OS_LINUX
    failures += runVulkanLosslessTests(argc, argv) != 0;
#endif
#ifdef Q_OS_WIN32
    failures += runD3d11LosslessTests(argc, argv) != 0;
    failures += runD3d11YCoCgRTests(argc, argv) != 0;
#endif
    failures += runNvHttpTests(argc, argv) != 0;
    failures += runCnsa2PqcTests(argc, argv) != 0;
    failures += runPairingTests(argc, argv) != 0;
    failures += runBoxArtTests(argc, argv) != 0;
    failures += runPreferencesTests(argc, argv) != 0;
    failures += runQmlSafetyTests(argc, argv) != 0;
    failures += runStartupHardeningTests(argc, argv) != 0;
    failures += runStreamSessionManagerTests(argc, argv) != 0;
    failures += runPacked444Tests(argc, argv) != 0;
    failures += runAdaptiveRefinementTests(argc, argv) != 0;
    failures += runLosslessCodecTests(argc, argv) != 0;
    failures += runConnectionFrameStatsTests(argc, argv) != 0;
    failures += runUpdateManagerTests(argc, argv) != 0;

    qInfo("%s: %d test group(s) failed", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
