#!/usr/bin/env bash
# Startup smoke test for a built macOS bundle, with canary plants.
#
# usage: tests/smoke/macos-bundle-smoke.sh <path/to/Moonlight.app>
#
# Launches the real bundle in portable mode from a fresh temporary folder (portable.dat), so
# its settings live in that folder and its Keychain identity uses a separate service
# (local.secure-desktop-stream.Moonlight.identity.<SHA-256 of the temporary settings path>).
# The app's SDS_STARTUP_SMOKE_TEST hook (portable mode only) logs when the main QML window has
# loaded and quits a few seconds later.
#
# Every launch carries canary plants in its environment: SDL3_DYNAMIC_API, QT_VULKAN_LIB with
# QSG_RHI_BACKEND=vulkan, OPENSSL_CONF (naming a provider module) and QT_PLUGIN_PATH. Each
# points at a canary dylib built here whose constructor writes a marker file when it loads.
#   1. Controls: the canaries work (loaded outside the app); the real binary started directly
#      (bypassing the launcher) with SDL3_DYNAMIC_API shows the pre-main() gap: sdl2-compat's
#      constructor loads the canary (plain SDL then aborts on the bogus library); and the real
#      binary started directly with the other plants shows the in-process second layer and the
#      Metal pin stop them.
#   2. The bundle as macOS launches it (CFBundleExecutable = launcher), with every plant: no
#      marker may appear.
# For the full launches the test checks that the main window loaded, the app exited normally,
# no QML or plugin errors were logged, and every loaded Qt/QML plugin lives inside the bundle.
# Finally it deletes the test Keychain item and the temporary folder. The user's real settings
# and identity are never touched. A window appears for a few seconds per launch; no input is
# sent.
set -euo pipefail

APP=${1:?usage: $0 <Moonlight.app>}
APP=$(cd "$APP" && pwd -P)
LAUNCHER="$APP/Contents/MacOS/Moonlight"
REAL_BIN="$APP/Contents/MacOS/Moonlight-bin"
[[ -x "$LAUNCHER" ]] || { echo "error: $LAUNCHER not found" >&2; exit 2; }
[[ -x "$REAL_BIN" ]] || { echo "error: $REAL_BIN not found (bundle built without the launcher?)" >&2; exit 2; }
EXECUTABLE=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' "$APP/Contents/Info.plist")
[[ "$EXECUTABLE" == "Moonlight" ]] || { echo "error: CFBundleExecutable is '$EXECUTABLE', not the launcher" >&2; exit 2; }

WORK=$(mktemp -d "${TMPDIR:-/tmp}/sds-smoke.XXXXXX")
WORK=$(cd "$WORK" && pwd -P)
SERVICE_PREFIX="local.secure-desktop-stream.Moonlight.identity."

cleanup() {
    local status=$?
    # The settings file is <work>/<organization domain>/Moonlight.ini; its absolute path
    # (as the app saw it: the physical cwd) names the test identity's Keychain service.
    local ini service deleted
    while IFS= read -r -d '' ini; do
        service="$SERVICE_PREFIX$(printf '%s' "$ini" | shasum -a 256 | cut -d' ' -f1)"
        deleted=0
        while security delete-generic-password -s "$service" >/dev/null 2>&1; do
            deleted=$((deleted + 1))
            (( deleted < 10 )) || break
        done
        if security find-generic-password -s "$service" >/dev/null 2>&1; then
            echo "error: test Keychain item $service is still present" >&2
            status=1
        else
            echo "-- removed $deleted test Keychain item(s) for $service"
        fi
    done < <(find "$WORK" -name 'Moonlight.ini' -print0 2>/dev/null)
    if (( status == 0 )); then
        rm -rf "$WORK"
    else
        echo "-- kept $WORK for inspection" >&2
    fi
    exit "$status"
}
trap cleanup EXIT

