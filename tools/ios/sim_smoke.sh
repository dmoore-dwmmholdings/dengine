#!/usr/bin/env bash
# sim_smoke.sh: install and launch an iOS app bundle on fresh, headless simulators, check that it
# renders and exits cleanly, and take a screenshot on each (DENG-885, DENG-886).
#
#   tools/ios/sim_smoke.sh [--app <path.app>] [--bundle-id <id>] [--out <dir>]
#                          [--frames N] [--expect <log line>] [--devices "<type>;<type>"]
#                          [--timeout <seconds>] [--rotate N] [--keep]
#                          [--args "<app arguments>"] [--udids "<udid>;<udid>"]
#
#   --app        the simulator .app (default: build/ios-sim-debug/examples/hello_triangle/
#                hello_triangle.app)
#   --bundle-id  CFBundleIdentifier (default: read from the bundle's Info.plist)
#   --out        where logs and screenshots go (default: build/ios-sim-smoke)
#   --frames     passed to the app as --frames N (default 600, about 10 s at 60 Hz)
#   --expect     the line the app prints when it is done (default "hello_triangle: done")
#   --devices    simulator device type names, ';'-separated
#                (default "iPhone 17 Pro;iPad Pro 13-inch (M5)")
#   --timeout    seconds to wait for the app to exit, per device (default 120)
#   --rotate     DENG-888: pass --rotate N to the app (landscape at frame N, portrait at 2N;
#                give --frames above 3N; N frames must last over 3 s at 120 Hz, e.g. 600)
#                and take <device>-portrait.png, <device>-landscape.png and
#                <device>-portrait-again.png; the orientation and safe-area lines go to
#                <device>-orientation.txt (simctl has no rotate command: the app rotates itself)
#   --keep       leave the simulators booted (default: shut down and delete them)
#   --args       more arguments for the app, split on spaces (e.g. "+sample.rotate 600" for a
#                game run by the engine host, which reads `+name value` cvars)
#   --udids      DENG-891: use these booted simulators, one per --devices entry, instead of
#                creating them; they are not shut down or deleted, the app is only terminated
#                (default: the DE_IOS_SIM_UDIDS environment variable; tools/ios/run_sim_tests.sh
#                sets it)
#
# Each device type gets its own simulator, created for this run as
# "dengine-ios-ci-<iphone|ipad>-<n>", booted without the Simulator app (headless), and deleted at
# the end, also on failure or Ctrl-C. The script never touches other simulators. A screenshot is taken while the app renders
# (<out>/<device>.png), then the script waits for the app to exit and checks its console output
# for --expect. Exit status: 0 every device passed, 1 a device failed, 2 usage or setup error.
set -euo pipefail

here="$(cd "$(dirname "$0")/../.." && pwd)"
app="$here/build/ios-sim-debug/examples/hello_triangle/hello_triangle.app"
bundle_id=""
out="$here/build/ios-sim-smoke"
frames=600
expect="hello_triangle: done"
devices="iPhone 17 Pro;iPad Pro 13-inch (M5)"
timeout_s=120
keep=0
rotate=0
app_args=""
udids="${DE_IOS_SIM_UDIDS:-}"

while [[ $# -gt 0 ]]; do
    case "$1" in
    --app) app="$2"; shift 2 ;;
    --bundle-id) bundle_id="$2"; shift 2 ;;
    --out) out="$2"; shift 2 ;;
    --frames) frames="$2"; shift 2 ;;
    --expect) expect="$2"; shift 2 ;;
    --devices) devices="$2"; shift 2 ;;
    --timeout) timeout_s="$2"; shift 2 ;;
    --rotate) rotate="$2"; shift 2 ;;
    --keep) keep=1; shift ;;
    --args) app_args="$2"; shift 2 ;;
    --udids) udids="$2"; shift 2 ;;
    -h | --help) sed -n '2,36p' "$0"; exit 0 ;;
    *) echo "sim_smoke: unknown argument '$1'" >&2; exit 2 ;;
    esac
done

if [[ ! -d "$app" ]]; then
    echo "sim_smoke: no app bundle at $app (build the ios-sim-debug preset first)" >&2
    exit 2
fi
if [[ -z "$bundle_id" ]]; then
    bundle_id="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' "$app/Info.plist")"
fi
mkdir -p "$out"

created=()
cleanup() {
    [[ $keep -eq 1 ]] && return 0
    for udid in "${created[@]:-}"; do
        [[ -z "$udid" ]] && continue
        xcrun simctl shutdown "$udid" >/dev/null 2>&1 || true
        xcrun simctl delete "$udid" >/dev/null 2>&1 || true
    done
}
trap cleanup EXIT INT TERM

# The newest available iOS runtime that supports the device type `$1`.
runtime_for() {
    xcrun simctl list runtimes -j | /usr/bin/python3 -I -c '
import json, sys
want = sys.argv[1]
best = None
for r in json.load(sys.stdin)["runtimes"]:
    if not r.get("isAvailable") or r.get("platform", "iOS") != "iOS":
        continue
    if not r["identifier"].startswith("com.apple.CoreSimulator.SimRuntime.iOS"):
        continue
    if any(t["name"] == want for t in r.get("supportedDeviceTypes", [])):
        v = tuple(int(x) for x in r["version"].split("."))
        if best is None or v > best[0]:
            best = (v, r["identifier"])
print(best[1] if best else "")
' "$1"
}

