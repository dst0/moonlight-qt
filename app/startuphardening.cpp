#include "startuphardening.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>

#include <openssl/crypto.h>
#if OPENSSL_VERSION_NUMBER < 0x10100000L
#include <openssl/conf.h>
#endif

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#ifdef Q_OS_UNIX
#include <dlfcn.h>
extern char** environ;
#endif
#ifdef Q_OS_DARWIN
#include <mach-o/dyld.h>
#include <climits>
#include <cstdlib>
#endif

namespace {

// Variables that point a library at code, plugins or code-selecting configuration.
const char* const kScrubbed[] = {
    // Qt: plugin and QML import search paths, plugins chosen by name, style and font folders,
    // the Vulkan loader library and the scene graph backend that would load it
    "QT_PLUGIN_PATH", "QT_QPA_PLATFORM_PLUGIN_PATH", "QT_QPA_PLATFORMTHEME", "QT_VULKAN_LIB",
    "QSG_RHI_BACKEND", "QT_OPENGL",
    "QT_QPA_GENERIC_PLUGINS", "QT_QPA_FONTDIR", "QT_STYLE_OVERRIDE", "QT_IM_MODULE",
    "QT_IM_MODULES", "QT_QUICK_BACKEND", "QMLSCENE_DEVICE", "QT_QUICK_CONTROLS_STYLE",
    "QT_QUICK_CONTROLS_STYLE_PATH", "QT_QUICK_CONTROLS_CONF", "QML_IMPORT_PATH",
    "QML2_IMPORT_PATH",
    // SDL2 / sdl2-compat / SDL3: library overrides and loaders
    "SDL_DYNAMIC_API", "SDL3_DYNAMIC_API", "SDL_VIDEO_GL_DRIVER", "SDL_VIDEO_EGL_DRIVER",
    "SDL_OPENGL_LIBRARY", "SDL_OPENGLES_LIBRARY", "SDL_EGL_LIBRARY", "SDL_VULKAN_LIBRARY",
    "SDL_GAMECONTROLLERCONFIG", "SDL_GAMECONTROLLERCONFIG_FILE",
    // OpenSSL: configuration (which can load provider modules) and module folders
    "OPENSSL_CONF", "OPENSSL_CONF_INCLUDE", "OPENSSL_MODULES", "OPENSSL_ENGINES",
    // Vulkan loader (drivers and layers), VA-API / VDPAU drivers, GL / EGL vendor libraries
    "VK_ICD_FILENAMES", "VK_DRIVER_FILES", "VK_ADD_DRIVER_FILES", "VK_LAYER_PATH",
    "VK_ADD_LAYER_PATH", "VK_IMPLICIT_LAYER_PATH", "VK_ADD_IMPLICIT_LAYER_PATH",
    "VK_INSTANCE_LAYERS", "VK_LOADER_LAYERS_ENABLE", "VK_LOADER_DRIVERS_SELECT",
    "LIBVA_DRIVER_NAME", "LIBVA_DRIVERS_PATH", "VDPAU_DRIVER", "VDPAU_DRIVER_PATH",
    "LIBGL_DRIVERS_PATH", "__EGL_VENDOR_LIBRARY_FILENAMES", "__EGL_VENDOR_LIBRARY_DIRS",
    "__GLX_VENDOR_LIBRARY_NAME",
};

bool startsWith(const std::string& s, const char* prefix)
{
    return s.compare(0, std::strlen(prefix), prefix) == 0;
}

bool contains(const std::string& s, const char* part)
{
    return s.find(part) != std::string::npos;
}

bool isScrubbed(const std::string& name)
{
    for (const char* v : kScrubbed) {
        if (name == v) {
            return true;
        }
    }
    // Any other SDL library override or dynamic-API switch, and any Vulkan layer/driver list
    if (startsWith(name, "SDL") && (contains(name, "LIBRARY") || contains(name, "DYNAMIC_API"))) {
        return true;
    }
    if (startsWith(name, "VK_") && (contains(name, "LAYER") || contains(name, "DRIVER") || contains(name, "ICD"))) {
        return true;
    }
    return false;
}

} // namespace

bool StartupHardening::isMacBundleExecutablePath(const QString& executablePath)
{
    const QFileInfo exe(executablePath);
    const QDir macOs = exe.dir();
    QDir contents = macOs;
    if (executablePath.isEmpty() || macOs.dirName() != QLatin1String("MacOS") || !contents.cdUp() ||
            contents.dirName() != QLatin1String("Contents")) {
        return false;
    }
    QDir bundle = contents;
    if (!bundle.cdUp() || !bundle.dirName().endsWith(QLatin1String(".app"))) {
        return false;
    }
    return QFileInfo(contents.absoluteFilePath(QStringLiteral("Info.plist"))).isFile();
}

