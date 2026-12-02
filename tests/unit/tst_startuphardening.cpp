// Process-start hardening (re-review 3): environment variables that point Qt, SDL or OpenSSL
// at foreign code are dropped, plugins come only from the bundle, OpenSSL never reads a
// config file, and Qt Quick's pipeline cache is off. Library paths and OpenSSL state are per
// process, so the runtime checks run the test binary itself as a child.

#include <QtTest>

#include <QProcess>
#include <QSslSocket>
#include <QTemporaryDir>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>

#include <cstdio>
#include <cstring>
#include <vector>
#include <dlfcn.h>

#ifdef Q_OS_DARWIN
#include <mach-o/dyld.h>
#endif

#include "deploy/mac/launcher_env.h"
#include "gui/qmlnetworkpolicy.h"
#include "startuphardening.h"
#include "tests.h"

namespace {

// Restores a set of environment variables when it goes out of scope
class EnvGuard
{
public:
    explicit EnvGuard(const QList<QByteArray>& names)
    {
        for (const QByteArray& name : names) {
            m_Saved.append({ name, qEnvironmentVariableIsSet(name.constData()), qgetenv(name.constData()) });
        }
    }
    ~EnvGuard()
    {
        for (const auto& s : m_Saved) {
            if (s.wasSet) {
                qputenv(s.name.constData(), s.value);
            }
            else {
                qunsetenv(s.name.constData());
            }
        }
    }

private:
    struct Saved
    {
        QByteArray name;
        bool wasSet;
        QByteArray value;
    };
    QList<Saved> m_Saved;
};

int libcryptoImages()
{
    int n = 0;
#ifdef Q_OS_DARWIN
    for (uint32_t i = 0; i < _dyld_image_count(); ++i) {
        const char* path = _dyld_get_image_name(i);
        const char* base = path ? std::strrchr(path, '/') : nullptr;
        if (base != nullptr && std::strncmp(base + 1, "libcrypto", 9) == 0) {
            ++n;
        }
    }
#endif
    return n;
}

QString childOutput(const QStringList& args)
{
    QProcess p;
    p.start(QCoreApplication::applicationFilePath(), args);
    if (!p.waitForFinished(120000)) {
        p.kill();
        return QStringLiteral("timeout");
    }
    return QString::fromUtf8(p.readAllStandardOutput()) + QString::fromUtf8(p.readAllStandardError());
}

QString field(const QString& output, const QString& key)
{
    for (const QString& line : output.split(QLatin1Char('\n'))) {
        if (line.startsWith(key + QLatin1Char('='))) {
            return line.mid(key.size() + 1).trimmed();
        }
    }
    return QString();
}

const QList<QByteArray> kRequiredScrub = {
    "QT_PLUGIN_PATH", "QT_QPA_PLATFORM_PLUGIN_PATH", "QML_IMPORT_PATH", "QML2_IMPORT_PATH",
    "QT_QPA_PLATFORMTHEME", "QT_STYLE_OVERRIDE", "SDL_DYNAMIC_API", "SDL3_DYNAMIC_API",
    "OPENSSL_CONF", "OPENSSL_MODULES", "OPENSSL_ENGINES", "QT_QUICK_CONTROLS_STYLE_PATH",
    "QT_QPA_GENERIC_PLUGINS", "QT_QUICK_BACKEND", "SDL_OPENGL_LIBRARY", "SDL_VULKAN_LIBRARY",
    "SDL_VIDEO_GL_DRIVER", "SDL_GAMECONTROLLERCONFIG_FILE", "VK_ICD_FILENAMES", "VK_LAYER_PATH",
    // Not listed by name: caught by the SDL/Vulkan patterns
    "SDL2COMPAT_SOME_LIBRARY", "SDL_FUTURE_LIBRARY", "VK_ADD_FUTURE_LAYER_PATH",
};

} // namespace

