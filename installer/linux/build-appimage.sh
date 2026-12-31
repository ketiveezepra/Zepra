#!/bin/bash
# Builds dist/ZepraBrowser-<version>-x86_64.AppImage from a Release build.
# Copyright (c) 2025-2026 KetiveeAI. All rights reserved.
#
# Usage: installer/linux/build-appimage.sh [build folder]     (default: build_ninja, then build)
#
# The AppImage runs on systems with the glibc of the build system or newer. Build
# release packages on Ubuntu 24.04 (build-in-docker.sh does).
#
# appimagetool and the AppImage runtime are downloaded once, checked against the
# sums below and kept in dist/.tools.

set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/common.sh"
need curl file ldd objdump patchelf sha256sum strip
find_build "$@"
[ "$(uname -m)" = x86_64 ] || die "only x86_64 is supported"

TOOL_URL=https://github.com/AppImage/appimagetool/releases/download/1.9.1/appimagetool-x86_64.AppImage
TOOL_SHA=ed4ce84f0d9caff66f50bcca6ff6f35aae54ce8135408b3fa33abfc3cb384eb0
RUNTIME_URL=https://github.com/AppImage/type2-runtime/releases/download/20251108/runtime-x86_64
RUNTIME_SHA=2fca8b443c92510f1483a883f60061ad09b46b978b2631c807cd873a47ec260d

# Libraries taken from the user's system: glibc, the C++ runtime, and those tied to
# its graphics driver, X server or fonts. From the AppImage project's list:
# https://github.com/AppImageCommunity/pkg2appimage/blob/master/excludelist
# The browser does not link to libEGL: it loads the system's when it draws without a
# window, and starts without it (test-packages.sh checks that).
SYSTEM_LIBS=" ld-linux-x86-64.so.2 libc.so.6 libm.so.6 libdl.so.2 libpthread.so.0 librt.so.1 libresolv.so.2
 libstdc++.so.6 libgcc_s.so.1 libGL.so.1 libGLX.so.0 libGLdispatch.so.0 libOpenGL.so.0 libEGL.so.1
 libX11.so.6 libxcb.so.1 libfontconfig.so.1 libfreetype.so.6 libharfbuzz.so.0 libexpat.so.1 libz.so.1 "

fetch() {   # fetch <url> <sha256> <file>
    if ! echo "$2  $3" | sha256sum --check --status 2>/dev/null; then
        curl -fsSL --retry 3 -o "$3" "$1"
        echo "$2  $3" | sha256sum --check --quiet || { rm -f "$3"; die "wrong checksum for $1"; }
    fi
}

TOOLS="$OUTPUT_DIR/.tools"
mkdir -p "$TOOLS"
fetch "$TOOL_URL" "$TOOL_SHA" "$TOOLS/appimagetool"
fetch "$RUNTIME_URL" "$RUNTIME_SHA" "$TOOLS/runtime"
chmod +x "$TOOLS/appimagetool"

APPIMAGE="$OUTPUT_DIR/ZepraBrowser-${VERSION}-x86_64.AppImage"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
APPDIR="$WORK/AppDir"
APP="$APPDIR/opt/zepra-browser"
echo "Packaging $BINARY ($VERSION) as $APPIMAGE"

stage_app "$APP"
stage_desktop "$APPDIR/usr/share"
# No wrapper script: the browser finds its resources and libraries from its own path
ln -s opt/zepra-browser/bin/zepra_browser "$APPDIR/AppRun"
ln -s usr/share/applications/zepra-browser.desktop "$APPDIR/zepra-browser.desktop"
ln -s usr/share/icons/hicolor/scalable/apps/zepra-browser.svg "$APPDIR/zepra-browser.svg"
ln -s zepra-browser.svg "$APPDIR/.DirIcon"

# Copy in every library that is not in SYSTEM_LIBS, and what those need. A run path
# is used, not LD_LIBRARY_PATH, which programs the browser starts would inherit.
install -d "$APP/lib"
declare -A lib_path
while read -r name _ path _; do
    if [ "$path" = not ]; then die "$name is not installed here"; fi
    lib_path[$name]="$path"
done < <(ldd "$BINARY" | grep '=>')
queue=("$APP/bin/zepra_browser")
while [ ${#queue[@]} -gt 0 ]; do
    file="${queue[0]}"; queue=("${queue[@]:1}")
    for name in $(objdump -p "$file" | awk '$1 == "NEEDED" {print $2}'); do
        if [[ " ${SYSTEM_LIBS//$'\n'/ } " == *" $name "* ]] || [ -e "$APP/lib/$name" ]; then continue; fi
        install -m 644 "${lib_path[$name]}" "$APP/lib/$name"
        patchelf --set-rpath '$ORIGIN' "$APP/lib/$name"
        queue+=("$APP/lib/$name")
        echo "  bundled $name"
    done
done
patchelf --set-rpath '$ORIGIN/../lib' "$APP/bin/zepra_browser"

# The tool is an AppImage itself; unpacking it works without FUSE (containers, CI)
APPIMAGE_EXTRACT_AND_RUN=1 ARCH=x86_64 "$TOOLS/appimagetool" --no-appstream \
    --runtime-file "$TOOLS/runtime" "$APPDIR" "$APPIMAGE"
chmod 755 "$APPIMAGE"
ls -lh "$APPIMAGE"
