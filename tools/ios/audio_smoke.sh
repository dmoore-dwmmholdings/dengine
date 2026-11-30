#!/usr/bin/env bash
# audio_smoke.sh: the iOS audio smoke test (DENG-892). Plays examples/audio_tone on a fresh,
# headless iPhone simulator, with a fake interruption and a trip to the background, and checks
# the "audio:" log lines: the session activates, RemoteIO opens and starts, its render callback
# runs, the interruption and the background pause the output, and the foreground resumes it.
#
#   tools/ios/audio_smoke.sh [--app <path.app>] [--out <dir>] [--device "<type>"] [--keep]
#                            [--udid <udid>]
#
#   --app     the simulator .app (default: build/ios-sim-debug/examples/audio_tone/audio_tone.app)
#   --out     where the log and the screenshot go (default: build/ios-audio-smoke)
#   --device  the simulator device type (default "iPhone 17 Pro")
#   --keep    leave the simulator booted (default: shut it down and delete it)
#   --udid    DENG-891: use this booted simulator instead of creating one; it is not shut down
#             or deleted (default: the first entry of DE_IOS_SIM_UDIDS, which
#             tools/ios/run_sim_tests.sh sets)
#
# The simulator ("dengine-ios-audio-1") is created for this run and deleted at the end, also on
# failure or Ctrl-C; the script never touches other simulators. Timeline: the app plays for 16 s
# (--seconds 16 --interrupt): interruption began at 2 s and ended at 3 s (the app posts them),
# the Settings app is launched at 6 s (our app goes to the background) and our app is launched
# again at 9 s (foreground). Exit status: 0 pass, 1 fail, 2 usage or setup error.
set -euo pipefail

here="$(cd "$(dirname "$0")/../.." && pwd)"
app="$here/build/ios-sim-debug/examples/audio_tone/audio_tone.app"
out="$here/build/ios-audio-smoke"
device="iPhone 17 Pro"
keep=0
given="${DE_IOS_SIM_UDIDS%%;*}"
while [[ $# -gt 0 ]]; do
    case "$1" in
    --app) app="$2"; shift 2 ;;
    --out) out="$2"; shift 2 ;;
    --device) device="$2"; shift 2 ;;
    --keep) keep=1; shift ;;
    --udid) given="$2"; shift 2 ;;
    -h | --help) sed -n '2,23p' "$0"; exit 0 ;;
    *) echo "audio_smoke: unknown argument '$1'" >&2; exit 2 ;;
    esac
done
if [[ ! -d "$app" ]]; then
    echo "audio_smoke: no app bundle at $app (build the ios-sim-debug preset first)" >&2
    exit 2
fi
bundle_id="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' "$app/Info.plist")"
mkdir -p "$out"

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
if [[ -z "$runtime" && -z "$given" ]]; then
    echo "audio_smoke: no iOS runtime supports '$device'" >&2
    exit 2
fi

udid=""
launcher=""
cleanup() {
    [[ -n "$launcher" ]] && kill "$launcher" >/dev/null 2>&1 || true
    if [[ -n "$given" && -n "$udid" ]]; then # the caller owns the simulator
        xcrun simctl terminate "$udid" "$bundle_id" >/dev/null 2>&1 || true
        return 0
    fi
    [[ $keep -eq 1 || -z "$udid" ]] && return 0
    xcrun simctl shutdown "$udid" >/dev/null 2>&1 || true
    xcrun simctl delete "$udid" >/dev/null 2>&1 || true
}
trap cleanup EXIT INT TERM

if [[ -n "$given" ]]; then
    udid="$given"
    echo "audio_smoke: the caller's simulator $udid"
    xcrun simctl bootstatus "$udid" -b >/dev/null
else
    udid="$(xcrun simctl create dengine-ios-audio-1 "$device" "$runtime")"
    echo "audio_smoke: $device ($runtime) -> $udid"
    xcrun simctl boot "$udid"
    xcrun simctl bootstatus "$udid" -b >/dev/null
fi
xcrun simctl install "$udid" "$app"

log="$out/audio_tone.log"
: >"$log"
xcrun simctl launch --console-pty --terminate-running-process "$udid" "$bundle_id" \
    --seconds 16 --interrupt >"$log" 2>&1 &
launcher=$!
sleep 4
xcrun simctl io "$udid" screenshot "$out/audio_tone.png" >/dev/null 2>&1 || true
sleep 2
echo "audio_smoke: background (launching Settings)"
xcrun simctl launch "$udid" com.apple.Preferences >/dev/null
sleep 3
echo "audio_smoke: foreground (launching the app again)"
xcrun simctl launch "$udid" "$bundle_id" >/dev/null
waited=0
while kill -0 "$launcher" 2>/dev/null; do
    if [[ $waited -ge 120 ]]; then
        echo "audio_smoke: the app did not exit in 120 s" >&2
        xcrun simctl terminate "$udid" "$bundle_id" >/dev/null 2>&1 || true
        break
    fi
    sleep 1
    waited=$((waited + 1))
done
wait "$launcher" 2>/dev/null || true
launcher=""

failed=0
check() { # <description> <extended regex>
    if grep -Eq -- "$2" "$log"; then
        echo "audio_smoke: ok   $1"
    else
        echo "audio_smoke: FAIL $1 (no /$2/)" >&2
        failed=1
    fi
}
check "session activated" "audio: session active \\(AVAudioSessionCategoryAmbient"
check "RemoteIO opened" "audio: RemoteIO opened"
check "RemoteIO started" "audio: RemoteIO started"
check "interruption began pauses" "audio: session interruption-began \\(paused 0x2\\)"
check "interruption ended" "audio: session interruption-ended \\(paused 0x0\\)"
check "background pauses" "audio: session app-background \\(paused 0x1\\)"
check "stream stopped" "audio: RemoteIO stopped \\([1-9][0-9]* callbacks"
check "foreground" "audio: session app-foreground \\(paused 0x0\\)"
check "output resumed" "audio: output resumed"
check "render callbacks ran" "audio: RemoteIO closed \\([1-9][0-9]* callbacks, [1-9][0-9]* frames"
check "clean exit" "audio_tone: done"
if [[ $failed -ne 0 ]]; then
    tail -n 40 "$log" >&2 || true
    exit 1
fi
echo "audio_smoke: PASS (log $log)"