class TestStartupHardening : public QObject
{
    Q_OBJECT

private slots:
    void environmentIsScrubbed()
    {
        QList<QByteArray> all = kRequiredScrub;
        all << "SDS_TEST_KEEP_ME" << "SDL_VIDEODRIVER";
        EnvGuard guard(all);
        for (const QByteArray& name : kRequiredScrub) {
            qputenv(name.constData(), "/tmp/planted-by-another-app");
        }
        qputenv("SDS_TEST_KEEP_ME", "1");
        qputenv("SDL_VIDEODRIVER", "cocoa"); // selects a built-in driver by name, no code path

        StartupHardening::scrubEnvironment();

        for (const QByteArray& name : kRequiredScrub) {
            QVERIFY2(!qEnvironmentVariableIsSet(name.constData()), name.constData());
            QVERIFY2(StartupHardening::isScrubbedVariable(QString::fromLatin1(name)), name.constData());
        }
        QCOMPARE(qgetenv("SDS_TEST_KEEP_ME"), QByteArray("1"));
        QCOMPARE(qgetenv("SDL_VIDEODRIVER"), QByteArray("cocoa"));
        QVERIFY(!StartupHardening::isScrubbedVariable(QStringLiteral("HOME")));
    }

    void qtQuickPipelineCacheIsDisabled()
    {
        EnvGuard guard({ "QSG_RHI_DISABLE_DISK_CACHE", "QSG_RHI_PIPELINE_CACHE_LOAD",
                         "QSG_RHI_PIPELINE_CACHE_SAVE", "QML_DISABLE_DISK_CACHE", "QML_FORCE_DISK_CACHE",
                         "QML_DISK_CACHE", "QML_DISK_CACHE_PATH" });
        qputenv("QSG_RHI_PIPELINE_CACHE_LOAD", "/tmp/planted.qqpc");
        qputenv("QSG_RHI_PIPELINE_CACHE_SAVE", "/tmp/planted.qqpc");
        qunsetenv("QSG_RHI_DISABLE_DISK_CACHE");

        QmlNetworkPolicy::disableDiskCache();

        QCOMPARE(qgetenv("QSG_RHI_DISABLE_DISK_CACHE"), QByteArray("1"));
        QVERIFY(!qEnvironmentVariableIsSet("QSG_RHI_PIPELINE_CACHE_LOAD"));
        QVERIFY(!qEnvironmentVariableIsSet("QSG_RHI_PIPELINE_CACHE_SAVE"));
        QCOMPARE(qgetenv("QML_DISABLE_DISK_CACHE"), QByteArray("1"));
    }

    void pluginPathFromEnvironmentHasNoEffect()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString planted = QFileInfo(dir.path()).canonicalFilePath() + QStringLiteral("/planted-plugins");
        const QString bundlePlugins = QFileInfo(dir.path()).canonicalFilePath() + QStringLiteral("/Bundle.app/Contents/PlugIns");
        QVERIFY(QDir().mkpath(planted + QStringLiteral("/platforms")));
        QVERIFY(QDir().mkpath(bundlePlugins));

        // Control: plain Qt searches the folder the environment names
        const QString plain = childOutput({ QStringLiteral("--sds-plugin-probe"), planted, bundlePlugins, QStringLiteral("plain") });
        QVERIFY2(field(plain, QStringLiteral("PATHS")).split(QLatin1Char('|')).contains(planted), qPrintable(plain));

