#!/usr/bin/env bash
# device_install.sh: install a signed iOS app on a connected iPhone or iPad, and optionally launch
# it and take a screenshot (DENG-890). Uses CoreDevice (`xcrun devicectl`), Xcode 15 or later.
#
#   tools/ios/device_install.sh [--app <path.app>] [--device <udid|name>] [--list]
#                               [--launch] [--console] [--args "<app arguments>"]
#                               [--screenshot <file.png>] [--wait <seconds>] [--limit <seconds>]
#
#   --app         the signed device .app (default: build/ios-device-signed-debug/examples/
#                 hello_triangle/hello_triangle.app). Build it with the ios-device-signed-debug
#                 preset: an unsigned bundle does not install.
#   --device      the device, by UDID or name (default: the first connected iPhone or iPad)
#   --list        print the iPhones and iPads CoreDevice knows, with their state, and exit
#   --launch      launch the app after the install (the running copy is terminated first)
#   --console     with --launch: attach to the app's console until it exits (stdout and stderr)
#   --args        with --launch: more arguments for the app, split on spaces (e.g. "--frames 600")
#   --screenshot  with --launch: after --wait seconds, save a screenshot of the device's screen
#   --wait        seconds between the launch and the screenshot (default 5)
#   --limit       hard time limit of each devicectl call (default 180 s; --console: the run)
#
# The device must be paired with this Mac (connect it by cable once and tap Trust), unlocked,
# and have Developer Mode on (Settings > Privacy & Security > Developer Mode). Exit status: 0
# done, 1 the install, launch or screenshot failed, 2 usage error, 3 no device connected.
set -euo pipefail

here="$(cd "$(dirname "$0")/../.." && pwd)"
lim="$here/tools/ios/run_limited.sh"
app="$here/build/ios-device-signed-debug/examples/hello_triangle/hello_triangle.app"
device=""
list=0
launch=0
console=0
app_args=""
shot=""
wait_s=5
limit=180
while [[ $# -gt 0 ]]; do
    case "$1" in
    --app) app="$2"; shift 2 ;;
    --device) device="$2"; shift 2 ;;
    --list) list=1; shift ;;
    --launch) launch=1; shift ;;
    --console) console=1; shift ;;
    --args) app_args="$2"; shift 2 ;;
    --screenshot) shot="$2"; shift 2 ;;
    --wait) wait_s="$2"; shift 2 ;;
    --limit) limit="$2"; shift 2 ;;
    -h|--help) sed -n '2,25p' "$0"; exit 0 ;;
    *) echo "device_install: unknown argument '$1'" >&2; exit 2 ;;
    esac
done

tmp="$(mktemp -d "${TMPDIR:-/tmp}/dengine-device.XXXXXX")"
trap 'rm -rf "$tmp"' EXIT

# The iPhones and iPads CoreDevice knows: "<udid>\t<state>\t<name>\t<model>" per line. The state
# is "connected" when the device can take an install now (paired, reachable, Developer Mode on).
if ! "$lim" "$limit" xcrun devicectl list devices --quiet --json-output "$tmp/devices.json" \
        > "$tmp/list.log" 2>&1; then
    echo "device_install: 'xcrun devicectl list devices' failed:" >&2
    tail -5 "$tmp/list.log" >&2
    exit 1
fi
python3 -I - "$tmp/devices.json" > "$tmp/devices.tsv" <<'PY'
import json, sys
for d in json.load(open(sys.argv[1]))["result"]["devices"]:
    h, c, p = d.get("hardwareProperties", {}), d.get("connectionProperties", {}), d.get("deviceProperties", {})
    if h.get("reality") != "physical" or h.get("platform") != "iOS":
        continue
    if c.get("pairingState") != "paired":
        state = "not paired (connect it by cable and tap Trust)"
    elif c.get("tunnelState") == "unavailable" or not c.get("transportType"):
        state = "not reachable (unlock it, and connect it by cable or put it on this Mac's network)"
    elif p.get("developerModeStatus") not in (None, "enabled"):
        state = "Developer Mode off (Settings > Privacy & Security > Developer Mode)"
    else:
        state = "connected"
    print("\t".join([h.get("udid", ""), state, p.get("name", "?"), h.get("productType", "?")]))
PY

if [[ $list -eq 1 ]]; then
    if [[ ! -s "$tmp/devices.tsv" ]]; then
        echo "device_install: no iPhone or iPad is known to this Mac"
    else
        awk -F'\t' '{ printf "%s  %s (%s): %s\n", $1, $3, $4, $2 }' "$tmp/devices.tsv"
    fi
    exit 0
