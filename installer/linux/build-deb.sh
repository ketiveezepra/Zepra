#!/bin/bash
# Builds dist/zepra-browser_<version>_amd64.deb from a Release build.
# Copyright (c) 2025-2026 KetiveeAI. All rights reserved.
#
# Usage: installer/linux/build-deb.sh [build folder]     (default: build_ninja, then build)
#
# The package needs the glibc and libraries of the system it is built on, or
# newer. Build release packages on Ubuntu 24.04 (build-in-docker.sh does).

set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/common.sh"
need dpkg-deb dpkg-shlibdeps strip
find_build "$@"

ARCH="$(dpkg --print-architecture)"
# "~" sorts before the release: 0.1.0~beta < 0.1.0. With "-beta" apt would treat
# the final 0.1.0 as older than the beta and never update to it.
DEB_VERSION="${VERSION/-/\~}"
DEB_FILE="$OUTPUT_DIR/zepra-browser_${VERSION}_${ARCH}.deb"
PREFIX=opt/ketiveeai/zepra-browser

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
PKG="$WORK/pkg"
echo "Packaging $BINARY ($VERSION) as $DEB_FILE"

install -d -m 755 "$PKG" "$PKG/DEBIAN" "$PKG/usr/bin" "$PKG/usr/share/doc/zepra-browser"
stage_app "$PKG/$PREFIX"
stage_desktop "$PKG/usr/share"
ln -s "/$PREFIX/bin/zepra_browser" "$PKG/usr/bin/zepra-browser"

cat > "$PKG/usr/share/doc/zepra-browser/copyright" <<EOF
Format: https://www.debian.org/doc/packaging-manuals/copyright-format/1.0/
Upstream-Name: Zepra Browser
Upstream-Contact: licence@ketivee.com
Source: https://github.com/ketiveezepra/Zepra

Files: *
Copyright: 2025-2026 KetiveeAI
License: KPL-2.0
 KetiveeAI Public License Version 2.0.
 The full text is in /$PREFIX/legal/LICENSE.md.
EOF

# Library dependencies, read from the binary
mkdir "$WORK/debian"
printf 'Source: zepra-browser\n\nPackage: zepra-browser\nArchitecture: any\n' > "$WORK/debian/control"
LIB_DEPENDS="$(cd "$WORK" && dpkg-shlibdeps -O "pkg/$PREFIX/bin/zepra_browser" | sed -n 's/^shlibs:Depends=//p')"
[ -n "$LIB_DEPENDS" ] || die "dpkg-shlibdeps found no library dependencies"

# Recommends: loaded or run only when present, so the browser starts without them.
#   libavcodec  H.264, HEVC and AAC (FFmpeg; majors as in nxmedia's avcodec_backend.cpp)
#   libpulse0, libasound2  sound
#   fonts-noto-core  Hindi and other scripts that DejaVu lacks
#   libegl1, libegl-mesa0, libgl1-mesa-dri  drawing without a window, in software
#     (linux_offscreen.cpp). Only the test hook ZEPRA_OFFSCREEN does that today; they
#     belong in Depends as soon as pages are painted that way.
cat > "$PKG/DEBIAN/control" <<EOF
Package: zepra-browser
Version: $DEB_VERSION
Section: web
Priority: optional
Architecture: $ARCH
Depends: $LIB_DEPENDS, ca-certificates
Recommends: fonts-noto-core, libasound2t64 | libasound2, libavcodec62 | libavcodec61 | libavcodec60, libegl1, libegl-mesa0, libgl1-mesa-dri, libpulse0, xdg-utils
Provides: www-browser
Installed-Size: $(du -sk --exclude=DEBIAN "$PKG" | cut -f1)
Maintainer: KetiveeAI <support@ketivee.com>
Homepage: https://zepra.ketivee.com
Description: Zepra web browser ($CHANNEL)
 A web browser built from scratch by KetiveeAI, with its own JavaScript
 engine (ZepraScript), rendering engine (NXRender) and networking stack (NXNet).
 .
 This is a pre-release version for testing.
EOF

# No maintainer scripts: dpkg triggers refresh the icon cache and menu database
mkdir -p "$OUTPUT_DIR"
dpkg-deb --root-owner-group --build "$PKG" "$DEB_FILE"
dpkg-deb --field "$DEB_FILE" Version Depends Recommends Installed-Size
echo "Install with: sudo apt install $DEB_FILE"