# ---- canaries ---------------------------------------------------------------------------
CANARY="$WORK/canary"
mkdir -p "$CANARY/plugins/platforms" "$CANARY/plugins/imageformats" "$CANARY/plugins/tls"
cat >"$CANARY/canary.c" <<'EOF'
#include <stdio.h>
__attribute__((constructor)) static void sds_canary_loaded(void)
{
    FILE* f = fopen(SDS_CANARY_MARKER, "a");
    if (f != NULL) {
        fputs("canary constructor ran\n", f);
        fclose(f);
    }
}
EOF
build_canary() { # <name>
    clang -dynamiclib -O0 -DSDS_CANARY_MARKER="\"$CANARY/marker-$1\"" \
        -o "$CANARY/canary-$1.dylib" "$CANARY/canary.c"
}
for name in sdl vulkan openssl plugin; do
    build_canary "$name"
done
for dir in platforms imageformats tls; do
    cp "$CANARY/canary-plugin.dylib" "$CANARY/plugins/$dir/libsdscanary.dylib"
done
cat >"$CANARY/openssl.cnf" <<EOF
openssl_conf = openssl_init
[openssl_init]
providers = provider_sect
[provider_sect]
canary = canary_sect
[canary_sect]
module = $CANARY/canary-openssl.dylib
activate = 1
EOF

markers() { find "$CANARY" -maxdepth 1 -name 'marker-*' -exec basename {} \; | sort | tr '\n' ' '; }
clear_markers() { rm -f "$CANARY"/marker-*; }

# The canaries themselves work: loading each one leaves its marker
for name in sdl vulkan openssl plugin; do
    python3 -I -c 'import ctypes, sys; ctypes.CDLL(sys.argv[1])' "$CANARY/canary-$name.dylib"
done
[[ "$(markers)" == "marker-openssl marker-plugin marker-sdl marker-vulkan " ]] ||
    { echo "error: canary dylibs do not leave markers: $(markers)" >&2; exit 1; }
clear_markers
# ... and OpenSSL loads the canary provider module named by the planted config
OPENSSL_BIN=""
for candidate in /opt/homebrew/opt/openssl/bin/openssl /usr/local/opt/openssl/bin/openssl; do
    [[ -x "$candidate" ]] && { OPENSSL_BIN=$candidate; break; }
done
if [[ -n "$OPENSSL_BIN" ]]; then
    OPENSSL_CONF="$CANARY/openssl.cnf" "$OPENSSL_BIN" version >/dev/null 2>&1 || true
    [[ -f "$CANARY/marker-openssl" ]] ||
        { echo "error: the planted openssl.cnf did not load its provider module" >&2; exit 1; }
    clear_markers
fi

SDL_PLANT=("SDL3_DYNAMIC_API=$CANARY/canary-sdl.dylib")
OTHER_PLANTS=(
    "QT_VULKAN_LIB=$CANARY/canary-vulkan.dylib"
    "QSG_RHI_BACKEND=vulkan"
    "OPENSSL_CONF=$CANARY/openssl.cnf"
    "QT_PLUGIN_PATH=$CANARY/plugins"
)
CANARY_ENV=()

# ---- launches -----------------------------------------------------------------------------
touch "$WORK/portable.dat"
cd "$WORK"
fail=0

