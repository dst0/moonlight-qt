/*
 * secure-desktop-stream: macOS bundle launcher (Contents/MacOS/Moonlight, CFBundleExecutable).
 *
 * Replaces the process with the real application binary (Contents/MacOS/Moonlight-bin, by
 * its absolute path next to this launcher) and an allowlisted environment, so no variable
 * can point Qt, SDL, OpenSSL, Vulkan or FFmpeg at foreign code, not even code that runs
 * before the application's main(). Links only libSystem. The PID, argv and the app bundle
 * stay the same across the exec.
 *
 * Build: clang -O2 -o Moonlight launcher.c launcher_env.c
 */
#include "launcher_env.h"

#include <errno.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

extern char** environ;

#define SDS_LAUNCHER_MAX_ENV 256

int main(int argc, char** argv)
{
    char self[PATH_MAX];
    char resolved[PATH_MAX];
    char target[PATH_MAX];
    uint32_t size = sizeof(self);
    const char* env[SDS_LAUNCHER_MAX_ENV];
    struct stat st;
    char* slash;
    int portable;
    (void)argc;

    if (_NSGetExecutablePath(self, &size) != 0 || realpath(self, resolved) == NULL) {
        fprintf(stderr, "Moonlight launcher: cannot determine its own location\n");
        return 127;
    }
    slash = strrchr(resolved, '/');
    if (slash == NULL) {
        return 127;
    }
    *slash = '\0';
    if (snprintf(target, sizeof(target), "%s/%s", resolved, SDS_LAUNCHER_TARGET) >= (int)sizeof(target) ||
            stat(target, &st) != 0 || !S_ISREG(st.st_mode)) {
        fprintf(stderr, "Moonlight launcher: %s/%s is missing\n", resolved, SDS_LAUNCHER_TARGET);
        return 127;
    }

    /* Same test as the application: portable.dat in the working directory */
    portable = access("portable.dat", F_OK) == 0;
    sds_launcher_filter_env(environ, portable, env, SDS_LAUNCHER_MAX_ENV);

    execve(target, argv, (char* const*)env);
    fprintf(stderr, "Moonlight launcher: cannot start %s: %s\n", target, strerror(errno));
    return 127;
}
