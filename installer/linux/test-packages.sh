#!/bin/bash
# Checks the packages in dist/ on a clean Ubuntu 24.04 (a new container each time):
# install, start under a virtual display, load a page, quit and uninstall.
# Copyright (c) 2025-2026 KetiveeAI. All rights reserved.
#
# Usage: installer/linux/test-packages.sh [deb|appimage]...     (default: both)
#   IMAGE=ubuntu:24.04   system to test on (Debian or Ubuntu)
#   MEMORY=10g           memory limit of the container
#
# Screenshots and browser logs go to dist/test/.

set -euo pipefail

if [ "${1:-}" != --inside ]; then
    ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
    OUTPUT_DIR="${OUTPUT_DIR:-$ROOT_DIR/dist}"
    [ $# -gt 0 ] || set -- deb appimage
    for kind in "$@"; do
        case "$kind" in
            deb) pattern='*.deb' ;;
            appimage) pattern='*.AppImage' ;;
            *) echo "error: unknown package type '$kind'" >&2; exit 2 ;;
        esac
        mapfile -t found < <(find "$OUTPUT_DIR" -maxdepth 1 -name "$pattern")
        [ ${#found[@]} -eq 1 ] || { echo "error: expected one $pattern in $OUTPUT_DIR, found ${#found[@]}" >&2; exit 1; }
        mkdir -p "$OUTPUT_DIR/test/$kind"
        echo "=== ${found[0]##*/} on ${IMAGE:-ubuntu:24.04}"
        docker run --rm --init --memory "${MEMORY:-10g}" \
            --volume "${found[0]}:/pkg/${found[0]##*/}:ro" \
            --volume "$(readlink -f "${BASH_SOURCE[0]}"):/test-packages.sh:ro" \
            --volume "$OUTPUT_DIR/test/$kind:/out" --env "OUT_OWNER=$(id -u):$(id -g)" \
            "${IMAGE:-ubuntu:24.04}" bash /test-packages.sh --inside "$kind" "/pkg/${found[0]##*/}"
    done
    exit 0
fi

# ---- In the container, as root ----
KIND="$2"
PACKAGE="$3"
OUT=/out
export DEBIAN_FRONTEND=noninteractive
trap 'chown -R "$OUT_OWNER" "$OUT"' EXIT

ok()   { echo "  ok    $*"; }
fail() { echo "  FAIL  $*" >&2; tail -n 40 "$OUT"/*.log >&2 2>/dev/null || true; exit 1; }
apt_install() { apt-get install -y --no-install-recommends "$@" > "$OUT/apt.txt" 2>&1 || { tail -n 20 "$OUT/apt.txt" >&2; fail "apt-get install $*"; }; }

rm -rf "${OUT:?}"/*
apt-get update > /dev/null

if [ "$KIND" = deb ]; then
    # The package alone, without Recommends: its Depends must be enough
    apt_install "$PACKAGE"
    ok "installs with only its dependencies"
    APP=/opt/ketiveeai/zepra-browser
    RUN=(zepra-browser)
    [ "$(readlink -f /usr/bin/zepra-browser)" = "$APP/bin/zepra_browser" ] || fail "/usr/bin/zepra-browser does not lead to the browser"
    DESKTOP=/usr/share/applications/zepra-browser.desktop
    ICON=/usr/share/icons/hicolor/scalable/apps/zepra-browser.svg
else
    # What every desktop system has: the libraries build-appimage.sh leaves out
    apt_install ca-certificates fonts-dejavu-core libfontconfig1 libfreetype6 libgl1 libharfbuzz0b libstdc++6 libx11-6 zlib1g
    cp "$PACKAGE" /usr/local/bin/zepra.AppImage
    chmod 755 /usr/local/bin/zepra.AppImage
    (cd /opt && /usr/local/bin/zepra.AppImage --appimage-extract > /dev/null)
    chmod -R go=u,go-w /opt/squashfs-root
    APP=/opt/squashfs-root/opt/zepra-browser
    # Containers have no FUSE, so the AppImage unpacks itself to run
    RUN=(env APPIMAGE_EXTRACT_AND_RUN=1 /usr/local/bin/zepra.AppImage)
    DESKTOP=/opt/squashfs-root/zepra-browser.desktop
    ICON=/opt/squashfs-root/zepra-browser.svg
fi

missing="$(ldd "$APP/bin/zepra_browser" | grep 'not found' || true)"
[ -z "$missing" ] || fail "missing libraries: $missing"
ok "every library it links is there"
# libEGL is loaded only to draw without a window; many systems do not have it
[ -z "$(ldd "$APP/bin/zepra_browser" | grep libEGL || true)" ] || fail "it links to libEGL, which must stay optional"
for f in "$APP/resources/icons/zepra.svg" "$APP/resources/start/index.html" "$APP/resources/whatsnew/index.html" "$APP/legal/LICENSE.md" "$ICON"; do
    [ -s "$f" ] || fail "missing file: $f"
done
ok "resources, licence and icon are there"
! ldconfig -p | grep -q libavcodec || fail "FFmpeg is installed, so this does not test running without it"

# Only now the tools of this check, so that they cannot hide a missing dependency
apt_install desktop-file-utils imagemagick python3 x11-utils xdotool xvfb
desktop-file-validate "$DESKTOP" || fail "desktop file"
ok "desktop file is valid"

useradd --create-home tester
install -d -o tester /tmp/site
cat > /tmp/site/index.html <<'EOF'
<!DOCTYPE html><html><head><title>Package test</title><link rel="stylesheet" href="style.css"></head>
<body><h1>Package test</h1><script src="script.js"></script></body></html>
EOF
echo 'body { margin: 0; background: #00c853; color: #00c853 }' > /tmp/site/style.css
echo 'fetch("/ran?" + document.querySelector("h1").textContent.length);' > /tmp/site/script.js
(cd /tmp/site && exec python3 -m http.server 8000 --bind 127.0.0.1) > "$OUT/server.log" 2>&1 &

Xvfb :7 -noreset -screen 0 1280x800x24 +extension GLX > "$OUT/xvfb.log" 2>&1 &
export DISPLAY=:7
for _ in $(seq 50); do xdpyinfo > /dev/null 2>&1 && break; sleep 0.2; done
xdpyinfo > /dev/null 2>&1 || fail "the virtual display did not start"

wait_for() {   # wait_for <seconds> <command>...
    local end=$((SECONDS + $1)); shift
    until "$@"; do [ "$SECONDS" -lt "$end" ] || return 1; sleep 0.5; done
}
served() { grep -q "\"GET $1 HTTP/1.1\" $2" "$OUT/server.log"; }
window() { WINDOW="$(xdotool search --onlyvisible --class '^zepra-browser$' 2>/dev/null | head -n 1)"; [ -n "$WINDOW" ]; }
start() {   # start <name> [URL]: as an ordinary user with a home directory
    local name="$1"; shift
    LOG="$OUT/$name.log"
    runuser -u tester -- env HOME=/home/tester "${RUN[@]}" "$@" > "$LOG" 2>&1 &
    BROWSER=$!
    wait_for 60 window || fail "$name: no window with class zepra-browser"
}
browser_maps() {   # the files the running browser has in memory (in an AppImage its name is AppRun)
    # As its own user: root may not look into another user's process in a container
    runuser -u tester -- bash -c '
        for process in /proc/[0-9]*; do
            [[ "$(readlink "$process/exe" 2>/dev/null)" != */zepra_browser ]] || exec cat "$process/maps"
        done'
}
shot() { import -window root "$OUT/$1.png"; }
close_window() {   # what a window manager sends for the close button (Ubuntu 24.04's xdotool has no windowquit)
    python3 - "$1" <<'PY'
import ctypes, sys
x = ctypes.CDLL("libX11.so.6")
x.XOpenDisplay.restype = ctypes.c_void_p
x.XInternAtom.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int]
x.XInternAtom.restype = ctypes.c_ulong
x.XSendEvent.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_int, ctypes.c_long, ctypes.c_void_p]
x.XSync.argtypes = [ctypes.c_void_p, ctypes.c_int]
class ClientMessage(ctypes.Structure):
    _fields_ = [("type", ctypes.c_int), ("serial", ctypes.c_ulong), ("send_event", ctypes.c_int),
                ("display", ctypes.c_void_p), ("window", ctypes.c_ulong), ("message_type", ctypes.c_ulong),
                ("format", ctypes.c_int), ("data", ctypes.c_long * 5), ("pad", ctypes.c_long * 24)]
