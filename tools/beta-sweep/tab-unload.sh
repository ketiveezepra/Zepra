#!/usr/bin/env bash
# Background tab unloading, end to end (plan steps 1.4l and 1.4m):
#   1. three tabs: a page that scrolled and used sessionStorage, a page with typed text, a plain page
#   2. past the idle limit the first and third are unloaded; the one with typed text is not
#   3. kill -9 with unloaded tabs: the session file still lists every tab
#   4. (a second run) going back to the first tab loads it with its sessionStorage and scroll position
#   5. closing that tab and pressing Ctrl+Shift+T brings it back the same way
#
# Usage: tools/beta-sweep/tab-unload.sh [--bin PATH]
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
for n in $(seq 221 260); do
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

# The pages tell the test what they see through requests to this server
mkdir -p "$work/www"
cat > "$work/www/scrolled.html" <<'HTML'
<!DOCTYPE html><title>Scrolled</title><div style="height:5000px">tall</div>
<script>
var n = Number(sessionStorage.getItem('n') || 0) + 1;
sessionStorage.setItem('n', n);
function tell(what) { fetch('/tell?' + what); }
tell('visit=' + n);
if (n === 1) setTimeout(function () { window.scrollTo(0, 1500); }, 500);
setTimeout(function () { tell('visit=' + n + '&y=' + Math.round(window.scrollY)); }, 2000);
</script>
HTML
echo '<!DOCTYPE html><title>Typed</title><input id=f><script>document.getElementById("f").focus()</script>' > "$work/www/typed.html"
echo '<!DOCTYPE html><title>Plain</title><p>plain' > "$work/www/plain.html"
python3 -I -u -c '
import functools, http.server, sys
h = functools.partial(http.server.SimpleHTTPRequestHandler, directory=sys.argv[1])
s = http.server.ThreadingHTTPServer(("127.0.0.1", 0), h); print(s.server_port, flush=True); s.serve_forever()
' "$work/www" > "$work/port" 2> "$work/requests" &
server_pid=$!
for _ in $(seq 1 50); do [ -s "$work/port" ] && break; sleep 0.1; done
base="http://127.0.0.1:$(cat "$work/port")"

keys() { python3 -I "$here/xkeys.py" --display "$display" "$@"; }
open_tab() { keys key ctrl+t; sleep 0.5; keys type "$1"; keys key Return; sleep 3; }
failures=0
check() { local what="$1"; shift; if "$@"; then echo "ok   $what"; else echo "FAIL $what"; failures=$((failures + 1)); fi; }
unloaded() { grep -aq "\[Tab\] Unloaded tab [0-9]*: $base/$1" "$log"; }
told() { grep -q "GET /tell?$1 " "$work/requests"; }

start() {  # start NAME: a fresh profile with the three pages and a new tab in front
    log="$work/$1.log"; : > "$work/requests"
    mkdir -p "$work/$1"
    env DISPLAY="$display" HOME="$work/$1" XDG_CONFIG_HOME="$work/$1/config" XDG_DATA_HOME="$work/$1/data" \
        XDG_CACHE_HOME="$work/$1/cache" ZEPRA_TAB_UNLOAD_S=20 "$bin" "$base/scrolled.html" > "$log" 2>&1 &
    browser_pid=$!
    for _ in $(seq 1 300); do grep -aq "Entering main loop" "$log" && break; sleep 0.1; done
    sleep 5
    open_tab "$base/typed.html"; keys type hello; sleep 0.5
    open_tab "$base/plain.html"
    keys key ctrl+t
    sleep 25
}

start kill
check "the first visit scrolled"                   told 'visit=1&y=1500'
check "an idle tab is unloaded"                    unloaded plain.html
check "the scrolled tab is unloaded"               unloaded scrolled.html
check "the tab with typed text is not"             bash -c "! grep -aq 'Unloaded tab.*typed.html' '$log'"
kill -9 "$browser_pid"; wait "$browser_pid" 2>/dev/null; browser_pid=""
all_saved() { for p in scrolled typed plain; do grep -aqF "$base/$p.html" "$work/kill/config/zepra/session.tsv" || return 1; done; }
check "after kill -9 every tab is in the session"  all_saved

start return
keys key ctrl+Tab     # from the last tab round to the first
sleep 6
check "going back loads the page with its sessionStorage"  told 'visit=2'
check "...and scrolls to where it was"                     told 'visit=2&y=1500'
: > "$work/requests"
keys key ctrl+w; sleep 1
keys key ctrl+shift+T; sleep 6
check "Ctrl+Shift+T reopens the closed tab with its sessionStorage"  told 'visit=3'
check "...and scrolls to where it was"                               told 'visit=3&y=1500'
check "no crash"  bash -c "kill -0 $browser_pid && ! grep -aq '\[FATAL\]' '$log'"

[ "$failures" = 0 ] && { echo "tab unloading: all checks passed"; exit 0; }
echo "$failures check(s) failed"; grep -a '\[Tab\]\|FATAL' "$log" | tail; cat "$work/requests" | tail; exit 1
