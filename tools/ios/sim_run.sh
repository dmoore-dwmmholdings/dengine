#!/usr/bin/env bash
# sim_run.sh: run an iOS app on a simulator to look at it or debug it, with its console in this
# terminal (DENG-890). For the checked smoke run use tools/ios/sim_smoke.sh instead.
#
#   tools/ios/sim_run.sh [--app <path.app>] [--device "<device type>"] [--udid <udid>]
#                        [--open] [--keep] [--limit <seconds>] [-- <app arguments>...]
#
#   --app     the simulator .app (default: build/ios-sim-debug/examples/hello_triangle/
#             hello_triangle.app)
#   --device  the simulator device type (default "iPhone 17 Pro"; `xcrun simctl list devicetypes`)
#   --udid    use this simulator, booting it if needed, instead of creating one. It is not deleted.
#   --open    show the simulator in the Simulator app (default: headless)
#   --keep    leave the simulator this script created booted (its UDID is printed); run again
#             with --udid to reuse it
#   --limit   stop the app after this many seconds (default 600)
#   --        the rest are the app's arguments (e.g. -- --frames 600)
#
# Without --udid, the script creates a simulator "dengine-run-<pid>" on the newest iOS runtime,
# and deletes it at the end (also on failure or Ctrl-C), unless --keep. It never touches other
# simulators. The app runs with `simctl launch --console-pty`; the script returns when the app
# exits, at --limit, or on Ctrl-C. The simulator's GPU is below the Base tier, so the engine
# draws clear-only frames there (docs/building.md, "iOS and iPadOS"); use a device for the real
# render (tools/ios/device_install.sh). Exit status: the app's, 124 at --limit, 2 usage or setup.
set -euo pipefail

here="$(cd "$(dirname "$0")/../.." && pwd)"
app="$here/build/ios-sim-debug/examples/hello_triangle/hello_triangle.app"
type="iPhone 17 Pro"
udid=""
open_ui=0
keep=0
limit=600
while [[ $# -gt 0 ]]; do
    case "$1" in
    --app) app="$2"; shift 2 ;;
    --device) type="$2"; shift 2 ;;
    --udid) udid="$2"; shift 2 ;;
    --open) open_ui=1; shift ;;
    --keep) keep=1; shift ;;
    --limit) limit="$2"; shift 2 ;;
    --) shift; break ;;
    -h|--help) sed -n '2,25p' "$0"; exit 0 ;;
    *) echo "sim_run: unknown argument '$1'" >&2; exit 2 ;;
    esac
done
app="${app%/}"
if [[ ! -f "$app/Info.plist" ]]; then
    echo "sim_run: no app bundle at $app" >&2
    echo "  build one: cmake --preset ios-sim-debug && cmake --build --preset ios-sim-debug" >&2
    exit 2
fi
if [[ "$(plutil -extract CFBundleSupportedPlatforms.0 raw -o - "$app/Info.plist" 2>/dev/null)" != "iPhoneSimulator" ]]; then
    echo "sim_run: $app is not a simulator build (use the ios-sim-* presets)" >&2
    exit 2
fi
bundle_id="$(plutil -extract CFBundleIdentifier raw -o - "$app/Info.plist")"

created=""
cleanup() {
    if [[ -n "$created" && $keep -eq 0 ]]; then
        xcrun simctl shutdown "$created" >/dev/null 2>&1 || true
        xcrun simctl delete "$created" >/dev/null 2>&1 || true
    elif [[ -n "$udid" ]]; then
        xcrun simctl terminate "$udid" "$bundle_id" >/dev/null 2>&1 || true
    fi
}
trap cleanup EXIT
trap 'exit 130' INT TERM

if [[ -z "$udid" ]]; then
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
' "$type")"
    if [[ -z "$runtime" ]]; then
        echo "sim_run: no installed iOS runtime supports '$type' (xcrun simctl list devicetypes)" >&2
        exit 2
    fi
    udid="$(xcrun simctl create "dengine-run-$$" "$type" "$runtime")"
    created="$udid"
    echo "sim_run: created dengine-run-$$ ($type, $runtime): $udid"
fi
if ! xcrun simctl list devices | grep -q "$udid.*(Booted)"; then
    xcrun simctl boot "$udid"
fi
"$here/tools/ios/run_limited.sh" 300 xcrun simctl bootstatus "$udid" -b >/dev/null
if [[ $open_ui -eq 1 ]]; then
    open -a Simulator --args -CurrentDeviceUDID "$udid"
fi
xcrun simctl install "$udid" "$app"
echo "sim_run: launching $bundle_id $* (Ctrl-C stops it)"
set +e
"$here/tools/ios/run_limited.sh" "$limit" \
    xcrun simctl launch --console-pty --terminate-running-process "$udid" "$bundle_id" "$@"
rc=$?
set -e
if [[ $keep -eq 1 && -n "$created" ]]; then
    echo "sim_run: kept simulator $created (run again with --udid $created)"
fi
exit $rc