d = x.XOpenDisplay(None) or sys.exit("no display")
w = int(sys.argv[1])
e = ClientMessage(type=33, window=w, message_type=x.XInternAtom(d, b"WM_PROTOCOLS", 0), format=32)
e.data[0] = x.XInternAtom(d, b"WM_DELETE_WINDOW", 0)
if not x.XSendEvent(d, w, 0, 0, ctypes.byref(e)): sys.exit("XSendEvent failed")
x.XSync(d, 0)
PY
}
quit() {   # ask the window to close, as its close button does, and expect a clean exit
    local status=0
    kill -0 "$BROWSER" 2>/dev/null || { wait "$BROWSER" || status=$?; fail "$1: exited by itself with status $status"; }
    close_window "$WINDOW" || fail "$1: could not ask the window to close"
    for _ in $(seq 40); do kill -0 "$BROWSER" 2>/dev/null || break; sleep 0.5; done
    ! kill -0 "$BROWSER" 2>/dev/null || fail "$1: still running 20 s after its window was closed"
    wait "$BROWSER" || status=$?
    [ "$status" -eq 0 ] || fail "$1: exit status $status"
    ! grep -q '\[FATAL\]' "$OUT/$1.log" || fail "$1: crashed"
}

# First start: What's New, from the installed resources
start first-start
sleep 5
shot first-start
grep -q "Loading (async): file://.*/opt/.*/resources/whatsnew/index.html" "$LOG" || fail "resources are not read from the package"
! grep -E '\[Icons\] missing icon|Resources directory not found|No system fonts' "$LOG" || fail "resources or fonts are missing"
quit first-start
ok "first start: icons and fonts found, window closes cleanly"

