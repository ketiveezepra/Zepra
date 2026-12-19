#!/usr/bin/env bash
# The memory check (tools/beta-sweep/run.sh --memory) with memprof attached:
# a dump at every stage the check records, into OUT.
#
#   tools/memprof/memory.sh --out DIR [--totals] [run.sh options...]
#
# --totals: sample nothing, only malloc's in-use and free totals (an undisturbed
# run; sampling raises RSS, see README.md). Other options go to run.sh.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
out="" totals=0 args=()
while [ $# -gt 0 ]; do
    case "$1" in
        --out) out="$2"; shift 2 ;;
        --totals) totals=1; shift ;;
        *) args+=("$1"); shift ;;
    esac
done
[ -n "$out" ] || { echo "memory.sh: --out DIR is required" >&2; exit 2; }
mkdir -p "$out/sweep"
so="$out/memprof.so"
cc -O2 -fPIC -shared -o "$so" "$here/memprof.c" -ldl -lpthread -lm

# One request per line the check appends to memory.tsv (the header excepted)
(
    tsv="$out/sweep/memory.tsv"
    while [ ! -f "$tsv" ]; do sleep 0.2; done  # killed if the check ends first
    seen=1
    until [ -f "$out/sweep/report.md" ]; do
        n=$(wc -l < "$tsv")
        while [ "$seen" -lt "$n" ]; do seen=$((seen + 1)); touch "$out/req-stage$(printf %02d $((seen - 1)))"; done
        sleep 0.2
    done
) &
watcher=$!

rate=${MEMPROF_RATE:-65536}
[ "$totals" = 1 ] && rate=1000000000000000
status=0
MEMPROF_EXE=zepra_browser MEMPROF_DIR="$out" MEMPROF_RATE=$rate MEMPROF_EVERY=10 LD_PRELOAD="$so" \
    "$here/../beta-sweep/run.sh" --memory --out "$out/sweep" ${args[@]+"${args[@]}"} || status=$?
sleep 1  # the last stage's request
kill "$watcher" 2>/dev/null || true
[ "$status" = 0 ] || exit "$status"
echo "Dumps: $out/dump-stageNN.* (stage NN is line NN of $out/sweep/memory.tsv); read one with"
echo "  python3 $here/report.py $out/dump-stage01.txt --top 30"
