/*
 * secure-desktop-stream: environment allowlist for the macOS bundle launcher.
 *
 * The bundle is signed ad hoc with disable-library-validation, so any library a variable
 * points Qt, SDL (even from a constructor that runs before main()), OpenSSL, Vulkan or
 * FFmpeg at would load into the app. The launcher (Contents/MacOS/Moonlight) therefore
 * starts the real binary with only the variables below instead of filtering a denylist.
 *
 * Plain C, no allocation: shared by the launcher and the unit tests.
 */
#ifndef SDS_LAUNCHER_ENV_H
#define SDS_LAUNCHER_ENV_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Name of the real application binary next to the launcher. */
#define SDS_LAUNCHER_TARGET "Moonlight-bin"

/*
 * Copies into out (up to out_capacity - 1 entries, NULL-terminated) the "NAME=value"
 * strings of envp whose NAME is allowed: HOME, USER, LOGNAME, TMPDIR, PATH, SHELL, LANG,
 * LC_*, TZ, COMMAND_MODE, __CF_USER_TEXT_ENCODING, XPC_SERVICE_NAME and XPC_FLAGS. Only
 * when portable_mode is non-zero (portable.dat in the working directory), the smoke-test
 * switches SDS_STARTUP_SMOKE_TEST, QML_IMPORT_TRACE and QT_DEBUG_PLUGINS (log output only)
 * are kept too. Only the first entry of a name is kept. The strings are not copied.
 * Returns the number of entries written.
 */
size_t sds_launcher_filter_env(char* const* envp, int portable_mode,
                               const char** out, size_t out_capacity);

/* Non-zero if a variable with this exact name would be kept. */
int sds_launcher_env_name_allowed(const char* name, size_t name_len, int portable_mode);

#ifdef __cplusplus
}
#endif

#endif /* SDS_LAUNCHER_ENV_H */
