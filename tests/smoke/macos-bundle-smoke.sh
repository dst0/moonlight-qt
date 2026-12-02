#!/usr/bin/env bash
# Startup smoke test for a built macOS bundle.
#
# usage: tests/smoke/macos-bundle-smoke.sh <path/to/Moonlight.app>
#
# Launches the real bundle in portable mode from a fresh temporary folder (portable.dat), so
# its settings live in that folder and its Keychain identity uses a separate service
# (local.secure-desktop-stream.Moonlight.identity.<SHA-256 of the temporary settings path>).
# The app's SDS_STARTUP_SMOKE_TEST hook (portable mode only) logs when the main QML window has
# loaded and quits a few seconds later. The test then checks the log:
#   - the main window loaded and the app exited normally,
#   - no QML or plugin errors were logged,
#   - every Qt plugin and QML plugin that was loaded lives inside the bundle (or the OS).
# Finally it deletes the test Keychain item and the temporary folder. The user's real settings
# and identity are never touched. A window appears for a few seconds; no input is sent.
set -euo pipefail

APP=${1:?usage: $0 <Moonlight.app>}
APP=$(cd "$APP" && pwd -P)
EXE="$APP/Contents/MacOS/Moonlight"
[[ -x "$EXE" ]] || { echo "error: $EXE not found" >&2; exit 2; }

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

touch "$WORK/portable.dat"
cd "$WORK"
echo "-- launching $APP in portable mode from $WORK"
set +e
SDS_STARTUP_SMOKE_TEST=1 QML_IMPORT_TRACE=1 QT_DEBUG_PLUGINS=1 \
    /usr/bin/timeout 120 "$EXE" >"$WORK/stdout.txt" 2>&1
APP_STATUS=$?
set -e

LOG=$(find "$WORK" -maxdepth 1 -name 'Moonlight-*.log' | head -1)
[[ -n "$LOG" ]] || { echo "error: the app wrote no log" >&2; cat "$WORK/stdout.txt" >&2; exit 1; }

fail=0
if ! grep -q "SDS startup smoke test: main window loaded" "$LOG"; then
    echo "error: the main QML window did not load" >&2
    fail=1
fi
if (( APP_STATUS != 0 )); then
    echo "error: the app exited with status $APP_STATUS" >&2
    fail=1
fi

# QML and plugin errors
ERRORS='failed to load component|plugin "[^"]*" not found|is not installed|unavailable|module "[^"]*" .*not found|Cannot load library|Could not load the Qt platform plugin|could not resolve all plugins|qrc:/gui/[^ ]*: (ReferenceError|TypeError)|QQmlApplicationEngine failed'
if grep -E "$ERRORS" "$LOG" >"$WORK/errors.txt"; then
    echo "error: QML/plugin errors in the log:" >&2
    cat "$WORK/errors.txt" >&2
    fail=1
fi

# Every loaded plugin must come from inside the bundle (or from the OS)
grep -E 'provided by plugin "|" loaded library|loadPlugin succeeded on "' "$LOG" |
    grep -oE '"/[^"]+"' | tr -d '"' | sort -u >"$WORK/loaded-plugins.txt" || true
if [[ ! -s "$WORK/loaded-plugins.txt" ]]; then
    echo "error: no loaded plugins found in the log (is plugin tracing working?)" >&2
    fail=1
fi
while IFS= read -r path; do
    case "$path" in
        "$APP"/*|/System/*|/usr/lib/*) ;;
        *) echo "error: plugin loaded from outside the bundle: $path" >&2; fail=1 ;;
    esac
done <"$WORK/loaded-plugins.txt"

echo "-- $(wc -l <"$WORK/loaded-plugins.txt" | tr -d ' ') plugin(s) loaded, all checked"
if (( fail != 0 )); then
    echo "-- log: $LOG" >&2
    exit 1
fi
echo "PASS: startup smoke test"
