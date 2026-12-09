#pragma once

// secure-desktop-stream: process-start hardening. The macOS bundle is signed ad hoc, which
// needs the disable-library-validation entitlement, so dyld would load any dylib the process
// opens. These steps close the ways another local program could make the app open one: the
// environment (open --env), the command line (open --args), Qt's plugin search outside the
// bundle, and OpenSSL config files that name provider modules.

#include <QString>
#include <QStringList>

namespace StartupHardening {

// True for the executable of a macOS app bundle: <Name>.app/Contents/MacOS/<exe> with
// Contents/Info.plist present. Pure path check plus that one file test.
bool isMacBundleExecutablePath(const QString& executablePath);

// True when this process runs from a macOS app bundle (decided from the executable path the
// kernel reports, without Qt). The steps below are used for that case only. On other
// platforms and for development builds they are not used (they would break legitimate
// setups such as input methods, VA-API driver choice or distribution Qt builds).
bool runningFromMacBundle();

// macOS bundle only: unsets every environment variable that makes Qt, SDL, OpenSSL, Vulkan,
// VA-API/VDPAU or the GL/EGL loaders load code (or code-selecting configuration) from a place
// the environment chooses. Call first thing in main(), before Qt, SDL or OpenSSL are used.
// It cannot reach code that runs before main(); the bundled SDL3 therefore has its dynamic
// API (SDL3_DYNAMIC_API) compiled out.
void scrubEnvironment();

// True if scrubEnvironment() removes the variable with this name.
bool isScrubbedVariable(const QString& name);

// Initializes every libcrypto image in the process with OPENSSL_INIT_NO_LOAD_CONFIG, so no
// OpenSSL configuration file (and no provider module it could name) is ever read, not even
// when Qt's TLS backend or FFmpeg initialize OpenSSL later. Returns the number of libcrypto
// images locked down. Call in main() before anything uses OpenSSL.
int lockDownOpenSsl();

// Command line (every platform, review F3). QGuiApplication reads its own options from argv
// (-platformpluginpath, -platformtheme, -plugin, -qwindowicon, xcb's -display, ...) anywhere,
// also after "--", and loads plugins inside its constructor, before restrictLibraryPaths().
// main() therefore gives Qt argv[0] only, and the app's own parsers (stream, pair, quit,
// list) read the saved original arguments.

// Returns a safe argv[0] pointer for QGuiApplication: `argv[0]` when `argc > 0`, `argv != nullptr`,
// and `argv[0] != nullptr`, or a stable non-null empty string `""` otherwise.
char* safeQtArg0(int argc, char** argv);

// The process arguments as QCoreApplication::arguments() would return them for the real
// argv: on Windows from GetCommandLineW() (so non-ANSI characters survive), elsewhere decoded
// with fromLocal8Bit(). Call after the application object exists.
QStringList processArguments(int argc, char** argv);

// The arguments without the options Qt, its platform plugins and AppKit (macOS: -NS..., -Apple...
// and -psn_...) would have taken, with their values; nothing after a "--" is removed (those
// are positional for the app's parsers). Qt never sees them any more, and the app's parsers
// would refuse them as unknown options. `droppedNames` receives the removed option names
// only, never their values.
QStringList withoutToolkitOptions(const QStringList& args, QStringList* droppedNames = nullptr);

// After the application object exists: restricts Qt's plugin search to the bundle's PlugIns
// folder (macOS .app only; elsewhere, or for an empty argument outside a bundle, nothing
// changes). Returns the plugin folder now in use, or an empty string.
QString restrictLibraryPaths(const QString& pluginsDir = QString());

} // namespace StartupHardening