fi

if [[ -n "$device" ]]; then
    row="$(awk -F'\t' -v d="$device" '$1 == d || $3 == d' "$tmp/devices.tsv" | head -1)"
    if [[ -z "$row" ]]; then
        echo "device_install: no iPhone or iPad named or with UDID '$device'. Known devices:" >&2
        awk -F'\t' '{ printf "  %s  %s: %s\n", $1, $3, $2 }' "$tmp/devices.tsv" >&2
        exit 3
    fi
else
    row="$(awk -F'\t' '$2 == "connected"' "$tmp/devices.tsv" | head -1)"
fi
state="$(cut -f2 <<<"$row")"
if [[ -z "$row" || "$state" != "connected" ]]; then
    echo "device_install: FAIL: no iPhone or iPad is connected." >&2
    if [[ -s "$tmp/devices.tsv" ]]; then
        echo "  Devices this Mac knows:" >&2
        awk -F'\t' '{ printf "  %s  %s: %s\n", $1, $3, $2 }' "$tmp/devices.tsv" >&2
    fi
    echo "  Connect the device by cable (or the same network), unlock it, trust this Mac, and turn" >&2
    echo "  on Developer Mode (Settings > Privacy & Security > Developer Mode). Then run again." >&2
    exit 3
fi
udid="$(cut -f1 <<<"$row")"
name="$(cut -f3 <<<"$row")"
if [[ ! -d "$app" || ! -f "$app/Info.plist" ]]; then
    echo "device_install: no app bundle at $app" >&2
    echo "  build one: cmake --preset ios-device-signed-debug && cmake --build --preset ios-device-signed-debug" >&2
    exit 2
fi
if [[ ! -f "$app/embedded.mobileprovision" ]] || ! codesign --verify --strict "$app" 2>/dev/null; then
    echo "device_install: $app is not signed for a device. Build it with the" >&2
    echo "  ios-device-signed-debug preset (DE_IOS_DEVELOPMENT_TEAM, docs/ios/signing.md)." >&2
    exit 2
fi

bundle_id="$(plutil -extract CFBundleIdentifier raw -o - "$app/Info.plist")"

echo "device_install: installing $(basename "$app") ($bundle_id) on $name ($udid)"
if ! "$lim" "$limit" xcrun devicectl device install app --device "$udid" "$app" \
        > "$tmp/install.log" 2>&1; then
    echo "device_install: FAIL: the install failed:" >&2
    grep -iE 'error|fail|profile|signature|untrusted|developer mode' "$tmp/install.log" | head -10 >&2 \
        || tail -10 "$tmp/install.log" >&2
    exit 1
fi
echo "device_install: installed"
[[ $launch -eq 1 ]] || exit 0

launch_cmd=(xcrun devicectl device process launch --device "$udid" --terminate-existing)
[[ $console -eq 1 ]] && launch_cmd+=(--console)
launch_cmd+=("$bundle_id")
# shellcheck disable=SC2206 # the app arguments are split on spaces on purpose
[[ -n "$app_args" ]] && launch_cmd+=($app_args)
echo "device_install: launching $bundle_id ${app_args}"
if [[ $console -eq 1 && -z "$shot" ]]; then
    exec "$lim" "$limit" "${launch_cmd[@]}"
fi
if [[ $console -eq 1 ]]; then
    "$lim" "$limit" "${launch_cmd[@]}" &
    run_pid=$!
else
    if ! "$lim" "$limit" "${launch_cmd[@]}" > "$tmp/launch.log" 2>&1; then
        echo "device_install: FAIL: the launch failed (is the device unlocked?):" >&2
        tail -10 "$tmp/launch.log" >&2
        exit 1
    fi
    run_pid=""
fi
rc=0
if [[ -n "$shot" ]]; then
    sleep "$wait_s"
    mkdir -p "$(dirname "$shot")"
    if "$lim" "$limit" xcrun devicectl device capture screenshot --device "$udid" \
            --destination "$shot" > "$tmp/shot.log" 2>&1; then
        echo "device_install: screenshot: $shot"
    else
        echo "device_install: FAIL: the screenshot failed:" >&2
        tail -5 "$tmp/shot.log" >&2
        rc=1
    fi
fi
if [[ -n "$run_pid" ]]; then
    wait "$run_pid" || rc=1
fi
exit $rc