# A page over HTTP with a stylesheet and a script that changes nothing but reports back
start page http://127.0.0.1:8000/index.html
wait_for 30 served /index.html 200 || fail "the page was not requested"
wait_for 30 served /style.css 200 || fail "the stylesheet was not requested"
wait_for 30 served '/ran?12' 404 || fail "the page's script did not run"
green() {
    shot page
    [ "$(convert "$OUT/page.png" -fill black +opaque '#00c853' -fill white -opaque '#00c853' -format '%[fx:int(100*mean)]' info:)" -ge 40 ]
}
wait_for 30 green || fail "the page is not on screen (page.png)"
browser_maps > "$OUT/maps.txt"
grep -q '/zepra_browser$' "$OUT/maps.txt" || fail "could not see what the browser has in memory"
! grep libEGL "$OUT/maps.txt" || fail "the browser loaded libEGL for its window"
quit page
ok "loads a page: HTML, CSS and JavaScript work, and it is on screen"

# Drawing without a window (the test hook) where libEGL is missing: an error, not a crash
if [ -z "$(ldconfig -p | grep 'libEGL\.so\.1' || true)" ]; then
    status=0
    timeout 60 runuser -u tester -- env -u DISPLAY HOME=/home/tester ZEPRA_OFFSCREEN=1 "${RUN[@]}" > "$OUT/no-egl.log" 2>&1 || status=$?
    [ "$status" -eq 1 ] && grep -q 'no EGL library' "$OUT/no-egl.log" || fail "no-egl: exit status $status, or no clear message"
    ok "without libEGL the browser works, and drawing without a window gives an error"
else
    echo "  skip  libEGL came with the tools of this check, so running without it was not tried"
fi

# TLS with the system's certificates
if [ "${OFFLINE:-}" != 1 ]; then
    start https https://example.com/
    sleep 8
    shot https
    quit https
    echo "  look  https://example.com is in https.png (not checked automatically)"
fi

if [ "$KIND" = deb ]; then
    apt-get remove -y zepra-browser > "$OUT/apt.txt" 2>&1 || fail "apt-get remove"
    left="$(find / -xdev \( -path /proc -o -path /pkg -o -path /out -o -path /home \) -prune -o \( -iname '*zepra*' -o -path '/opt/ketiveeai*' \) -print)"
    [ -z "$left" ] || fail "left behind: $left"
    [ -z "$(dpkg -l zepra-browser 2>/dev/null | grep '^rc')" ] || fail "configuration left behind"
    ok "uninstalls and leaves nothing behind (the user's profile is kept)"
else
    rm /usr/local/bin/zepra.AppImage
    ok "deleting the file removes it (the user's profile is kept)"
fi
echo "PASS: $KIND"