bool StartupHardening::runningFromMacBundle()
{
#ifdef Q_OS_DARWIN
    char path[PATH_MAX];
    char resolved[PATH_MAX];
    uint32_t size = sizeof(path);
    if (_NSGetExecutablePath(path, &size) != 0 || realpath(path, resolved) == nullptr) {
        return false;
    }
    return isMacBundleExecutablePath(QString::fromUtf8(resolved));
#else
    return false;
#endif
}

bool StartupHardening::isScrubbedVariable(const QString& name)
{
    return isScrubbed(name.toStdString());
}

void StartupHardening::scrubEnvironment()
{
    std::vector<std::string> names;
    for (const char* v : kScrubbed) {
        names.emplace_back(v);
    }
#ifdef Q_OS_UNIX
    for (char** e = environ; e != nullptr && *e != nullptr; ++e) {
        const char* eq = std::strchr(*e, '=');
        if (eq != nullptr) {
            std::string name(*e, static_cast<size_t>(eq - *e));
            if (isScrubbed(name)) {
                names.push_back(std::move(name));
            }
        }
    }
#endif
    for (const std::string& name : names) {
        qunsetenv(name.c_str());
    }
}

namespace {
// Identifies the image a function lives in (its load address)
[[maybe_unused]] const void* imageOf(const void* function)
{
#ifdef Q_OS_UNIX
    Dl_info info {};
    if (dladdr(function, &info) != 0 && info.dli_fbase != nullptr) {
        return info.dli_fbase;
    }
#endif
    return function;
}
} // namespace

int StartupHardening::lockDownOpenSsl()
{
    std::set<const void*> done;
    int locked = 0;
#if OPENSSL_VERSION_NUMBER < 0x10100000L
    // OpenSSL before 1.1.0 (the Steam Link SDK ships 1.0.1) reads a configuration file only
    // when OPENSSL_config() is called; OPENSSL_no_config() turns any later call into a no-op.
    OPENSSL_no_config();
    ++locked;
#else
    // The libcrypto this binary links (Qt's OpenSSL TLS backend uses the same image)
    if (OPENSSL_init_crypto(OPENSSL_INIT_NO_LOAD_CONFIG, nullptr) == 1) {
        done.insert(imageOf(reinterpret_cast<const void*>(&OPENSSL_init_crypto)));
        ++locked;
    }
#endif
#if defined(Q_OS_DARWIN) && OPENSSL_VERSION_NUMBER >= 0x10100000L
    // Other libcrypto copies already mapped as dependencies (Homebrew FFmpeg brings another
    // major version): initialize each through its own entry point. RTLD_NOLOAD never maps
    // anything new.
    using InitFn = int (*)(uint64_t, const void*);
    const uint32_t count = _dyld_image_count();
    for (uint32_t i = 0; i < count; ++i) {
        const char* path = _dyld_get_image_name(i);
        if (path == nullptr) {
            continue;
        }
        const char* base = std::strrchr(path, '/');
        base = base != nullptr ? base + 1 : path;
        // The system's own libcrypto (LibreSSL in /usr/lib, used by Apple frameworks) only
        // reads root-owned configuration; leave it alone.
        if (std::strncmp(base, "libcrypto", 9) != 0 ||
                std::strncmp(path, "/usr/lib/", 9) == 0 || std::strncmp(path, "/System/", 8) == 0) {
            continue;
        }
        void* handle = dlopen(path, RTLD_NOLOAD | RTLD_LAZY | RTLD_LOCAL);
        if (handle == nullptr) {
            continue;
        }
        auto init = reinterpret_cast<InitFn>(dlsym(handle, "OPENSSL_init_crypto"));
        if (init != nullptr && done.insert(imageOf(reinterpret_cast<const void*>(init))).second &&
                init(OPENSSL_INIT_NO_LOAD_CONFIG, nullptr) == 1) {
            ++locked;
        }
        dlclose(handle);
    }
#endif
    return locked;
}

QString StartupHardening::restrictLibraryPaths(const QString& pluginsDir)
{
    QString dir = pluginsDir;
#ifdef Q_OS_DARWIN
    if (dir.isEmpty() && QCoreApplication::instance() != nullptr &&
            isMacBundleExecutablePath(QCoreApplication::applicationFilePath())) {
        dir = QDir(QCoreApplication::applicationDirPath()).absoluteFilePath(QStringLiteral("../PlugIns"));
    }
#endif
    if (dir.isEmpty()) {
        return QString();
    }
    const QString canonical = QFileInfo(dir).canonicalFilePath();
    const QString path = canonical.isEmpty() ? QDir::cleanPath(dir) : canonical;
    QCoreApplication::setLibraryPaths({ path });
    return path;
}