        // The client: only the bundle's PlugIns folder
        const QString policy = childOutput({ QStringLiteral("--sds-plugin-probe"), planted, bundlePlugins, QStringLiteral("policy") });
        QCOMPARE(field(policy, QStringLiteral("PATHS")), bundlePlugins);
    }

    void launcherEnvironmentAllowlist()
    {
        // Re-review 4: the bundle launcher starts the real binary with an allowlisted
        // environment, so variables read before main() (SDL3_DYNAMIC_API from sdl2-compat's
        // constructor) or missing from any denylist (QT_VULKAN_LIB, QSG_RHI_BACKEND) never
        // reach the app.
        const char* envp[] = {
            "HOME=/Users/someone", "PATH=/usr/bin:/bin", "LANG=en_US.UTF-8", "LC_ALL=C",
            "LC_ctype=x", "LC_=x", "TMPDIR=/var/folders/x/", "TZ=Europe/Kyiv", "SHELL=/bin/zsh",
            "USER=someone", "LOGNAME=someone", "COMMAND_MODE=unix2003",
            "__CF_USER_TEXT_ENCODING=0x1F5:0x0:0x0", "XPC_SERVICE_NAME=application.x",
            "XPC_FLAGS=0x0", "DYLD_INSERT_LIBRARIES=/tmp/evil.dylib", "SDL3_DYNAMIC_API=/tmp/evil.dylib",
            "SDL_DYNAMIC_API=/tmp/evil.dylib", "QT_VULKAN_LIB=/tmp/evil.dylib", "QSG_RHI_BACKEND=vulkan",
            "QT_PLUGIN_PATH=/tmp/evil", "QML_IMPORT_PATH=/tmp/evil", "OPENSSL_CONF=/tmp/evil.cnf",
            "OPENSSL_MODULES=/tmp/evil", "VK_ICD_FILENAMES=/tmp/evil.json", "SDS_STARTUP_SMOKE_TEST=1",
            "QML_IMPORT_TRACE=1", "QT_DEBUG_PLUGINS=1", "HOME=/second-home", "NOEQUALS", "HOMEX=1",
            "=empty", "PATHS=/x", nullptr,
        };
        auto filtered = [&](int portable, size_t capacity) {
            std::vector<const char*> out(capacity, reinterpret_cast<const char*>(1));
            const size_t n = sds_launcher_filter_env(const_cast<char* const*>(envp), portable, out.data(), capacity);
            QStringList result;
            for (size_t i = 0; i < n; ++i) {
                result << QString::fromLatin1(out[i]);
            }
            if (n < capacity) {
                result << (out[n] == nullptr ? QStringLiteral("<null>") : QStringLiteral("<not terminated>"));
            }
            return result;
        };
        const QStringList base = {
            QStringLiteral("HOME=/Users/someone"), QStringLiteral("PATH=/usr/bin:/bin"),
            QStringLiteral("LANG=en_US.UTF-8"), QStringLiteral("LC_ALL=C"),
            QStringLiteral("TMPDIR=/var/folders/x/"), QStringLiteral("TZ=Europe/Kyiv"),
            QStringLiteral("SHELL=/bin/zsh"), QStringLiteral("USER=someone"), QStringLiteral("LOGNAME=someone"),
            QStringLiteral("COMMAND_MODE=unix2003"), QStringLiteral("__CF_USER_TEXT_ENCODING=0x1F5:0x0:0x0"),
            QStringLiteral("XPC_SERVICE_NAME=application.x"), QStringLiteral("XPC_FLAGS=0x0"),
        };
        QCOMPARE(filtered(0, 64), base + QStringList{ QStringLiteral("<null>") });
        const QStringList portable = base + QStringList{ QStringLiteral("SDS_STARTUP_SMOKE_TEST=1"),
                                                         QStringLiteral("QML_IMPORT_TRACE=1"),
                                                         QStringLiteral("QT_DEBUG_PLUGINS=1"),
                                                         QStringLiteral("<null>") };
        QCOMPARE(filtered(1, 64), portable);
        // Truncates (never overflows) and always NULL-terminates
        QCOMPARE(filtered(0, 3), (QStringList{ QStringLiteral("HOME=/Users/someone"),
                                               QStringLiteral("PATH=/usr/bin:/bin"), QStringLiteral("<null>") }));
        QCOMPARE(sds_launcher_filter_env(nullptr, 0, nullptr, 0), size_t(0));

        for (const char* name : { "DYLD_INSERT_LIBRARIES", "SDL3_DYNAMIC_API", "QT_VULKAN_LIB", "QSG_RHI_BACKEND",
                                  "QT_PLUGIN_PATH", "OPENSSL_CONF", "QT_QPA_PLATFORM", "QT_QPA_PLATFORMTHEME" }) {
            QVERIFY2(!sds_launcher_env_name_allowed(name, std::strlen(name), 1), name);
        }
    }

    void macBundleDetectionAndDefaultLibraryPath()
    {
        // The production call restrictLibraryPaths() (no argument) must find the bundle's
        // PlugIns folder by itself; run a copy of this binary inside a fake .app to exercise it.
        QVERIFY(!StartupHardening::runningFromMacBundle()); // the test binary is not in a bundle
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = QFileInfo(dir.path()).canonicalFilePath();
        const QString contents = root + QStringLiteral("/Fake.app/Contents");
        QVERIFY(QDir().mkpath(contents + QStringLiteral("/MacOS")));
        QVERIFY(QDir().mkpath(contents + QStringLiteral("/PlugIns")));
        const QString exe = contents + QStringLiteral("/MacOS/moonlight-unit-tests");
        QVERIFY(QFile::copy(QCoreApplication::applicationFilePath(), exe));
        QVERIFY(QFile::setPermissions(exe, QFile::permissions(exe) | QFileDevice::ExeOwner));

        // No Info.plist yet: not a bundle
        QVERIFY(!StartupHardening::isMacBundleExecutablePath(exe));
        {
            QFile plist(contents + QStringLiteral("/Info.plist"));
            QVERIFY(plist.open(QIODevice::WriteOnly));
            plist.write("<?xml version=\"1.0\"?><plist version=\"1.0\"><dict/></plist>\n");
        }
        QVERIFY(StartupHardening::isMacBundleExecutablePath(exe));
        QVERIFY(!StartupHardening::isMacBundleExecutablePath(contents + QStringLiteral("/Resources/exe")));
        QVERIFY(!StartupHardening::isMacBundleExecutablePath(root + QStringLiteral("/NotApp/Contents/MacOS/exe")));
        QVERIFY(!StartupHardening::isMacBundleExecutablePath(QString()));

        const QString planted = root + QStringLiteral("/planted-plugins");
        QVERIFY(QDir().mkpath(planted + QStringLiteral("/platforms")));
        QProcess p;
        p.start(exe, { QStringLiteral("--sds-plugin-probe"), planted, QString(), QStringLiteral("policy-default") });
        QVERIFY(p.waitForFinished(120000));
        const QString out = QString::fromUtf8(p.readAllStandardOutput()) + QString::fromUtf8(p.readAllStandardError());
        QCOMPARE(field(out, QStringLiteral("BUNDLE")), QStringLiteral("1"));
        QCOMPARE(field(out, QStringLiteral("RESTRICTED")), contents + QStringLiteral("/PlugIns"));
        QCOMPARE(field(out, QStringLiteral("PATHS")), contents + QStringLiteral("/PlugIns"));

        // Outside a bundle the default call changes nothing (development builds, other platforms)
        const QString here = childOutput({ QStringLiteral("--sds-plugin-probe"), planted, QString(), QStringLiteral("policy-default") });
        QCOMPARE(field(here, QStringLiteral("BUNDLE")), QStringLiteral("0"));
        QCOMPARE(field(here, QStringLiteral("RESTRICTED")), QString());
    }

    void openSslNeverLoadsAConfigFile()
    {
        // A config that makes SHA-256 unavailable (default properties fips=yes, no FIPS
        // provider) shows whether OpenSSL read it; a real attack would load a provider module.
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString cnf = dir.filePath(QStringLiteral("openssl.cnf"));
        {
            QFile f(cnf);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("openssl_conf = openssl_init\n[openssl_init]\nalg_section = evp_properties\n"
                    "[evp_properties]\ndefault_properties = \"fips=yes\"\n");
        }
        // A second libcrypto (the bundle carries libcrypto.3 for FFmpeg next to libcrypto.4)
        QString extra;
        for (const char* candidate : { "/opt/homebrew/opt/openssl@3/lib/libcrypto.3.dylib",
                                       "/usr/local/opt/openssl@3/lib/libcrypto.3.dylib" }) {
            if (QFile::exists(QString::fromLatin1(candidate))) {
                extra = QString::fromLatin1(candidate);
                break;
            }
        }

        const QString plain = childOutput({ QStringLiteral("--sds-openssl-probe"), cnf, QStringLiteral("plain"), extra });
        QVERIFY2(field(plain, QStringLiteral("LINKED")) == QLatin1String("fail"),
                 qPrintable(QStringLiteral("control: the planted config was not loaded: ") + plain));
        if (!extra.isEmpty()) {
            QCOMPARE(field(plain, QStringLiteral("EXTRA")), QStringLiteral("fail"));
        }

        // With the lock-down neither copy reads OPENSSL_CONF, even after Qt's TLS backend and
        // explicit OPENSSL_init_ssl()/OPENSSL_INIT_LOAD_CONFIG calls
        const QString policy = childOutput({ QStringLiteral("--sds-openssl-probe"), cnf, QStringLiteral("policy"), extra });
        QCOMPARE(field(policy, QStringLiteral("LINKED")), QStringLiteral("ok"));
        QCOMPARE(field(policy, QStringLiteral("QTTLS")), QStringLiteral("1"));
        QCOMPARE(field(policy, QStringLiteral("NEWIMAGES")), QStringLiteral("0"));
        QCOMPARE(field(policy, QStringLiteral("LOCKED")).toInt(), extra.isEmpty() ? 1 : 2);
        if (!extra.isEmpty()) {
            QCOMPARE(field(policy, QStringLiteral("EXTRA")), QStringLiteral("ok"));
        }
    }
};

