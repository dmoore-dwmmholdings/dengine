#!/usr/bin/env bash
# run_sim_tests.sh: the iOS simulator test run (DENG-891). One command that:
#
#   1. creates two dedicated simulators (iPhone and iPad), by UDID, and boots them headless;
#   2. builds the ios-sim-debug preset (the sample apps) and an iOS simulator test build of the
#      engine unit tests;
#   3. runs the engine unit tests inside the iPhone simulator (each test is an .app bundle; its
#      executable runs through `simctl spawn`, tools/ios/sim_exec.sh), except the tests listed in
#      tools/ios/sim_unit_exclude.txt;
#   4. runs the smoke tests (CTest label ios-sim in build/ios-sim-debug): examples/ios_sample
#      launch with an injected tap, rotation and a background/foreground cycle; hello_triangle
#      and packed_game on iPhone and iPad; audio_tone with an interruption and a background trip.
#      Each smoke test runs under tools/ios/sim_guard.sh (DENG-907): after 300 s it is a FAIL,
#      with HANG.txt in the test's output directory, the app terminated and the script killed;
#   5. collects the logs, the JUnit files and the screenshots in --out;
#   6. deletes the simulators, also on failure or Ctrl-C.
#
#   tools/ios/run_sim_tests.sh [--out <dir>] [--build-dir <dir>] [--devices "<iPhone>;<iPad>"]
#                              [--skip-unit] [--skip-smoke] [--keep-sims] [--clean] [-j N]
#                              [--idle <seconds>]
#
#   --out        where the results go (default: build/ios-sim-results)
#   --build-dir  the unit test build directory (default: $TMPDIR/dengine-ios-sim-test-<hash>).
#                It must be on the internal disk: a simulator process cannot open files on an
#                external volume such as /Volumes/..., so tests built there do not even load
#   --devices    the two device types (default "iPhone 17 Pro;iPad Pro 13-inch (M5)")
#   --skip-unit  do not build or run the unit tests
#   --skip-smoke do not build or run the smoke tests
#   --keep-sims  leave the simulators booted (their UDIDs are printed)
#   --clean      delete the unit test build directory at the end
#   -j N         build and unit test parallelism (default 6)
#   --idle       stop the run when its log has not grown for this many seconds (default 600)
#
# The host tools (de-cook, de-engine-shaders) come from build/dev; the script builds them there
# when they are missing. Exit status: 0 all passed, 1 a test or a build failed, 2 usage or setup
# error. The summary at the end has one line per step.
set -uo pipefail

here="$(cd "$(dirname "$0")/../.." && pwd)"
out="$here/build/ios-sim-results"
tmp="${TMPDIR:-/tmp}"
tmp="${tmp%/}"
build_dir="$tmp/dengine-ios-sim-test-$(printf '%s' "$here" | shasum | cut -c1-8)"
devices="iPhone 17 Pro;iPad Pro 13-inch (M5)"
skip_unit=0
skip_smoke=0
keep_sims=0
clean=0
jobs=6
idle_s=600
while [[ $# -gt 0 ]]; do
    case "$1" in
    --out) out="$2"; shift 2 ;;
    --build-dir) build_dir="$2"; shift 2 ;;
    --devices) devices="$2"; shift 2 ;;
    --skip-unit) skip_unit=1; shift ;;
    --skip-smoke) skip_smoke=1; shift ;;
    --keep-sims) keep_sims=1; shift ;;
    --clean) clean=1; shift ;;
    -j) jobs="$2"; shift 2 ;;
    --idle) idle_s="$2"; shift 2 ;;
    -h | --help) sed -n '2,37p' "$0"; exit 0 ;;
    *) echo "run_sim_tests: unknown argument '$1'" >&2; exit 2 ;;
    esac
done

say() { echo "run_sim_tests: $*"; }
die() { echo "run_sim_tests: $*" >&2; exit 2; }

# ---- Preflight ----------------------------------------------------------------------------------
for tool in xcrun cmake ctest ninja; do
    command -v "$tool" >/dev/null 2>&1 || die "'$tool' is not on PATH"
done
free_gb() { df -g "$1" | awk 'NR == 2 { print $4 }'; }
mkdir -p "$out" "$build_dir" || die "cannot create $out or $build_dir"
for d in "$here" "$build_dir"; do
    [[ "$(free_gb "$d")" -ge 20 ]] || die "under 20 GB free on the disk of $d"
