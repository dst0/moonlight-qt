#pragma once

#include <QtGlobal>

// Each test file provides one entry point that runs its QTest classes
int runCertPinningTests(int argc, char** argv);
int runCnsa2PqcTests(int argc, char** argv);
int runKeyMappingTests(int argc, char** argv);
int runShortcutTranslatorTests(int argc, char** argv);
int runShortcutConflictsTests(int argc, char** argv);
int runLanPolicyTests(int argc, char** argv);
int runSourcePolicyTests(int argc, char** argv);
int runNvHttpTests(int argc, char** argv);
int runPairingTests(int argc, char** argv);
int runBoxArtTests(int argc, char** argv);
int runPreferencesTests(int argc, char** argv);
int runQmlSafetyTests(int argc, char** argv);
// Child-process mode used by tst_qmlsafety (QML disk cache probe)
int runQmlCacheProbe(const char* qmlFile, const char* cacheDir, bool applyPolicy);
int runStartupHardeningTests(int argc, char** argv);
// Child-process modes used by tst_startuphardening
int runPluginPathProbe(const char* plantedDir, const char* bundlePlugins, const char* mode);
int runOpenSslProbe(const char* cnf, bool policy, const char* extraLib);
int runStreamSessionManagerTests(int argc, char** argv);
// Child-process mode used by tst_streamsessionmanager (stream-window command line)
int runStreamWindowProbe(int argc, char** argv);
int runPacked444Tests(int argc, char** argv);
int runAdaptiveRefinementTests(int argc, char** argv);
int runLosslessCodecTests(int argc, char** argv);
int runConnectionFrameStatsTests(int argc, char** argv);
int runUpdateManagerTests(int argc, char** argv);
#ifdef Q_OS_DARWIN
int runKeychainTests(int argc, char** argv);
int runMetalYCoCgRTests(int argc, char** argv);
int runMetalRefinementTests(int argc, char** argv);
#ifdef SDS_HAVE_SUNSHINE_METAL_SHADER
int runMetalLosslessTests(int argc, char** argv);
#endif
#endif
#ifdef Q_OS_LINUX
int runVulkanLosslessTests(int argc, char** argv);
#endif
#ifdef Q_OS_WIN32
int runD3d11LosslessTests(int argc, char** argv);
int runD3d11YCoCgRTests(int argc, char** argv);
#endif