int runPluginPathProbe(const char* plantedDir, const char* bundlePlugins, const char* mode)
{
    // mode: "plain" (Qt defaults), "policy" (explicit PlugIns folder) or "policy-default"
    // (the production call without an argument, which must detect the bundle itself)
    const bool policy = std::strcmp(mode, "plain") != 0;
    const bool useDefault = std::strcmp(mode, "policy-default") == 0;
    qputenv("QT_PLUGIN_PATH", plantedDir);
    qputenv("QT_QPA_PLATFORM_PLUGIN_PATH", plantedDir);
    if (policy) {
        StartupHardening::scrubEnvironment();
    }
    int argc = 1;
    char arg0[] = "sds-plugin-probe";
    char* argv[] = { arg0, nullptr };
    QCoreApplication app(argc, argv);
    QString restricted;
    if (policy) {
        restricted = useDefault ? StartupHardening::restrictLibraryPaths()
                                : StartupHardening::restrictLibraryPaths(QString::fromLocal8Bit(bundlePlugins));
    }
    std::printf("BUNDLE=%d\nRESTRICTED=%s\nPATHS=%s\n", StartupHardening::runningFromMacBundle() ? 1 : 0,
                qPrintable(restricted), qPrintable(QCoreApplication::libraryPaths().join(QLatin1Char('|'))));
    std::fflush(stdout);
    return 0;
}