done
case "$build_dir" in
/Volumes/*) die "--build-dir $build_dir is on an external volume: the simulator cannot read it" ;;
esac
out="$(cd "$out" && pwd)"
IFS=';' read -r -a types <<<"$devices"
[[ ${#types[@]} -eq 2 ]] || die "--devices needs two device types (iPhone;iPad)"

log="$out/run.log"
: >"$log"
results=()
failed=0
record() { # <step> <PASS|FAIL|SKIP> <detail>
    results+=("$(printf '%-12s %-4s %s' "$1" "$2" "$3")")
    [[ "$2" == FAIL ]] && failed=1
    return 0
}

# ---- Simulators and the idle watchdog -----------------------------------------------------------
udids=()
watchdog=""
cleanup() {
    [[ -n "$watchdog" ]] && kill "$watchdog" >/dev/null 2>&1
    if [[ $keep_sims -eq 1 ]]; then
        [[ ${#udids[@]} -gt 0 ]] && say "kept the simulators ${udids[*]}"
    else
        for u in "${udids[@]+"${udids[@]}"}"; do
            xcrun simctl shutdown "$u" >/dev/null 2>&1
            xcrun simctl delete "$u" >/dev/null 2>&1
        done
    fi
    if [[ $clean -eq 1 ]]; then
        rm -rf "$build_dir"
    fi
}
trap cleanup EXIT
trap 'echo "run_sim_tests: interrupted" >&2; exit 2' INT TERM

# Stops the run when no log grows (a hung simulator, test or build): after --idle seconds with
# no new output in --out or in the smoke test logs, kills this script's process group.
(
    last=-1
    still=0
    while sleep 30; do
        size="$(find "$out" "$here/build/ios-sim-debug/ios-sim-tests" -name '*.log' \
            -exec cat {} + 2>/dev/null | wc -c | tr -d ' ')"
        if [[ "$size" == "$last" ]]; then
            still=$((still + 30))
            if [[ $still -ge $idle_s ]]; then
                echo "run_sim_tests: no output for ${idle_s}s: stopping the run" >>"$log"
                echo "run_sim_tests: no output for ${idle_s}s: stopping the run" >&2
                kill -TERM -- "-$$" 2>/dev/null || kill -TERM "$$"
                exit 0
            fi
        else
            still=0
            last="$size"
        fi
    done
) &
watchdog=$!

runtime_for() { # the newest available iOS runtime that supports the device type $1
    xcrun simctl list runtimes -j | /usr/bin/python3 -I -c '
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
' "$1"
}

n=0
for type in "${types[@]}"; do
    n=$((n + 1))
    runtime="$(runtime_for "$type")"
    [[ -n "$runtime" ]] || die "no iOS runtime supports '$type'"
    family=iphone
    [[ "$type" == iPad* ]] && family=ipad
    u="$(xcrun simctl create "dengine-ios-ci-run-$family-$$" "$type" "$runtime")" ||
        die "cannot create a '$type' simulator"
    udids+=("$u")
    say "$type ($runtime) -> $u"
    xcrun simctl boot "$u" >>"$log" 2>&1 || die "cannot boot $u"
done
for u in "${udids[@]}"; do
    xcrun simctl bootstatus "$u" -b >>"$log" 2>&1 || die "$u did not boot"
done
record simulators PASS "${types[0]} ${udids[0]}; ${types[1]} ${udids[1]}"

# ---- Host tools ---------------------------------------------------------------------------------
host_dir="$here/build/dev"
if [[ ! -x "$host_dir/tools/cook/de-cook" ]] || ! ls "$host_dir"/tools/engine_shaders/de-engine-shaders >/dev/null 2>&1; then
    say "building the host tools in build/dev"
    if ! { [[ -f "$host_dir/CMakeCache.txt" ]] || cmake --preset dev; } >>"$log" 2>&1 ||
        ! (cd "$here" && cmake --build --preset dev --target de-cook de_engine_shaders_tool) >>"$log" 2>&1; then
        record host-tools FAIL "see $log"
        exit 1
    fi
fi

# ---- Smoke build --------------------------------------------------------------------------------
smoke_built=0
if [[ $skip_smoke -eq 0 ]]; then
    say "building the ios-sim-debug preset"
    if (cd "$here" && cmake --preset ios-sim-debug && cmake --build --preset ios-sim-debug -j "$jobs") \
        >"$out/ios-sim-debug-build.log" 2>&1; then
        record build-apps PASS "build/ios-sim-debug"
        smoke_built=1
    else
        record build-apps FAIL "$(grep -m1 -E '^FAILED|error' "$out/ios-sim-debug-build.log")"
    fi
    tail -n 3 "$out/ios-sim-debug-build.log" >>"$log"
fi

# ---- Unit tests ---------------------------------------------------------------------------------
# The build stops at nothing (-k 0): the iOS build of some tests fails (see the not-built group
# of sim_unit_exclude.txt). Each target that fails gets a <name>_NOT_BUILT test, which fails
# unless it is excluded, so a newly broken test still fails the run. These targets are not
# CTest tests and are expected to fail too.
expected_build_failures="tests/golden/de_golden
tests/unit/reflect/test_game-visualizer"
exclude="$here/tools/ios/sim_unit_exclude.txt"
if [[ $skip_unit -eq 0 ]]; then
    say "configuring and building the unit tests in $build_dir"
    export DE_IOS_SIM_UDID="${udids[0]}" # test discovery runs in the simulator at build time
    if ! cmake -S "$here" -B "$build_dir" -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE="$here/cmake/toolchains/ios-simulator-arm64.cmake" \
        -DCMAKE_BUILD_TYPE=Debug -DDE_BUILD_TESTS=ON -DDE_BUILD_TOOLS=OFF \
        -DDE_BUILD_EXAMPLES=OFF -DDE_GPU_VULKAN=OFF -DDE_HOST_TOOLS_DIR="$host_dir" \
        -DCMAKE_CROSSCOMPILING_EMULATOR="$here/tools/ios/sim_exec.sh" \
        >"$out/unit-configure.log" 2>&1; then
        record build-unit FAIL "configure failed: $out/unit-configure.log"
    else
        cmake --build "$build_dir" -j "$jobs" -- -k 0 >"$out/unit-build.log" 2>&1
        unexpected="$(grep '^FAILED:' "$out/unit-build.log" |
            sed -E 's/^FAILED: (\[code=[0-9]+\] )?//; s/ .*//; s#/CMakeFiles/([^/]+)\.dir/.*#/\1#; s#\.app/.*##; s#-temp/.*##' |
            sort -u | while read -r t; do
                name="$(basename "$t")"
                name="${name#test_}"
                grep -qxF "$t" <<<"$expected_build_failures" && continue
                grep -qx "${name}_NOT_BUILT" "$exclude" && continue
                echo "$t"
            done)"
        if [[ -n "$unexpected" ]]; then
            record build-unit FAIL "new build failures: $(echo $unexpected)"
        else
            record build-unit PASS "only the known iOS build failures"
        fi
        say "running the unit tests on ${types[0]}"
        (cd "$build_dir" && ctest -L unit -j "$jobs" --timeout 180 \
            --exclude-from-file "$exclude" --output-junit "$out/unit.xml") >"$out/unit.log" 2>&1
        rc=$?
        sum="$(grep -E 'tests passed' "$out/unit.log" | tail -n 1)"
        if [[ $rc -eq 0 ]]; then
            record unit PASS "$sum"
        else
            record unit FAIL "$sum; $(sed -n '/The following tests FAILED/,$p' "$out/unit.log" |
                grep -E '^[[:space:]]+[0-9]+ - ' | awk '{print $3}' | head -n 10 | tr '\n' ' ')"
        fi
        tail -n 3 "$out/unit.log" >>"$log"
    fi
    unset DE_IOS_SIM_UDID
