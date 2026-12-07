#!/bin/sh
# startup_bench.sh (DENG-1322): process start to first submitted frame, cold and warm shader cache.
#   tools/diagnostics/startup_bench.sh <game-executable> [game args...]
# Runs the game with `--no-splash --frames 3` in a private HOME (so its pipeline cache starts
# empty and no other session's cache is touched): the first run is COLD, the next three are WARM
# (the median is reported). The numbers come from the host's startup report (DE_STARTUP_REPORT,
# src/host/startup_trace.c); the host marks are in the "phases" line of the last warm run.
# DE_NO_PROFILER=1 is set: Tracy's start (about 200 ms in Dev builds) is not a startup cost of a
# Shipping build. Prints UNVERIFIED when the load average is 8 or more.
set -eu
[ $# -ge 1 ] || { echo "usage: $0 <game-executable> [args...]" >&2; exit 2; }
exe=$1; shift
home=$(mktemp -d)
report=$home/startup.txt
trap 'rm -rf "$home"' EXIT
export HOME=$home DE_STARTUP_REPORT=$report DE_NO_PROFILER=${DE_NO_PROFILER:-1}
load=$(uptime | sed 's/.*load averages*: *//' | awk '{gsub(",","",$1); print $1}')
run() { "$exe" --no-splash --frames 3 "$@" >/dev/null 2>&1 || true; }
run "$@"; run "$@"; run "$@"; run "$@"
ms() { sed -n "${1}p" "$report" | sed 's/.*first_frame_ms=\([0-9.]*\).*/\1/'; }
cold=$(ms 1)
warm=$(printf '%s\n%s\n%s\n' "$(ms 2)" "$(ms 3)" "$(ms 4)" | sort -n | sed -n 2p)
tag=""
awk -v l="$load" 'BEGIN{exit !(l>=8)}' && tag=" UNVERIFIED (load average $load)"
echo "first_frame_cold_ms=$cold first_frame_warm_ms=$warm$tag"
echo "cache states: $(sed 's/^STARTUP cache=\([a-z]*\).*/\1/' "$report" | tr '\n' ' ')"
echo "phases (last run): $(tail -1 "$report" | cut -d' ' -f3-)"
