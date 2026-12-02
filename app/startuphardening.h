#pragma once

// secure-desktop-stream: process-start hardening. The macOS bundle is signed ad hoc, which
// needs the disable-library-validation entitlement, so dyld would load any dylib the process
// opens. These steps close the ways another local program could make the app open one: the
// environment (open --env), Qt's plugin search outside the bundle, and OpenSSL config files
// that name provider modules.

#include <QString>
#include <QStringList>

namespace StartupHardening {

// True for the executable of a macOS app bundle: <Name>.app/Contents/MacOS/<exe> with
// Contents/Info.plist present. Pure path check plus that one file test.
bool isMacBundleExecutablePath(const QString& executablePath);

// True when this process runs from a macOS app bundle (decided from the executable path the
// kernel reports, without Qt). The bundle launcher already starts the binary with an
// allowlisted environment; the steps below are a second layer for that case only. On other
// platforms and for development builds they are not used (they would break legitimate
// setups such as input methods, VA-API driver choice or distribution Qt builds).
bool runningFromMacBundle();

// Second layer behind the bundle launcher (macOS bundle only): unsets every environment
// variable that makes Qt, SDL, OpenSSL, Vulkan, VA-API/VDPAU or the GL/EGL loaders load code
// (or code-selecting configuration) from a place the environment chooses. Call first thing
// in main(), before Qt, SDL or OpenSSL are used.
void scrubEnvironment();

// True if scrubEnvironment() removes the variable with this name.
bool isScrubbedVariable(const QString& name);

// Initializes every libcrypto image in the process with OPENSSL_INIT_NO_LOAD_CONFIG, so no
// OpenSSL configuration file (and no provider module it could name) is ever read, not even
// when Qt's TLS backend or FFmpeg initialize OpenSSL later. Returns the number of libcrypto
// images locked down. Call in main() before anything uses OpenSSL.
int lockDownOpenSsl();

// After the application object exists: restricts Qt's plugin search to the bundle's PlugIns
// folder (macOS .app only; elsewhere, or for an empty argument outside a bundle, nothing
// changes). Returns the plugin folder now in use, or an empty string.
QString restrictLibraryPaths(const QString& pluginsDir = QString());

} // namespace StartupHardening