run_app() { # <label> <executable>
    local label=$1 exe=$2 status
    rm -f "$WORK"/Moonlight-*.log
    echo "-- [$label] launching $exe in portable mode from $WORK"
    set +e
    env ${CANARY_ENV[@]+"${CANARY_ENV[@]}"} SDS_STARTUP_SMOKE_TEST=1 QML_IMPORT_TRACE=1 QT_DEBUG_PLUGINS=1 \
        /usr/bin/timeout 120 "$exe" >"$WORK/stdout-$label.txt" 2>&1
    status=$?
    set -e
    LOG=$(find "$WORK" -maxdepth 1 -name 'Moonlight-*.log' | head -1)
    if [[ -z "$LOG" ]]; then
        echo "error: [$label] the app wrote no log" >&2
        cat "$WORK/stdout-$label.txt" >&2
        fail=1
        return
    fi
    cp "$LOG" "$WORK/log-$label.txt"
    if ! grep -q "SDS startup smoke test: main window loaded" "$LOG"; then
        echo "error: [$label] the main QML window did not load" >&2
        fail=1
    fi
    if (( status != 0 )); then
        echo "error: [$label] the app exited with status $status" >&2
        fail=1
    fi
    local errors='failed to load component|plugin "[^"]*" not found|is not installed|unavailable|module "[^"]*" .*not found|Cannot load library|Could not load the Qt platform plugin|could not resolve all plugins|qrc:/gui/[^ ]*: (ReferenceError|TypeError)|QQmlApplicationEngine failed'
    if grep -E "$errors" "$LOG" >"$WORK/errors-$label.txt"; then
        echo "error: [$label] QML/plugin errors in the log:" >&2
        cat "$WORK/errors-$label.txt" >&2
        fail=1
    fi
    # Every loaded plugin comes from inside the bundle (or the OS); the canary folder is never
    # even scanned
    grep -E 'provided by plugin "|" loaded library|loadPlugin succeeded on "' "$LOG" |
        grep -oE '"/[^"]+"' | tr -d '"' | sort -u >"$WORK/loaded-plugins-$label.txt" || true
    if [[ ! -s "$WORK/loaded-plugins-$label.txt" ]]; then
        echo "error: [$label] no loaded plugins found in the log (is plugin tracing working?)" >&2
        fail=1
    fi
    local path
    while IFS= read -r path; do
        case "$path" in
            "$APP"/*|/System/*|/usr/lib/*) ;;
            *) echo "error: [$label] plugin loaded from outside the bundle: $path" >&2; fail=1 ;;
        esac
    done <"$WORK/loaded-plugins-$label.txt"
    if grep -F "$CANARY" "$LOG" >/dev/null; then
        echo "error: [$label] the app looked at the canary folder:" >&2
        grep -F "$CANARY" "$LOG" | head -5 >&2
        fail=1
    fi
    echo "-- [$label] $(wc -l <"$WORK/loaded-plugins-$label.txt" | tr -d ' ') plugin(s) loaded, all checked; markers: $(markers)"
}

# 1a. Control: the real binary without the launcher, SDL3_DYNAMIC_API only. The variable is
#     read before main(), so the canary loads (and plain SDL then aborts on it).
echo "-- [direct-sdl] launching $REAL_BIN with SDL3_DYNAMIC_API"
env "${SDL_PLANT[@]}" SDS_STARTUP_SMOKE_TEST=1 /usr/bin/timeout 120 "$REAL_BIN" \
    >"$WORK/stdout-direct-sdl.txt" 2>&1 || true
if [[ ! -f "$CANARY/marker-sdl" ]]; then
    echo "error: control: SDL3_DYNAMIC_API did not reach the real binary; the canary is ineffective" >&2
    fail=1
else
    echo "-- [direct-sdl] canary loaded before main(), as expected without the launcher"
fi
clear_markers

# 1b. Control: the real binary without the launcher, the other plants: the in-process layer
#     (macOS bundle only) and the Metal pin must stop them, and the app must start.
CANARY_ENV=("${OTHER_PLANTS[@]}")
run_app direct "$REAL_BIN"
if [[ -n "$(markers)" ]]; then
    echo "error: control: the in-process layer let canary code run: $(markers)" >&2
    fail=1
fi
clear_markers

# 2. The bundle as macOS starts it, with every plant
CANARY_ENV=("${SDL_PLANT[@]}" "${OTHER_PLANTS[@]}")
run_app bundle "$LAUNCHER"
if [[ -n "$(markers)" ]]; then
    echo "error: canary code ran in the app: $(markers)" >&2
    fail=1
fi

if (( fail != 0 )); then
    echo "-- logs: $WORK/log-*.txt" >&2
    exit 1
fi
echo "PASS: startup smoke test (launcher blocks every canary; control shows the pre-main SDL gap)"
