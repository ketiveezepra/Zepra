#!/usr/bin/env bash
# The 0.1.0 beta sweep (plans/pending/zepra-beta.md, Phase 0).
#
#   tools/beta-sweep/run.sh [--runs N]      load every site in sites.txt N times (default 1)
#   tools/beta-sweep/run.sh --memory        10 sites in tabs, then close them; RSS at each stage
#   tools/beta-sweep/run.sh --soak MINUTES  one tab idle for MINUTES; RSS every minute
#
# Options: --bin PATH (default build_ninja/bin/zepra_browser), --out DIR (default a new
# folder under ${TMPDIR:-/tmp}), --sites FILE, --only NAME (sites whose name contains NAME),
# --soak-url URL (default the first site), --wait SECONDS (per site, default 32),
# --capture-ms MS (default 20000), --unload-idle SECONDS (memory mode: background tabs unload
# after SECONDS idle, then the check returns to the first site's tab and records it reloaded).
#
# Each load gets a fresh profile (HOME and the XDG folders point at a new temporary folder)
# and runs on a virtual display this script starts and stops. It writes report.md and a
# contact sheet into the output folder, and exits 1 if the browser crashed anywhere.
# Each collection's pause is logged (ZEPRA_GC_LOG=1) and summed up in the report; other
# ZEPRA_GC* variables (ZEPRA_GC=0, ZEPRA_GC_MINOR=0, ZEPRA_GC_SAFEPOINTS=0, ZEPRA_GC_CHECK, ZEPRA_GC_STRESS, ZEPRA_GC_VERIFY) pass through.
set -uo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo="$(cd "$here/../.." && pwd)"

bin="$repo/build_ninja/bin/zepra_browser"
sites="$here/sites.txt"
runs=1
mode=sweep
soak_minutes=0
soak_url=""
only=""
wait_s=32
capture_ms=20000
unload_idle=""
out=""

usage() { awk 'NR > 1 && /^#/ { sub(/^# ?/, ""); print; next } NR > 1 { exit }' "${BASH_SOURCE[0]}"; }

while [ $# -gt 0 ]; do
    case "$1" in
        --runs) runs="$2"; shift 2 ;;
        --memory) mode=memory; shift ;;
        --soak) mode=soak; soak_minutes="$2"; shift 2 ;;
        --soak-url) soak_url="$2"; shift 2 ;;
        --bin) bin="$2"; shift 2 ;;
        --out) out="$2"; shift 2 ;;
        --sites) sites="$2"; shift 2 ;;
        --only) only="$2"; shift 2 ;;
        --wait) wait_s="$2"; shift 2 ;;
        --capture-ms) capture_ms="$2"; shift 2 ;;
        --unload-idle) unload_idle="$2"; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) echo "run.sh: unknown option $1" >&2; usage >&2; exit 2 ;;
    esac
done

for tool in Xvfb python3 timeout; do
    command -v "$tool" >/dev/null || { echo "run.sh: $tool is not installed" >&2; exit 2; }
done
[ -x "$bin" ] || { echo "run.sh: no browser at $bin (build it: ninja -C build_ninja)" >&2; exit 2; }
python3 -I -c 'import PIL' 2>/dev/null || { echo "run.sh: python3 needs Pillow (PIL) for the contact sheet" >&2; exit 2; }

[ -n "$out" ] || out="$(mktemp -d "${TMPDIR:-/tmp}/zepra-beta-sweep-$(date +%Y%m%d-%H%M%S)-XXXX")"
mkdir -p "$out"
out="$(cd "$out" && pwd)"

# --- Sites -------------------------------------------------------------------------------
names=(); urls=(); mems=()
while IFS=$'\t' read -r name url flag; do
    case "$name" in ''|'#'*) continue ;; esac
    if [ -n "$only" ] && [[ "${name,,}" != *"${only,,}"* ]]; then continue; fi
    names+=("$name"); urls+=("$url"); mems+=("${flag:-}")
