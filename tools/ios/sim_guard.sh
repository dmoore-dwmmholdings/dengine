#!/usr/bin/env bash
# sim_guard.sh: run one iOS simulator smoke test under a hard time limit (DENG-907).
#
#   tools/ios/sim_guard.sh [--limit <seconds>] [--app <path.app>] [--out <dir>] -- <command> [args...]
#
# --app and --out default to the --app and --out arguments of <command> (the smoke scripts' own).
#
# Runs <command> in its own process group. When it has not exited after <seconds>, the guard
#   1. writes <out>/HANG.txt (the command, the limit, the simctl and app processes at that time),
#   2. terminates the app on every simulator in DE_IOS_SIM_UDIDS (each call is itself bounded),
#   3. sends TERM to the command's process group (its traps delete simulators it created), then
#      KILL after 10 s,
#   4. prints "sim_guard: FAIL ..." and exits 1.
# Otherwise it exits with the command's status. The logs the command wrote stay in <out>.
set -uo pipefail

limit=300
app=""
out=""
while [[ $# -gt 0 ]]; do
    case "$1" in
    --limit) limit="$2"; shift 2 ;;
    --app) app="$2"; shift 2 ;;
    --out) out="$2"; shift 2 ;;
    --) shift; break ;;
    *) echo "sim_guard: unknown argument '$1'" >&2; exit 2 ;;
    esac
done
[[ $# -gt 0 ]] || { echo "sim_guard: no command" >&2; exit 2; }
args=("$@")
for ((i = 0; i + 1 < ${#args[@]}; i++)); do
    [[ -z "$app" && "${args[i]}" == --app ]] && app="${args[i + 1]}"
    [[ -z "$out" && "${args[i]}" == --out ]] && out="${args[i + 1]}"
done
[[ -n "$out" ]] && mkdir -p "$out"
bundle_id=""
[[ -f "$app/Info.plist" ]] && bundle_id="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' "$app/Info.plist" 2>/dev/null)"

# bounded <seconds> <command...>: run it, kill it when it takes longer.
bounded() {
    local secs="$1"
    shift
    "$@" >/dev/null 2>&1 &
    local pid=$! n=0
    while kill -0 "$pid" 2>/dev/null; do
        if [[ $n -ge $secs ]]; then
            kill -KILL "$pid" 2>/dev/null
            break
        fi
        sleep 1
        n=$((n + 1))
    done
    wait "$pid" 2>/dev/null
    return 0
}

set -m # job control: the command gets its own process group, so one kill reaches its children
"$@" &
cmd=$!
set +m
timer_fired=0
n=0
while kill -0 "$cmd" 2>/dev/null; do
    if [[ $n -ge $limit ]]; then
        timer_fired=1
        break
    fi
    sleep 1
    n=$((n + 1))
done

if [[ $timer_fired -eq 0 ]]; then
    wait "$cmd"
    exit $?
fi

echo "sim_guard: FAIL: no exit after ${limit}s: $*" >&2
if [[ -n "$out" ]]; then
    {
        echo "command: $*"
        echo "limit: ${limit}s"
        echo "time: $(date)"
        echo "--- processes"
        ps -axo pid,ppid,etime,command | grep -E 'simctl|sim_smoke|lifecycle_smoke|audio_smoke|sim_guard' |
            grep -v grep | cut -c1-220
    } >"$out/HANG.txt" 2>&1
    echo "sim_guard: wrote $out/HANG.txt" >&2
fi
IFS=';' read -r -a udids <<<"${DE_IOS_SIM_UDIDS:-}"
for u in "${udids[@]+"${udids[@]}"}"; do
    [[ -n "$u" && -n "$bundle_id" ]] && bounded 20 xcrun simctl terminate "$u" "$bundle_id"
done
kill -TERM -- "-$cmd" 2>/dev/null || kill -TERM "$cmd" 2>/dev/null
for _ in 1 2 3 4 5 6 7 8 9 10; do
    kill -0 "$cmd" 2>/dev/null || break
    sleep 1
done
kill -KILL -- "-$cmd" 2>/dev/null
wait "$cmd" 2>/dev/null
# Terminate again: the app may have been relaunched by a command that was mid-launch.
for u in "${udids[@]+"${udids[@]}"}"; do
    [[ -n "$u" && -n "$bundle_id" ]] && bounded 20 xcrun simctl terminate "$u" "$bundle_id"
done
exit 1
