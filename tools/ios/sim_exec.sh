#!/usr/bin/env bash
# sim_exec.sh: run an iOS simulator executable inside a booted simulator (DENG-891). It is the
# CMAKE_CROSSCOMPILING_EMULATOR of the ios-sim-test preset, so CTest and the test discovery run
# every unit test executable through it.
#
#   DE_IOS_SIM_UDID=<udid> tools/ios/sim_exec.sh <executable> [args...]
#
# The executable runs with `xcrun simctl spawn` in the simulator named by DE_IOS_SIM_UDID (it must
# be booted): the simulator's own runtime (dyld, libSystem, Foundation, Metal), not macOS. The exit
# status is the executable's. DE_TEST_* and DE_LOG* variables are passed into the simulator
# (simctl takes them with a SIMCTL_CHILD_ prefix). tools/ios/run_sim_tests.sh creates the
# simulator and sets DE_IOS_SIM_UDID. Exit 2: no simulator set or not booted.
set -euo pipefail

if [[ -z "${DE_IOS_SIM_UDID:-}" ]]; then
    echo "sim_exec: DE_IOS_SIM_UDID is not set. iOS simulator binaries do not run on macOS;" >&2
    echo "sim_exec: run tools/ios/run_sim_tests.sh, or boot a simulator and export its UDID." >&2
    exit 2
fi
if [[ $# -lt 1 ]]; then
    echo "sim_exec: usage: sim_exec.sh <executable> [args...]" >&2
    exit 2
fi
while IFS='=' read -r name value; do
    case "$name" in
    DE_TEST_* | DE_LOG*) export "SIMCTL_CHILD_$name=$value" ;;
    esac
done < <(env)
exec xcrun simctl spawn "$DE_IOS_SIM_UDID" "$@"