else
    record unit SKIP "--skip-unit"
fi

# ---- Smoke tests --------------------------------------------------------------------------------
if [[ $skip_smoke -eq 0 && $smoke_built -eq 1 ]]; then
    say "running the smoke tests (label ios-sim) on both simulators"
    export DE_IOS_SIM_UDIDS="${udids[0]};${udids[1]}"
    (cd "$here/build/ios-sim-debug" && ctest -L ios-sim --output-on-failure \
        --output-junit "$out/smoke.xml") >"$out/smoke.log" 2>&1
    unset DE_IOS_SIM_UDIDS
    while read -r line; do
        name="$(awk '{print $4}' <<<"$line")"
        if grep -q ' Passed' <<<"$line"; then
            record "${name#ios_sim.}" PASS "$(grep -oE '[0-9.]+ sec' <<<"$line")"
        else
            record "${name#ios_sim.}" FAIL "see $out/smoke.log"
        fi
    done < <(grep -E '^ *[0-9]+/[0-9]+ Test +#' "$out/smoke.log")
    grep -qE '^ *[0-9]+/[0-9]+ Test +#' "$out/smoke.log" || record smoke FAIL "no tests ran: $out/smoke.log"
    rm -rf "$out/smoke"
    cp -R "$here/build/ios-sim-debug/ios-sim-tests" "$out/smoke" 2>/dev/null
elif [[ $skip_smoke -eq 1 ]]; then
    record smoke SKIP "--skip-smoke"
fi

# ---- Summary ------------------------------------------------------------------------------------
shots="$(find "$out" -name '*.png' 2>/dev/null | wc -l | tr -d ' ')"
echo
echo "iOS simulator tests: $([[ $failed -eq 0 ]] && echo PASS || echo FAIL)"
for r in "${results[@]}"; do
    echo "  $r"
done
echo "  results in $out ($shots screenshots)"
exit $failed
