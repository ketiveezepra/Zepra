# shellcheck shell=bash
# Shared by build-deb.sh and build-appimage.sh (sourced, not run).
# Copyright (c) 2025-2026 KetiveeAI. All rights reserved.

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
OUTPUT_DIR="${OUTPUT_DIR:-$ROOT_DIR/dist}"

die() { echo "error: $*" >&2; exit 1; }

need() {
    local tool
    for tool in "$@"; do
        command -v "$tool" >/dev/null 2>&1 || die "$tool is missing (see installer/linux/build-deps.txt)"
    done
}

# find_build [build dir]: sets BUILD_DIR, BINARY, VERSION (0.1.0-beta) and CHANNEL.
# The version is the one compiled into the binary, so the two cannot differ.
find_build() {
    local dir header type
    if [ $# -gt 0 ]; then
        BUILD_DIR="$(cd "$1" 2>/dev/null && pwd)" || die "no build folder at $1"
    else
        BUILD_DIR=""
        for dir in build_ninja build; do
            [ -x "$ROOT_DIR/$dir/bin/zepra_browser" ] && { BUILD_DIR="$ROOT_DIR/$dir"; break; }
        done
        [ -n "$BUILD_DIR" ] || die "no build found. Run ./build.sh release first, or pass the build folder"
    fi
    BINARY="$BUILD_DIR/bin/zepra_browser"
    [ -x "$BINARY" ] || die "$BINARY is missing"

    type="$(sed -n 's/^CMAKE_BUILD_TYPE:[A-Z]*=//p' "$BUILD_DIR/CMakeCache.txt")"
    [ "$type" = Release ] || die "$BUILD_DIR is a ${type:-Debug} build. Packages need a Release build"

    header="$BUILD_DIR/generated/version.h"
    VERSION="$(sed -n 's/^#define ZEPRA_VERSION_STRING *"\(.*\)"/\1/p' "$header")"
    CHANNEL="$(sed -n 's/^#define ZEPRA_BUILD_CHANNEL *"\(.*\)"/\1/p' "$header")"
    [ -n "$VERSION" ] && [ -n "$CHANNEL" ] || die "no version in $header"
}

# stage_app <dir>: the browser as it is laid out when installed. It finds
# resources/ next to bin/ (source/platform/include/platform/resource_path.h).
stage_app() {
    local app="$1" part
    install -d "$app/bin" "$app/resources" "$app/legal"
    install -m 755 "$BINARY" "$app/bin/zepra_browser"
    # Crash logs name functions from the dynamic symbols, which strip keeps
    strip --strip-unneeded "$app/bin/zepra_browser"
    for part in icons start whatsnew; do
        cp -r "$ROOT_DIR/resources/$part" "$app/resources/$part"
    done
    cp "$ROOT_DIR/LICENSE.md" "$ROOT_DIR/legal/"* "$app/legal/"
    # Whatever the checkout's umask was, every user can read the files
    chmod -R u=rwX,go=rX "$app"
}

# stage_desktop <usr/share dir>: menu entry, icon and software-centre metadata
stage_desktop() {
    local share="$1"
    install -Dm 644 "$ROOT_DIR/installer/linux/zepra-browser.desktop" "$share/applications/zepra-browser.desktop"
    install -Dm 644 "$ROOT_DIR/resources/icons/zepra.svg" "$share/icons/hicolor/scalable/apps/zepra-browser.svg"
    install -d "$share/metainfo"
    sed -e "s/@VERSION@/$VERSION/" -e "s/@DATE@/$(date -u +%F)/" \
        "$ROOT_DIR/installer/linux/zepra-browser.metainfo.xml.in" > "$share/metainfo/com.ketiveeai.zepra-browser.metainfo.xml"
}