done < "$sites"
[ ${#names[@]} -gt 0 ] || { echo "run.sh: no sites in $sites${only:+ matching '$only'}" >&2; exit 2; }

# --- Virtual display ---------------------------------------------------------------------
xvfb_pid=""
display=""
cleanup() {
    [ -n "${browser_tpid:-}" ] && kill "$browser_tpid" 2>/dev/null
    [ -n "$xvfb_pid" ] && kill "$xvfb_pid" 2>/dev/null && wait "$xvfb_pid" 2>/dev/null
}
trap cleanup EXIT
trap 'exit 130' INT TERM

start_display() {
    local n
    for n in $(seq 81 120); do
        [ -e "/tmp/.X${n}-lock" ] || [ -e "/tmp/.X11-unix/X${n}" ] && continue
        Xvfb ":$n" -screen 0 1440x900x24 -nolisten tcp >"$out/xvfb.log" 2>&1 &
        xvfb_pid=$!
        local i
        for i in $(seq 1 50); do
            # The socket comes up before Xvfb takes connections: wait until one succeeds
            [ -e "/tmp/.X11-unix/X${n}" ] && python3 -I "$here/xkeys.py" --display ":$n" check 2>/dev/null &&
                { display=":$n"; return 0; }
            kill -0 "$xvfb_pid" 2>/dev/null || break
            sleep 0.1
        done
        kill "$xvfb_pid" 2>/dev/null; xvfb_pid=""
    done
    echo "run.sh: could not start Xvfb on any display :81-:120" >&2
    exit 2
}

# --- One browser process -----------------------------------------------------------------
# launch URL LOG PROFILE [CAPTURE] [SECONDS]: starts the browser under timeout in the
# background; sets browser_tpid (the timeout process) and browser_pid (the browser).
launch() {
    local url="$1" log="$2" profile="$3" capture="${4:-}" secs="${5:-$wait_s}"
    mkdir -p "$profile/home" "$profile/config" "$profile/data" "$profile/cache"
    env DISPLAY="$display" HOME="$profile/home" \
        XDG_CONFIG_HOME="$profile/config" XDG_DATA_HOME="$profile/data" XDG_CACHE_HOME="$profile/cache" \
        ZEPRA_TRACE_LOAD=1 ZEPRA_GC_LOG="${ZEPRA_GC_LOG:-1}" ${capture:+ZEPRA_CAPTURE="$capture" ZEPRA_CAPTURE_MS="$capture_ms"} \
        timeout "$secs" "$bin" "$url" >"$log" 2>&1 &
    browser_tpid=$!
    browser_pid=""
    local i
    for i in $(seq 1 50); do
        browser_pid="$(pgrep -P "$browser_tpid" | head -n 1)"
        [ -n "$browser_pid" ] && return 0
        kill -0 "$browser_tpid" 2>/dev/null || return 0
        sleep 0.1
    done
}

# rss_kb [VmRSS|VmHWM]: the browser's resident set (or its peak), in kB; empty once it exited
rss_kb() {
    local field="${1:-VmRSS}"
    [ -n "$browser_pid" ] || return 0
    awk -v f="$field:" '$1 == f { print $2 }' "/proc/$browser_pid/status" 2>/dev/null
}

# finish: waits for the browser; sets browser_status (124 means the timeout ended it)
finish() {
    wait "$browser_tpid"
    browser_status=$?
    browser_tpid=""
}

# crashed LOG STATUS: a [FATAL] line, or an exit other than a clean one, the timeout (124)
# or the SIGTERM this script sends (143)
crashed() {
    grep -aq '\[FATAL\]' "$1" && return 0
    case "$2" in 0|124|143) return 1 ;; *) return 0 ;; esac
}

# trace_ms LOG EVENT: milliseconds from the last navigation to EVENT (ZEPRA_TRACE_LOAD lines
# "[LoadTrace] +  1477.2 first paint"); empty when it never came
trace_ms() {
    grep -a '^\[LoadTrace\]' "$1" | awk -v ev="$2" '
        { line = $0; sub(/^\[LoadTrace\] \+ */, "", line)
          t = line; sub(/ .*/, "", t); e = line; sub(/^[^ ]+ /, "", e) }
        e ~ /^navigate / { v = "" }
        e == ev && v == "" { v = t }
        END { print v }'
}

