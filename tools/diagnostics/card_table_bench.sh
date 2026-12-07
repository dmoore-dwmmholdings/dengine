#!/bin/sh
# card_table_bench.sh (DENG-1316): the card-table benchmark of the Playfoil parity epic (DENG-1314).
#   tools/diagnostics/card_table_bench.sh <build-dir> <out-dir> [game-executable [game args...]]
# Runs bench_table_frame's report test (simple preset, r.render_path=forward at create, render
# scale 1, no upscaler, MSAA 4x; workloads deck-browse, table-deal and close-up-tilt, 3 s warm-up
# and 10 s sample each) and writes <out-dir>/benchmark.txt, frames.csv and one PNG per workload.
# With a game executable it first runs tools/diagnostics/startup_bench.sh on it (cold and warm
# first-frame time, DENG-1322) and folds those lines into the benchmark.txt header, so one run
# reports startup and frame times. Metal only. Both parts print UNVERIFIED when the load average
# is 8 or more. BENCH_WARM_S and BENCH_SAMPLE_S override the 3 s and 10 s.
set -eu
[ $# -ge 2 ] || { echo "usage: $0 <build-dir> <out-dir> [game-executable [args...]]" >&2; exit 2; }
build=$1; out=$2; shift 2
here=$(cd "$(dirname "$0")" && pwd)
exe=$(find "$build" -type f -name bench_table_frame -perm -u+x | head -1)
[ -n "$exe" ] || { echo "bench_table_frame not found under $build (build the dev preset)" >&2; exit 2; }
mkdir -p "$out"
startup=""
if [ $# -ge 1 ]; then
    startup=$out/startup.txt
    "$here/startup_bench.sh" "$@" > "$startup"
fi
BENCH_REPORT=$out BENCH_STARTUP=$startup MTL_DEBUG_LAYER=0 \
    "$exe" --filter=table_frame.report_card_table_metal > "$out/run.log" 2>&1 || { tail -20 "$out/run.log"; exit 1; }
cat "$out/benchmark.txt"
