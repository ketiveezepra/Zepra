#!/usr/bin/env bash
# A script paused by DevTools' debugger, end to end (plan step 2.9a):
#   1. a breakpoint clicked in Sources and a `debugger` statement pause the page; its timers wait, stepping
#      and resuming go on
#   2. while it is paused another tab opens and runs its scripts
#   3. reload, a new address, Back, closing the tab and closing the window end the paused script: nothing
#      after the pause runs
#   4. a breakpoint holds over a reload; closing DevTools resumes
#
# Usage: tools/beta-sweep/debugger-pause.sh [--bin PATH]     (about a minute)
# Needs Xvfb and python3. Exits 0 when every check passes, 1 on a failed check, 77 without Xvfb.
set -u
here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../.." && pwd)"
bin="$root/build_ninja/bin/zepra_browser"
[ "${1:-}" = --bin ] && bin="$2"
command -v Xvfb >/dev/null || { echo "SKIP: Xvfb not installed"; exit 77; }
[ -x "$bin" ] || { echo "no browser at $bin" >&2; exit 2; }

work="$(mktemp -d)"; xvfb_pid=""; browser_pid=""; server_pid=""
cleanup() {
    for p in $browser_pid $server_pid $xvfb_pid; do kill -9 "$p" 2>/dev/null; done
    [ -n "${KEEP_WORK:-}" ] && echo "kept $work" || rm -rf "$work"
}
trap cleanup EXIT

display=""
for n in $(seq 281 320); do
    [ -e "/tmp/.X11-unix/X$n" ] || [ -e "/tmp/.X$n-lock" ] && continue
    Xvfb ":$n" -noreset -screen 0 1280x800x24 -nolisten tcp >/dev/null 2>&1 &
    xvfb_pid=$!
    for _ in $(seq 1 50); do
        python3 -I "$here/xkeys.py" --display ":$n" check 2>/dev/null && { display=":$n"; break; }
        sleep 0.1
    done
    [ -n "$display" ] && break
    kill "$xvfb_pid" 2>/dev/null; xvfb_pid=""
done
[ -n "$display" ] || { echo "FAIL: no X display"; exit 1; }

# The pages tell the test what they do through requests to this server. A key
# press runs the script that pauses.
mkdir -p "$work/www"
cat > "$work/www/page.html" <<'HTML'
<!DOCTYPE html><title>Paused</title><p>page</p>
<script>
let turn = 0;
function tell(what) { fetch('/tell?' + what); }
function twice(n) {
  const result = n * 2;
  return result;
}
function work() {
  tell('before');
  debugger;
  const got = twice(++turn);
  tell('stepped=' + got);
  tell('after');
}
document.addEventListener('keydown', e => {
  if (e.key === 'p') { setTimeout(() => tell('timer'), 0); work(); }
  if (e.key === 'q') tell('quiet=' + twice(4));
});
tell('loaded');
</script>
HTML
echo '<!DOCTYPE html><title>Other</title><p>other<script>setTimeout(() => fetch("/tell?other"), 50)</script>' > "$work/www/other.html"
python3 -I -u -c '
import functools, http.server, sys
h = functools.partial(http.server.SimpleHTTPRequestHandler, directory=sys.argv[1])
s = http.server.ThreadingHTTPServer(("127.0.0.1", 0), h); print(s.server_port, flush=True); s.serve_forever()
' "$work/www" > "$work/port" 2> "$work/requests" &
server_pid=$!
for _ in $(seq 1 50); do [ -s "$work/port" ] && break; sleep 0.1; done
base="http://127.0.0.1:$(cat "$work/port")"

