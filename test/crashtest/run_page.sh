#!/usr/bin/env bash
# run_page.sh BROWSER PAGE [SECONDS]: loads PAGE in the real browser on a private Xvfb display
# with a fresh profile for SECONDS (default 12) and fails if the browser crashed.
# Exits 77 (ctest: skipped) when Xvfb is not installed.
set -u
browser="$1"; page="$2"; secs="${3:-12}"
command -v Xvfb >/dev/null || { echo "Xvfb is not installed: skipped"; exit 77; }

# Xvfb picks a free display itself: tests that run at once must not share one
display_file="$(mktemp)"
Xvfb -displayfd 4 -screen 0 1280x800x24 -nolisten tcp 4>"$display_file" >/dev/null 2>&1 &
xvfb=$!
for _ in $(seq 1 100); do
    [ -s "$display_file" ] && break
    kill -0 "$xvfb" 2>/dev/null || break
    sleep 0.1
done
display="$(tr -d '[:space:]' < "$display_file")"
rm -f "$display_file"
[ -n "$display" ] && display=":$display"
[ -n "$display" ] || { echo "could not start Xvfb"; exit 1; }
profile="$(mktemp -d)"
trap 'kill "$xvfb" 2>/dev/null; rm -rf "$profile"' EXIT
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