int runOpenSslProbe(const char* cnf, bool policy, const char* extraLib)
{
    qputenv("OPENSSL_CONF", cnf);
    void* extra = (extraLib != nullptr && *extraLib != '\0') ? dlopen(extraLib, RTLD_NOW | RTLD_LOCAL) : nullptr;
    int locked = 0;
    if (policy) {
        StartupHardening::scrubEnvironment();
        qputenv("OPENSSL_CONF", cnf); // only the lock-down may protect from here on
        locked = StartupHardening::lockDownOpenSsl();
    }
    const int imagesBefore = libcryptoImages();

    int argc = 1;
    char arg0[] = "sds-openssl-probe";
    char* argv[] = { arg0, nullptr };
    QCoreApplication app(argc, argv);
    const bool qtTls = QSslSocket::supportsSsl(); // Qt's OpenSSL backend initializes OpenSSL
    OPENSSL_init_ssl(0, nullptr);
    OPENSSL_init_crypto(OPENSSL_INIT_LOAD_CONFIG, nullptr);
    EVP_MD* md = EVP_MD_fetch(nullptr, "SHA256", nullptr);
    std::printf("LINKED=%s\n", md != nullptr ? "ok" : "fail");
    EVP_MD_free(md);

    if (extra != nullptr) {
        using InitFn = int (*)(uint64_t, const void*);
        using FetchFn = void* (*)(void*, const char*, const char*);
        using FreeFn = void (*)(void*);
        auto init = reinterpret_cast<InitFn>(dlsym(extra, "OPENSSL_init_crypto"));
        auto fetch = reinterpret_cast<FetchFn>(dlsym(extra, "EVP_MD_fetch"));
        auto mdFree = reinterpret_cast<FreeFn>(dlsym(extra, "EVP_MD_free"));
        if (init != nullptr && fetch != nullptr && mdFree != nullptr) {
            init(OPENSSL_INIT_LOAD_CONFIG, nullptr);
            void* m = fetch(nullptr, "SHA256", nullptr);
            std::printf("EXTRA=%s\n", m != nullptr ? "ok" : "fail");
            mdFree(m);
        }
    }
    std::printf("LOCKED=%d\nQTTLS=%d\nNEWIMAGES=%d\n", locked, qtTls ? 1 : 0, libcryptoImages() - imagesBefore);
    std::fflush(stdout);
    return 0;
}

int runStartupHardeningTests(int argc, char** argv)
{
    TestStartupHardening tests;
    return QTest::qExec(&tests, argc, argv);
}

#include "tst_startuphardening.moc"
