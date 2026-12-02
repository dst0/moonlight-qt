#include "launcher_env.h"

#include <string.h>

static const char* const kAllowed[] = {
    "HOME", "USER", "LOGNAME", "TMPDIR", "PATH", "SHELL", "LANG", "TZ", "COMMAND_MODE",
    "__CF_USER_TEXT_ENCODING", "XPC_SERVICE_NAME", "XPC_FLAGS",
};

/* Only in portable mode, where settings and the Keychain identity are isolated */
static const char* const kPortableOnly[] = {
    "SDS_STARTUP_SMOKE_TEST", "QML_IMPORT_TRACE", "QT_DEBUG_PLUGINS",
};

static int name_is(const char* name, size_t len, const char* candidate)
{
    return strlen(candidate) == len && memcmp(name, candidate, len) == 0;
}

int sds_launcher_env_name_allowed(const char* name, size_t len, int portable_mode)
{
    size_t i;
    if (name == NULL || len == 0) {
        return 0;
    }
    for (i = 0; i < sizeof(kAllowed) / sizeof(kAllowed[0]); ++i) {
        if (name_is(name, len, kAllowed[i])) {
            return 1;
        }
    }
    /* Locale categories: LC_ALL, LC_CTYPE, ... (letters and '_' only) */
    if (len > 3 && memcmp(name, "LC_", 3) == 0) {
        for (i = 3; i < len; ++i) {
            const char c = name[i];
            if (!((c >= 'A' && c <= 'Z') || c == '_')) {
                return 0;
            }
        }
        return 1;
    }
    if (portable_mode) {
        for (i = 0; i < sizeof(kPortableOnly) / sizeof(kPortableOnly[0]); ++i) {
            if (name_is(name, len, kPortableOnly[i])) {
                return 1;
            }
        }
    }
    return 0;
}

size_t sds_launcher_filter_env(char* const* envp, int portable_mode,
                               const char** out, size_t out_capacity)
{
    size_t count = 0;
    size_t i, j;
    if (out == NULL || out_capacity == 0) {
        return 0;
    }
    for (i = 0; envp != NULL && envp[i] != NULL && count + 1 < out_capacity; ++i) {
        const char* entry = envp[i];
        const char* eq = strchr(entry, '=');
        size_t len;
        int duplicate = 0;
        if (eq == NULL) {
            continue;
        }
        len = (size_t)(eq - entry);
        if (!sds_launcher_env_name_allowed(entry, len, portable_mode)) {
            continue;
        }
        for (j = 0; j < count; ++j) {
            if (strncmp(out[j], entry, len + 1) == 0) {
                duplicate = 1;
                break;
            }
        }
        if (!duplicate) {
            out[count++] = entry;
        }
    }
    out[count] = NULL;
    return count;
}