keys() { python3 -I "$here/xkeys.py" --display "$display" "$@"; }
address() { keys key ctrl+l; keys type "$1"; keys key Return; }
failures=0
check() { local what="$1"; shift; if "$@"; then echo "ok   $what"; else echo "FAIL $what"; failures=$((failures + 1)); fi; }
told() { for _ in $(seq 1 40); do grep -q "GET /tell?$1 " "$work/requests" && return 0; sleep 0.1; done; return 1; }
silent() { sleep 0.8; ! grep -q "GET /tell?$1 " "$work/requests"; }   # not told, given time
running() { kill -0 "$browser_pid" 2>/dev/null; }
pause() { : > "$work/requests"; keys key p; told before && silent after; }

mkdir -p "$work/home"
log="$work/browser.log"
env DISPLAY="$display" HOME="$work/home" XDG_CONFIG_HOME="$work/home/config" XDG_DATA_HOME="$work/home/data" \
    XDG_CACHE_HOME="$work/home/cache" "$bin" "$base/page.html" > "$log" 2>&1 &
browser_pid=$!
check "the page loads" told loaded
sleep 1
: > "$work/requests"; keys key p
check "without DevTools nothing pauses" told after

keys key F12; sleep 0.5
check "debugger pauses the script"            pause
check "...and the page's timers wait"         silent timer
keys key F10; keys key F10; keys key F10      # over the call, then over tell()
check "stepping over runs line by line"       told 'stepped=4'
check "...and stops after it"                 silent after
keys key ctrl+t; sleep 0.5; keys type "$base/other.html"; keys key Return
check "another tab runs its scripts meanwhile" told other
check "...the paused one still waits"         silent after
keys key ctrl+w; sleep 0.5
check "...also once the other tab is closed"  silent after
keys key F8
check "resume runs the rest"                  told after
check "...and the timer that waited"          told timer

pause; : > "$work/requests"; keys key ctrl+r
check "reload while paused loads the page"    told loaded
check "...and the old script did not go on"   silent after
sleep 0.5
pause; : > "$work/requests"; address "$base/other.html"
check "a new address while paused loads"      told other
check "...and the script did not go on"       silent after
keys key alt+Left
check "Back returns to the page"              told loaded
sleep 0.5; address "$base/page.html?2"; sleep 1.5
pause; : > "$work/requests"; keys key alt+Left
check "Back while paused goes back"           told loaded
check "...and the script did not go on"       silent after
sleep 0.5
pause; : > "$work/requests"; keys key F12
check "closing DevTools resumes"              told after

# The panel is at the bottom; Sources lists the document first, its text starts right of the list
keys key F12; sleep 0.5; keys click 349,496; sleep 0.3; keys click 180,523; sleep 0.5
keys click 338,640; sleep 0.3                 # line 6, "const result": 18 px a line from 541 on
keys click 640,300; : > "$work/requests"; keys key q
check "a breakpoint clicked in Sources pauses" silent 'quiet=8'
keys key F8
check "...and resume goes on"                 told 'quiet=8'
: > "$work/requests"; keys key ctrl+r; told loaded; sleep 0.5; keys key q
check "it still pauses after a reload"        silent 'quiet=8'
keys key F8; told 'quiet=8'

keys key ctrl+t; sleep 0.5; keys key ctrl+Tab; sleep 0.5; keys click 640,300
pause; : > "$work/requests"; keys key ctrl+w; sleep 0.5
check "the tab closes while paused"           silent after
check "no crash"                              running
address "$base/page.html"; told loaded; sleep 0.5
pause; : > "$work/requests"; keys key ctrl+q
for _ in $(seq 1 50); do running || break; sleep 0.1; done
if running; then echo "FAIL quitting while paused ends the browser"; failures=$((failures + 1))
else
    wait "$browser_pid"; status=$?
    check "quitting while paused ends the browser cleanly" [ "$status" = 0 ]
fi
check "...and the script did not go on"       silent after
check "no fatal error in the log"             bash -c "! grep -aq '\[FATAL\]' '$log'"

[ "$failures" = 0 ] && { echo "debugger pause: all checks passed"; exit 0; }
echo "$failures check(s) failed"; tail -20 "$log"; tail "$work/requests"; exit 1
