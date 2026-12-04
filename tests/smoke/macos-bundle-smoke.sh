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
# The bundled SDL3 and sdl2-compat must have their dynamic APIs compiled out (no
# SDL3_DYNAMIC_API or SDL_DYNAMIC_API lookup), and sdl2-compat must name only the SDL3 next to it
# (@loader_path/libSDL3.dylib); tools/build-client-mac.sh builds both from pinned sources.
# Every launch carries canary plants in its environment: SDL3_DYNAMIC_API (read before main()
# by sdl2-compat's constructor unless the bundled SDL3 has the dynamic API compiled out),
# SDL_DYNAMIC_API (sdl2-compat's own loader), QT_VULKAN_LIB with QSG_RHI_BACKEND=vulkan,
# OPENSSL_CONF (naming a provider module) and QT_PLUGIN_PATH. Each launch also carries Qt's
# own command-line options (-platformpluginpath, -platformtheme, -plugin; review F3), which Qt
# must never see: the app hands Qt argv[0] only. Each points at a canary dylib
# built here whose constructor writes a marker file when it loads.
#   0. Controls: each canary leaves its marker when loaded outside the app, and OpenSSL loads
#      the canary provider named by the planted config.
#   1. The app binary started directly (no LaunchServices), with every plant. While it runs,
#      lsof must show that the SDL3 and sdl2-compat it mapped are the bundle's copies.
#   2. The bundle started through LaunchServices (open -n), with every plant; the
#      SDS_SMOKE_WORKDIR hook moves it into the portable folder (LaunchServices starts in /).
# For both launches no marker may appear, the main window must load, the app must exit
# normally, no QML or plugin errors may be logged, and every loaded Qt/QML plugin must live
# inside the bundle. Finally the test deletes the test Keychain item and the temporary folder.
# The user's real settings and identity are never touched. A window appears for a few seconds
# per launch; no input is sent.
set -euo pipefail

APP=${1:?usage: $0 <Moonlight.app>}
APP=$(cd "$APP" && pwd -P)
EXECUTABLE=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' "$APP/Contents/Info.plist")
EXE="$APP/Contents/MacOS/$EXECUTABLE"
[[ -x "$EXE" ]] || { echo "error: $EXE not found" >&2; exit 2; }
SDL3_LIB="$APP/Contents/Frameworks/libSDL3.dylib"
SDL2_LIB="$APP/Contents/Frameworks/libSDL2-2.0.0.dylib"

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
for name in sdl3 sdl2 vulkan openssl plugin; do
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
for name in sdl3 sdl2 vulkan openssl plugin; do
    python3 -I -c 'import ctypes, sys; ctypes.CDLL(sys.argv[1])' "$CANARY/canary-$name.dylib"
done
[[ "$(markers)" == "marker-openssl marker-plugin marker-sdl2 marker-sdl3 marker-vulkan " ]] ||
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

PLANTS=(
    "SDL3_DYNAMIC_API=$CANARY/canary-sdl3.dylib"
    "SDL_DYNAMIC_API=$CANARY/canary-sdl2.dylib"
    "QT_VULKAN_LIB=$CANARY/canary-vulkan.dylib"
    "QSG_RHI_BACKEND=vulkan"
    "OPENSSL_CONF=$CANARY/openssl.cnf"
    "QT_PLUGIN_PATH=$CANARY/plugins"
)
# Qt options on the command line (direct launch and open --args): a planted platform plugin
# folder and theme/generic plugin names
ARGV_PLANTS=(
    -platformpluginpath "$CANARY/plugins/platforms"
    -platformtheme sdscanary
    -plugin sdscanary
)

# ---- launches -----------------------------------------------------------------------------
touch "$WORK/portable.dat"
cd "$WORK"
fail=0

# The SDL3_DYNAMIC_API lookup must be compiled out of the bundled SDL3 (build-client-mac.sh)
if [[ -f "$SDL3_LIB" ]] && strings -a "$SDL3_LIB" | grep -x 'SDL3_DYNAMIC_API' >/dev/null; then
    echo "error: the bundled SDL3 still reads SDL3_DYNAMIC_API (dynamic API not compiled out)" >&2
    fail=1
fi
# ... and so must sdl2-compat's SDL2 dynamic API (SDL_DYNAMIC_API); it may open only the SDL3
# next to it, never ~/Library/Frameworks, /Library/Frameworks or the dyld search paths
if [[ -f "$SDL2_LIB" ]]; then
    if strings -a "$SDL2_LIB" | grep -x 'SDL_DYNAMIC_API' >/dev/null; then
        echo "error: the bundled sdl2-compat still reads SDL_DYNAMIC_API (dynamic API not compiled out)" >&2
        fail=1
    fi
    if [[ "$(strings -a "$SDL2_LIB" | grep -E 'libSDL3|SDL3\.framework' | sort -u)" != "@loader_path/libSDL3.dylib" ]]; then
        echo "error: the bundled sdl2-compat searches for SDL3 outside Contents/Frameworks" >&2
        fail=1
    fi
