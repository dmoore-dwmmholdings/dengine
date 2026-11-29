#!/usr/bin/env bash
# lifecycle_smoke.sh: the iOS background and foreground test (DENG-891). Launches an engine-host
# app (default examples/ios_sample) on a simulator, sends it to the background by launching the
# Settings app, brings it back by launching it again, and checks the host's lifecycle lines and
# the game's resume line. Screenshots: <out>/<tag>-before.png, -background.png, -after.png.
#
#   tools/ios/lifecycle_smoke.sh [--app <path.app>] [--out <dir>] [--device "<type>"]
#                                [--udid <udid>] [--keep]
#
#   --app     the simulator .app (default: build/ios-sim-debug/examples/ios_sample/ios_sample.app)
#   --out     where the log and the screenshots go (default: build/ios-lifecycle-smoke)
#   --device  the simulator device type (default "iPhone 17 Pro")
#   --udid    use this booted simulator instead of creating one; it is not shut down or deleted
#             (default: the first entry of DE_IOS_SIM_UDIDS, which run_sim_tests.sh sets)
#   --keep    leave a simulator this script created booted
#
# Checks, in order: the app draws ("window ... pixels"); in the background the host pauses the
# main loop ("app suspended"); in the foreground it runs again ("app resumed") and the game sees
# the gap ("running again after a"). The script then terminates the app.
# Exit status: 0 pass, 1 fail, 2 usage or setup error.
set -euo pipefail

here="$(cd "$(dirname "$0")/../.." && pwd)"
app="$here/build/ios-sim-debug/examples/ios_sample/ios_sample.app"
out="$here/build/ios-lifecycle-smoke"
device="iPhone 17 Pro"
given="${DE_IOS_SIM_UDIDS%%;*}"
keep=0
while [[ $# -gt 0 ]]; do
    case "$1" in
    --app) app="$2"; shift 2 ;;
    --out) out="$2"; shift 2 ;;
    --device) device="$2"; shift 2 ;;
    --udid) given="$2"; shift 2 ;;
    --keep) keep=1; shift ;;
    -h | --help) sed -n '2,21p' "$0"; exit 0 ;;
    *) echo "lifecycle_smoke: unknown argument '$1'" >&2; exit 2 ;;
    esac
done
if [[ ! -d "$app" ]]; then
    echo "lifecycle_smoke: no app bundle at $app (build the ios-sim-debug preset first)" >&2
    exit 2
fi
bundle_id="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' "$app/Info.plist")"
mkdir -p "$out"

udid=""
created=0
launcher=""
cleanup() {
    [[ -n "$launcher" ]] && kill "$launcher" >/dev/null 2>&1 || true
    [[ -z "$udid" ]] && return 0
    xcrun simctl terminate "$udid" "$bundle_id" >/dev/null 2>&1 || true
    if [[ $created -eq 1 && $keep -eq 0 ]]; then
        xcrun simctl shutdown "$udid" >/dev/null 2>&1 || true
        xcrun simctl delete "$udid" >/dev/null 2>&1 || true
    fi
}
trap cleanup EXIT INT TERM

if [[ -n "$given" ]]; then
    udid="$given"
    xcrun simctl bootstatus "$udid" -b >/dev/null
else
    runtime="$(xcrun simctl list runtimes -j | /usr/bin/python3 -I -c '
import json, sys
want, best = sys.argv[1], None
for r in json.load(sys.stdin)["runtimes"]:
    if not r.get("isAvailable") or not r["identifier"].startswith("com.apple.CoreSimulator.SimRuntime.iOS"):
        continue
    if any(t["name"] == want for t in r.get("supportedDeviceTypes", [])):
        v = tuple(int(x) for x in r["version"].split("."))
        if best is None or v > best[0]:
            best = (v, r["identifier"])
print(best[1] if best else "")
' "$device")"
    if [[ -z "$runtime" ]]; then
        echo "lifecycle_smoke: no iOS runtime supports '$device'" >&2
        exit 2
    fi
    udid="$(xcrun simctl create dengine-ios-lifecycle-1 "$device" "$runtime")"
    created=1
    xcrun simctl boot "$udid"
    xcrun simctl bootstatus "$udid" -b >/dev/null
fi
echo "lifecycle_smoke: simulator $udid"
xcrun simctl install "$udid" "$app"

tag="$(basename "$app" .app)"
log="$out/$tag-lifecycle.log"
: >"$log"
# 3600 frames: about a minute at 60 Hz, far more than the test needs; it ends the app itself.
xcrun simctl launch --console-pty --terminate-running-process "$udid" "$bundle_id" \
    --frames 3600 >"$log" 2>&1 &
launcher=$!

wait_for() { # <extended regex> <seconds>
    local i
    for i in $(seq 1 $(($2 * 2))); do
        grep -Eq -- "$1" "$log" 2>/dev/null && return 0
        kill -0 "$launcher" 2>/dev/null || return 1
        sleep 0.5
    done
    return 1
}

failed=0
step() { # <description> <extended regex> <seconds>
    if wait_for "$2" "$3"; then
        echo "lifecycle_smoke: ok   $1"
    else
        echo "lifecycle_smoke: FAIL $1 (no /$2/ in ${3}s)" >&2
        failed=1
    fi
}

step "the app draws" "window .* pixels" 30
sleep 2
xcrun simctl io "$udid" screenshot "$out/$tag-before.png" >/dev/null 2>&1 || true
echo "lifecycle_smoke: background (launching Settings)"
xcrun simctl launch "$udid" com.apple.Preferences >/dev/null
step "the host pauses the loop" "app suspended" 15
sleep 3 # a gap the game can measure
xcrun simctl io "$udid" screenshot "$out/$tag-background.png" >/dev/null 2>&1 || true
echo "lifecycle_smoke: foreground (launching the app again)"
xcrun simctl launch "$udid" "$bundle_id" >/dev/null
step "the host resumes the loop" "app resumed" 15
step "the game runs again" "running again after a" 15
sleep 1
xcrun simctl io "$udid" screenshot "$out/$tag-after.png" >/dev/null 2>&1 || true
xcrun simctl terminate "$udid" "$bundle_id" >/dev/null 2>&1 || true
waited=0
while kill -0 "$launcher" 2>/dev/null && [[ $waited -lt 20 ]]; do
    sleep 1
    waited=$((waited + 1))
done
kill "$launcher" >/dev/null 2>&1 || true
wait "$launcher" 2>/dev/null || true
launcher=""

if [[ $failed -ne 0 ]]; then
    tail -n 30 "$log" >&2 || true
    exit 1
fi
echo "lifecycle_smoke: PASS (log $log)"
