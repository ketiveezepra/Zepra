#!/usr/bin/env bash
# Crash recovery, end to end (plan Step 1.3):
#   1. open three tabs, kill -9 the browser
#   2. the next start offers to restore them; zepra://restore-session reopens all three
#   3. Ctrl+Q quits cleanly, and the start after that offers nothing
#
# Usage: tools/beta-sweep/crash-recovery.sh [--bin PATH]
# Needs Xvfb and python3; keys go through xkeys.py (XTest). Exits 0 when every check passes,
# 1 on a failed check, 77 when Xvfb is missing.
set -u
here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../.." && pwd)"
bin="$root/build_ninja/bin/zepra_browser"
while [ $# -gt 0 ]; do
    case "$1" in
        --bin) bin="$2"; shift 2 ;;
        *) echo "unknown option: $1" >&2; exit 2 ;;
    esac
done
command -v Xvfb >/dev/null || { echo "SKIP: Xvfb not installed"; exit 77; }
[ -x "$bin" ] || { echo "no browser at $bin" >&2; exit 2; }

work="$(mktemp -d)"
xvfb_pid=""
browser_pid=""
cleanup() {
    [ -n "$browser_pid" ] && kill -9 "$browser_pid" 2>/dev/null
    [ -n "$xvfb_pid" ] && kill "$xvfb_pid" 2>/dev/null
    [ -n "${KEEP_WORK:-}" ] && echo "kept $work" || rm -rf "$work"
}
trap cleanup EXIT

# A private display
display=""
for n in $(seq 160 220); do
    [ -e "/tmp/.X11-unix/X$n" ] || [ -e "/tmp/.X$n-lock" ] && continue
    Xvfb ":$n" -screen 0 1280x800x24 -nolisten tcp >/dev/null 2>&1 &
    xvfb_pid=$!
    for _ in $(seq 1 50); do
        python3 -I "$here/xkeys.py" --display ":$n" check 2>/dev/null && { display=":$n"; break; }
        sleep 0.1
    done
    [ -n "$display" ] && break
    kill "$xvfb_pid" 2>/dev/null; xvfb_pid=""
done
[ -n "$display" ] || { echo "FAIL: no X display"; exit 1; }

# Three local pages (no network)
mkdir -p "$work/pages" "$work/home" "$work/config" "$work/data" "$work/cache"
for p in one two three; do
    printf '<!DOCTYPE html><title>Page %s</title><h1>Page %s</h1>\n' "$p" "$p" > "$work/pages/$p.html"
done
page() { echo "file://$work/pages/$1.html"; }
profile="$work/config/zepra"

keys() { python3 -I "$here/xkeys.py" --display "$display" "$@"; }

start_browser() {  # start_browser LOG [URL]
    local log="$1"; shift
    env DISPLAY="$display" HOME="$work/home" XDG_CONFIG_HOME="$work/config" XDG_DATA_HOME="$work/data" \
        XDG_CACHE_HOME="$work/cache" "$bin" "$@" > "$log" 2>&1 &
    browser_pid=$!
    for _ in $(seq 1 300); do
        grep -aq "Entering main loop" "$log" && { sleep 2; return 0; }
        kill -0 "$browser_pid" 2>/dev/null || break
        sleep 0.1
    done
    echo "FAIL: the browser did not start (log: $log)"; tail -20 "$log"; exit 1
}

wait_exit() {  # wait_exit SECONDS: the browser's exit status, or 124 if it is still running
    for _ in $(seq 1 $(($1 * 10))); do
        kill -0 "$browser_pid" 2>/dev/null || { wait "$browser_pid"; local s=$?; browser_pid=""; return $s; }
        sleep 0.1
    done
    return 124
}

failures=0
check() {  # check "what" COMMAND...
    local what="$1"; shift
    if "$@"; then echo "ok   $what"; else echo "FAIL $what"; failures=$((failures + 1)); fi
}
open_tab() { keys key ctrl+t; sleep 0.5; keys type "$1"; keys key Return; sleep 2; }
session_has() { grep -aqF "$1" "$profile/session.tsv"; }

# --- 1. Three tabs, then kill -9 ---------------------------------------------
start_browser "$work/run1.log" "$(page one)"
open_tab "$(page two)"
open_tab "$(page three)"
sleep 2   # the session is saved about once a second
check "session saved while browsing (3 tabs, not clean)" \
    bash -c "grep -ac '^tab' '$profile/session.tsv' | grep -qx 3 && grep -aqx 'clean	0' '$profile/session.tsv'"
kill -9 "$browser_pid"; wait "$browser_pid" 2>/dev/null; browser_pid=""

# --- 2. The next start offers them; restoring reopens all three ---------------
start_browser "$work/run2.log" zepra://start
check "offer after kill -9" grep -aq "offering to restore 3 tabs" "$work/run2.log"
keys key ctrl+l; sleep 0.3
keys type zepra://restore-session; keys key Return; sleep 3
check "restored 3 tabs" grep -aq "\[Session\] Restored 3 tabs" "$work/run2.log"
check "restored tabs saved again" bash -c "grep -aqF '$(page one)' '$profile/session.tsv' && \
    grep -aqF '$(page two)' '$profile/session.tsv' && grep -aqF '$(page three)' '$profile/session.tsv'"
check "page three loaded again" grep -aqF "$(page three)" "$work/run2.log"

# --- 3. Ctrl+Q is a clean exit; the next start offers nothing ---------------
keys key ctrl+q
wait_exit 20; status=$?
check "Ctrl+Q quits with status 0 (got $status)" test "$status" -eq 0
check "clean exit recorded" grep -aqx "clean	1" "$profile/session.tsv"
check "no restore file after a clean exit" test ! -e "$profile/session-restore.tsv"

start_browser "$work/run3.log" zepra://start
check "no offer after a clean exit" bash -c "! grep -aq 'offering to restore' '$work/run3.log'"
keys key ctrl+q
wait_exit 20 || true

if [ "$failures" -gt 0 ]; then
    echo "$failures check(s) failed; logs:"; for l in "$work"/run*.log; do echo "== $l"; grep -a "Session\|FATAL" "$l"; done
    exit 1
fi
echo "crash recovery: all checks passed"
