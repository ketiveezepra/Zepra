#!/usr/bin/env bash
# run_page.sh BROWSER PAGE [SECONDS]: loads PAGE in the real browser on a private Xvfb display
# with a fresh profile for SECONDS (default 12) and fails if the browser crashed.
# Exits 77 (ctest: skipped) when Xvfb is not installed.
set -u
browser="$1"; page="$2"; secs="${3:-12}"
command -v Xvfb >/dev/null || { echo "Xvfb is not installed: skipped"; exit 77; }

display=""
for n in $(seq 140 200); do
    [ -e "/tmp/.X${n}-lock" ] || [ -e "/tmp/.X11-unix/X${n}" ] && continue
    Xvfb ":$n" -screen 0 1280x800x24 -nolisten tcp >/dev/null 2>&1 &
    xvfb=$!
    for _ in $(seq 1 50); do
        [ -e "/tmp/.X11-unix/X${n}" ] && { display=":$n"; break; }
        kill -0 "$xvfb" 2>/dev/null || break
        sleep 0.1
    done
    [ -n "$display" ] && break
    kill "$xvfb" 2>/dev/null
done
[ -n "$display" ] || { echo "could not start Xvfb"; exit 1; }
profile="$(mktemp -d)"
trap 'kill "$xvfb" 2>/dev/null; rm -rf "$profile"' EXIT
sleep 0.5   # the socket comes up before Xvfb takes connections
mkdir -p "$profile/home" "$profile/config" "$profile/data" "$profile/cache"

log="$profile/browser.log"
env DISPLAY="$display" HOME="$profile/home" XDG_CONFIG_HOME="$profile/config" \
    XDG_DATA_HOME="$profile/data" XDG_CACHE_HOME="$profile/cache" \
    timeout "$secs" "$browser" "$page" >"$log" 2>&1
status=$?
if grep -aq '\[FATAL\]\|ERROR: AddressSanitizer' "$log" || { [ "$status" != 0 ] && [ "$status" != 124 ]; }; then
    grep -a -B20 '\[FATAL\]\|ERROR: AddressSanitizer' "$log" | tail -n 60
    echo "FAILED: the browser crashed on $page (exit $status)"
    exit 1
fi
grep -aq 'Entering main loop' "$log" || { tail -n 20 "$log"; echo "FAILED: the browser did not start"; exit 1; }
echo "OK: $page ran ${secs} s without a crash"