start_display
echo "Sweep output: $out (display $display)"
any_crash=0
any_fail=0

# --- Sweep: each site, each run ----------------------------------------------------------
sweep() {
    local results="$out/results.tsv"
    printf 'run\tindex\tname\turl\tcrashed\tstatus\tuncaught\tpeak_kb\tfirst_paint_ms\tload_ms\tfatal\tcapture\tlog\n' >"$results"
    local run i
    for run in $(seq 1 "$runs"); do
        mkdir -p "$out/run$run"
        for i in "${!names[@]}"; do
            local name="${names[$i]}" url="${urls[$i]}"
            local slug; slug="$(printf '%02d' "$((i + 1))")"
            local log="$out/run$run/$slug.log" bmp="$out/run$run/$slug.bmp"
            local profile; profile="$(mktemp -d "$out/profile-XXXX")"
            printf '[run %d/%d] %-18s ' "$run" "$runs" "$name"

            launch "$url" "$log" "$profile" "$bmp"
            local peak="" sample
            while kill -0 "$browser_tpid" 2>/dev/null; do
                sample="$(rss_kb VmHWM)"
                [ -n "$sample" ] && peak="$sample"
                sleep 0.5
            done
            finish
            rm -rf "$profile"

            local crash=no fatal=""
            if ! grep -aq 'Entering main loop' "$log" && ! grep -aq '\[FATAL\]' "$log"; then
                # Not a crash: the browser never got going (no display, missing resources)
                crash=no-start; any_fail=1
                fatal="did not start: $(grep -a -m1 -i 'failed\|error' "$log" | cut -c1-80)"
            elif crashed "$log" "$browser_status"; then
                crash=yes; any_crash=1
                fatal="$(grep -a '\[FATAL\] Signal' "$log" | head -n 1 | sed 's/.*Signal: //')"
                [ -n "$fatal" ] || fatal="exit $browser_status"
            fi
            local uncaught; uncaught="$(grep -ac 'Uncaught' "$log")"
            # The last navigation's first paint and window load (ZEPRA_TRACE_LOAD)
            local fp load
            fp="$(trace_ms "$log" 'first paint')"
            load="$(trace_ms "$log" 'load')"
            [ -f "$bmp" ] || bmp=""
            printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$run" "$((i + 1))" "$name" "$url" \
                "$crash" "$browser_status" "$uncaught" "${peak:-}" "${fp:-}" "${load:-}" "$fatal" "$bmp" "$log" >>"$results"
            printf 'crash=%-3s uncaught=%-4s peak=%sMB first-paint=%s load=%s\n' "$crash" "$uncaught" \
                "$(( ${peak:-0} / 1024 ))" "${fp:--}" "${load:--}"
        done
    done
    python3 -I "$here/report.py" sweep "$results" "$out" --runs "$runs" --bin "$bin"
}