fi

# Record the SDL images a running launch has mapped (lsof lists mapped dylibs)
record_sdl_images() { # <pid of /usr/bin/timeout> <label>
    local runner=$1 out="$WORK/sdl-images-$2.txt" i
    : >"$out"
    for (( i = 0; i < 600; i++ )); do
        kill -0 "$runner" 2>/dev/null || break
        lsof -n -P -Fn -p "$(pgrep -P "$runner" | tr '\n' ',')$runner" 2>/dev/null |
            sed -n 's/^n//p' | grep -E '/libSDL[23][^/]*$' | sort -u >"$out" || true
        grep -q '/libSDL3' "$out" && grep -q '/libSDL2-' "$out" && break
        sleep 0.2
    done
}
check_sdl_images() { # <label>
    local label=$1 out="$WORK/sdl-images-$1.txt" path
    if ! grep -qxF "$SDL3_LIB" "$out" || ! grep -qxF "$SDL2_LIB" "$out"; then
        echo "error: [$label] the app did not map the bundled SDL3 and sdl2-compat:" >&2
        cat "$out" >&2
        fail=1
    fi
    while IFS= read -r path; do
        case "$path" in
            "$APP"/Contents/Frameworks/*) ;;
            *) echo "error: [$label] SDL image mapped from outside the bundle: $path" >&2; fail=1 ;;
        esac
    done <"$out"
    echo "-- [$label] SDL images: $(tr '\n' ' ' <"$out")"
}

check_run() { # <label> <exit status>
    local label=$1 status=$2
    LOG=$(find "$WORK" -maxdepth 1 -name 'Moonlight-*.log' | head -1)
    if [[ -z "$LOG" ]]; then
        echo "error: [$label] the app wrote no log" >&2
        cat "$WORK"/stdout-"$label".txt >&2 2>/dev/null || true
        fail=1
        return
    fi
    mv "$LOG" "$WORK/log-$label.txt"
    LOG="$WORK/log-$label.txt"
    if ! grep -q "SDS startup smoke test: main window loaded" "$LOG"; then
        echo "error: [$label] the main QML window did not load" >&2
        fail=1
    fi
    # Every bundled QML page compiled, including the ones only created once a stream starts
    # (StreamSegue.qml imports QtQuick.Dialogs for the file picker)
    if ! grep -qE "SDS startup smoke test: compiled QML pages: [1-9][0-9]*" "$LOG"; then
        echo "error: [$label] the bundled QML pages were not compiled" >&2
        fail=1
    fi
    if (( status != 0 )); then
        echo "error: [$label] the app exited with status $status" >&2
        fail=1
    fi
    # The command-line plants reached the app (and only the app's own parser saw them)
    if ! grep -q "Ignoring toolkit command-line options: -platformpluginpath, -platformtheme, -plugin" "$LOG"; then
        echo "error: [$label] the command-line plants did not reach the app" >&2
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
    if [[ -n "$(markers)" ]]; then
        echo "error: [$label] canary code ran in the app: $(markers)" >&2
        fail=1
    fi
    echo "-- [$label] $(wc -l <"$WORK/loaded-plugins-$label.txt" | tr -d ' ') plugin(s) loaded, all checked; markers: $(markers)"
    clear_markers
}

# 1. The app binary started directly, with every plant
echo "-- [direct] launching $EXE in portable mode from $WORK"
set +e
env "${PLANTS[@]}" SDS_STARTUP_SMOKE_TEST=1 QML_IMPORT_TRACE=1 QT_DEBUG_PLUGINS=1 \
    /usr/bin/timeout 120 "$EXE" "${ARGV_PLANTS[@]}" >"$WORK/stdout-direct.txt" 2>&1 &
runner=$!
record_sdl_images "$runner" direct
wait "$runner"
status=$?
set -e
check_run direct "$status"
check_sdl_images direct

# 2. The bundle started through LaunchServices, with every plant
OPEN_ENV=()
for entry in "${PLANTS[@]}" "SDS_STARTUP_SMOKE_TEST=1" "SDS_SMOKE_WORKDIR=$WORK" \
        "QML_IMPORT_TRACE=1" "QT_DEBUG_PLUGINS=1"; do
    OPEN_ENV+=(--env "$entry")
done
echo "-- [launchservices] open -n $APP"
set +e
/usr/bin/timeout 150 open -n -W --stdout "$WORK/stdout-launchservices.txt" \
    --stderr "$WORK/stdout-launchservices.txt" "${OPEN_ENV[@]}" "$APP" --args "${ARGV_PLANTS[@]}"
status=$?
set -e
check_run launchservices "$status"

if (( fail != 0 )); then
    echo "-- logs: $WORK/log-*.txt" >&2
    exit 1
fi
echo "PASS: startup smoke test (direct and LaunchServices launches; no canary loaded)"