# Waits (at most `$3` half-seconds) until `$1` holds at least `$2` lines matching `$4`, or the
# launcher exits.
wait_lines() {
    local file="$1" count="$2" tries="$3" pattern="$4"
    for _ in $(seq 1 "$tries"); do
        [[ "$(grep -c -- "$pattern" "$file" 2>/dev/null || true)" -ge "$count" ]] && return 0
        kill -0 "$launcher" 2>/dev/null || return 1
        sleep 0.5
    done
    return 1
}

shoot() {
    if xcrun simctl io "$udid" screenshot "$1" >/dev/null 2>&1; then
        echo "sim_smoke: screenshot $1"
    else
        echo "sim_smoke: $type: screenshot $1 failed" >&2
    fi
}

failed=0
n=0
IFS=';' read -r -a types <<<"$devices"
given=()
if [[ -n "$udids" ]]; then
    IFS=';' read -r -a given <<<"$udids"
    if [[ ${#given[@]} -ne ${#types[@]} ]]; then
        echo "sim_smoke: --udids has ${#given[@]} entries for ${#types[@]} --devices" >&2
        exit 2
    fi
    keep=1 # the caller owns these simulators
fi
for type in "${types[@]}"; do
    n=$((n + 1))
    tag="$(echo "$type" | tr -c 'A-Za-z0-9\n' '-' | tr -s '-' | sed 's/-$//')"
    if [[ ${#given[@]} -gt 0 ]]; then
        udid="${given[$((n - 1))]}"
        echo "sim_smoke: $type -> the caller's simulator $udid"
        xcrun simctl bootstatus "$udid" -b >/dev/null
    else
        runtime="$(runtime_for "$type")"
        if [[ -z "$runtime" ]]; then
            echo "sim_smoke: no iOS runtime supports '$type'" >&2
            exit 2
        fi
        family=iphone
        [[ "$type" == iPad* ]] && family=ipad
        name="dengine-ios-ci-$family-$n"
        udid="$(xcrun simctl create "$name" "$type" "$runtime")"
        created+=("$udid")
        echo "sim_smoke: $type ($runtime) -> $name $udid"
        xcrun simctl boot "$udid"
        xcrun simctl bootstatus "$udid" -b >/dev/null
    fi
    xcrun simctl install "$udid" "$app"

    log="$out/$tag.log"
    : >"$log"
    # --console-pty: the app's stdout and stderr; simctl returns when the app exits.
    extra=()
    [[ "$rotate" -gt 0 ]] && extra=(--rotate "$rotate")
    if [[ -n "$app_args" ]]; then
        read -r -a more <<<"$app_args"
        extra+=("${more[@]}")
    fi
    xcrun simctl launch --console-pty --terminate-running-process "$udid" "$bundle_id" \
        --frames "$frames" "${extra[@]+"${extra[@]}"}" >"$log" 2>&1 &
    launcher=$!

    # Screenshot once the app draws: it prints its window size before the first frame.
    shot="$out/$tag.png"
    for _ in $(seq 1 60); do
        grep -q "window .* pixels" "$log" 2>/dev/null && break
        kill -0 "$launcher" 2>/dev/null || break
        sleep 0.5
    done
    sleep 2
    if [[ "$rotate" -gt 0 ]]; then
        # One screenshot per orientation, each a second after the app reports the rotation.
        shoot "$out/$tag-portrait.png"
        # The app counts frames (60 or 120 Hz): give --rotate enough frames for this shot.
        if grep -q "requesting landscape" "$log"; then
            echo "sim_smoke: $type: the app rotated before the portrait screenshot (raise --rotate)" >&2
            failed=1
        fi
        if wait_lines "$log" 1 120 "orientation .* (rotated from"; then
            sleep 1
            shoot "$out/$tag-landscape.png"
        else
            echo "sim_smoke: $type: no rotation to landscape" >&2
            failed=1
        fi
        if wait_lines "$log" 2 120 "orientation .* (rotated from"; then
            sleep 1
            shoot "$out/$tag-portrait-again.png"
        else
            echo "sim_smoke: $type: no rotation back to portrait" >&2
            failed=1
        fi
    else
        shoot "$shot"
    fi

    # Wait for the app to exit after --frames, at most --timeout seconds.
    waited=0
    while kill -0 "$launcher" 2>/dev/null; do
        if [[ $waited -ge $timeout_s ]]; then
            echo "sim_smoke: $type: the app did not exit in ${timeout_s}s" >&2
            xcrun simctl terminate "$udid" "$bundle_id" >/dev/null 2>&1 || true
            break
        fi
        sleep 1
        waited=$((waited + 1))
    done
    wait "$launcher" 2>/dev/null || true

    if [[ "$rotate" -gt 0 ]]; then
        grep -E "orientation |requesting " "$log" | tr -d '\r' >"$out/$tag-orientation.txt" || true
    fi
    if grep -q -- "$expect" "$log"; then
        echo "sim_smoke: $type: PASS ($(grep -m1 'window .* pixels' "$log" | tr -d '\r'))"
    else
        echo "sim_smoke: $type: FAIL (no '$expect' in $log)" >&2
        tail -n 20 "$log" >&2 || true
        failed=1
    fi
    if [[ ${#given[@]} -gt 0 ]]; then
        xcrun simctl terminate "$udid" "$bundle_id" >/dev/null 2>&1 || true
    elif [[ $keep -eq 0 ]]; then
        xcrun simctl shutdown "$udid" >/dev/null 2>&1 || true
    fi
done

exit $failed