# --- Memory: 10 sites in tabs, then close them -------------------------------------------
memory() {
    local results="$out/memory.tsv" log="$out/memory.log"
    local profile; profile="$(mktemp -d "$out/profile-XXXX")"
    local tab_wait=15 total=0 i
    local mem_idx=()
    for i in "${!names[@]}"; do
        [ "${mems[$i]}" = mem ] && [ "${urls[$i]}" != zepra://start ] && mem_idx+=("$i")
    done
    [ ${#mem_idx[@]} -gt 0 ] || { echo "run.sh: no sites marked 'mem' in $sites" >&2; exit 2; }
    # Generous: typing each URL through XTest takes a few seconds; the browser is stopped at the end
    total=$(( 2 * (15 + ${#mem_idx[@]} * (tab_wait + 10) + 15 + 30 + 30) ))
    printf 'stage\tsite\trss_kb\thwm_kb\n' >"$results"
    record() {
        local r h; r="$(rss_kb VmRSS)"; h="$(rss_kb VmHWM)"
        [ -n "$r" ] || echo "  (the browser is no longer running)"
        printf '%s\t%s\t%s\t%s\n' "$1" "$2" "${r:-}" "${h:-}" >>"$results"
        printf '  %-28s %-18s RSS %s MB\n' "$1" "$2" "$(( ${r:-0} / 1024 ))"
    }
    echo "[memory] new-tab page, then ${#mem_idx[@]} sites in tabs, then close them${unload_idle:+ (tabs unload after $unload_idle s idle)}"
    if [ -n "$unload_idle" ]; then
        export ZEPRA_TAB_UNLOAD_IDLE_S="$unload_idle"
        total=$((total + 60))
    fi
    launch zepra://start "$log" "$profile" "" "$total"
    sleep 15
    record "1 idle new tab" "New tab"
    local keys=(python3 -I "$here/xkeys.py" --display "$display")
    local n=0
    for i in "${mem_idx[@]}"; do
        n=$((n + 1))
        "${keys[@]}" key ctrl+t
        sleep 1
        "${keys[@]}" type "${urls[$i]}"
        "${keys[@]}" key Return
        sleep "$tab_wait"
        record "tab $n open" "${names[$i]}"
    done
    sleep 15
    record "all ${#mem_idx[@]} sites open" "-"
    if [ -n "$unload_idle" ]; then
        # Back to the first site (unloaded by now): past the new-tab page, Ctrl+Tab twice
        "${keys[@]}" key ctrl+Tab
        sleep 1
        "${keys[@]}" key ctrl+Tab
        sleep "$tab_wait"
        record "back to tab 1 (reloaded)" "${names[${mem_idx[0]}]}"
    fi
    # Close every tab, the new-tab page too: closing the last tab opens a fresh new tab
    for i in $(seq 0 "${#mem_idx[@]}"); do
        "${keys[@]}" key ctrl+w
        sleep 1
    done
    sleep 30
    record "tabs closed (+30 s)" "New tab"
    # Under tools/memprof/memory.sh each stage gets a heap dump: the last one
    # before the browser stops (dump NN is data row NN of memory.tsv)
    if [ -n "${MEMPROF_DIR:-}" ]; then
        local last; last="$MEMPROF_DIR/dump-stage$(printf %02d $(( $(wc -l < "$results") - 1 ))).txt"
        for i in $(seq 1 600); do [ -f "$last" ] && break; sleep 0.2; done
        sleep 2   # the .sparse.txt (MEMPROF_PAGES) follows the .txt
    fi
    local peak; peak="$(rss_kb VmHWM)"
    kill "$browser_tpid" 2>/dev/null
    finish
    rm -rf "$profile"
    local crash=no
    crashed "$log" "$browser_status" && { crash=yes; any_crash=1; }
    python3 -I "$here/report.py" memory "$results" "$out" --crashed "$crash" --peak "${peak:-}" --bin "$bin" --log "$log"
}

# --- Soak: one tab idle ------------------------------------------------------------------
soak() {
    local url="${soak_url:-${urls[0]}}" results="$out/soak.tsv" log="$out/soak.log"
    local profile; profile="$(mktemp -d "$out/profile-XXXX")"
    printf 'minute\trss_kb\n' >"$results"
    echo "[soak] $url idle for $soak_minutes minute(s)"
    launch "$url" "$log" "$profile" "" $(( soak_minutes * 60 + 60 ))
    local m r
    for m in $(seq 1 "$soak_minutes"); do
        sleep 60
        r="$(rss_kb VmRSS)"
        [ -n "$r" ] || break
        printf '%s\t%s\n' "$m" "$r" >>"$results"
        printf '  minute %-4s RSS %s MB\n' "$m" "$(( r / 1024 ))"
    done
    kill "$browser_tpid" 2>/dev/null
    finish
    rm -rf "$profile"
    local crash=no
    crashed "$log" "$browser_status" && { crash=yes; any_crash=1; }
    python3 -I "$here/report.py" soak "$results" "$out" --crashed "$crash" --url "$url" --bin "$bin" --log "$log"
}

case "$mode" in
    sweep) sweep ;;
    memory) memory ;;
    soak) soak ;;
esac

echo "Report: $out/report.md"
[ "$any_crash" = 0 ] || { echo "run.sh: the browser crashed (see the report)" >&2; exit 1; }
[ "$any_fail" = 0 ] || { echo "run.sh: the browser did not start for some sites (see the report)" >&2; exit 1; }
exit 0
