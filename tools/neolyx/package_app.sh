#!/usr/bin/env bash
# Builds the NeolyxOS app bundle for Zepra (docs/neolyxos/PORTING.md).
#
#   tools/neolyx/package_app.sh <build dir | elf> [--out <dir>] [--version <v>] [--icon <file.nxi>]
#
# <build dir> is a NeolyxOS build (build-neolyx); the program is taken from
# <build dir>/bin/zepra. Output (default <build dir>/package/Zepra.app):
#
#   Zepra.app/
#     bin/zepra          the stripped static ELF (checked with check_elf.sh)
#     manifest.npa       JSON per NeolyxOS desktop/apps/APP_STRUCTURE.md
#                        (informational: nothing on NeolyxOS reads it yet)
#     resources/         start.html, and the icon zepra.nxi (--icon for another one)
#     Makefile           lets NeolyxOS's build_all.sh "build" the folder
#                        (it only checks that bin/zepra is there)
#   image-apps.line      the line to add to NeolyxOS config/image-apps.list
#
# config/image-apps.list installs one file per line, so only bin/zepra
# reaches the image as /apps/Zepra; the start page is built into the program.
# The script reports the size against the 64 MB spawn limit and the 64 MB
# FAT32 boot image.

set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../.." && pwd)"

input=""
out=""
version=""
icon="$root/source/neolyx/bundle/zepra.nxi"
while (( $# )); do
    case "$1" in
        --out) out="$2"; shift 2 ;;
        --version) version="$2"; shift 2 ;;
        --icon) icon="$2"; shift 2 ;;
        -h|--help) sed -n '2,24p' "$0"; exit 0 ;;
        *) input="$1"; shift ;;
    esac
done
[[ -n "$input" ]] || { echo "usage: $0 <build dir | elf> [--out <dir>] [--version <v>] [--icon <file.nxi>]" >&2; exit 2; }

if [[ -d "$input" ]]; then
    elf="$input/bin/zepra"
    [[ -n "$out" ]] || out="$input/package"
else
    elf="$input"
    [[ -n "$out" ]] || out="$(dirname "$input")/package"
fi
[[ -f "$elf" ]] || { echo "package_app: no program at $elf (build with the NeolyxOS toolchain first)" >&2; exit 1; }

if [[ -z "$version" ]]; then
    version="$(sed -nE 's/^project\(Zepra VERSION ([0-9.]+).*/\1/p' "$root/CMakeLists.txt" | head -1)"
    [[ -n "$version" ]] || version="0.0.0"
fi
[[ "$version" =~ ^[0-9A-Za-z.+-]+$ ]] || { echo "package_app: bad version '$version'" >&2; exit 2; }

echo "== Checking $elf"
if ! bash "$here/check_elf.sh" "$elf"; then
    echo "package_app: $elf is not a NeolyxOS program; not packaged" >&2
    exit 1
fi

app="$out/Zepra.app"
rm -rf "$app"
mkdir -p "$app/bin" "$app/resources"

strip --strip-all -o "$app/bin/zepra" "$elf" 2>/dev/null || cp "$elf" "$app/bin/zepra"
chmod 755 "$app/bin/zepra"
cp "$root/source/neolyx/bundle/start.html" "$app/resources/start.html"
icon_line=""
if [[ -n "$icon" ]]; then
    [[ -f "$icon" ]] || { echo "package_app: no icon at $icon" >&2; exit 1; }
    cp "$icon" "$app/resources/zepra.nxi"
    icon_line='    "icon": "resources/zepra.nxi",'
fi

year="$(date -u +%Y)"
{
    echo '{'
    echo '    "name": "Zepra",'
    echo "    \"version\": \"$version\","
    echo '    "bundle_id": "com.ketivee.zepra",'
    echo '    "category": "Productivity",'
    echo '    "description": "Zepra web browser (software renderer, single-threaded NeolyxOS build)",'
    echo ''
    echo '    "language": "c++",'
    echo '    "binary": "bin/zepra",'
    [[ -n "$icon_line" ]] && echo "$icon_line"
    echo '    "start_page": "resources/start.html",'
    echo ''
    echo '    "permissions": ["filesystem.read", "filesystem.write", "network"],'
    echo ''
    echo '    "requirements": {'
    echo '        "os_version": "1.0.0",'
    echo '        "abi": ["shm", "ipc", "net"],'
    echo '        "drivers": ["nxgfx"]'
    echo '    },'
    echo ''
    echo '    "author": "KetiveeAI",'
    echo "    \"copyright\": \"Copyright (c) $year KetiveeAI\","
    echo '    "license": "KPL-2.0"'
    echo '}'
} > "$app/manifest.npa"

cat > "$app/Makefile" <<'EOF'
# Zepra for NeolyxOS: prebuilt by the Zepra repository (tools/neolyx/package_app.sh).
# NeolyxOS's build_all.sh runs `make` here and then checks bin/zepra.
all:
	@test -f bin/zepra || { echo "Zepra.app: bin/zepra is missing; rebuild it from the Zepra repository"; exit 1; }
	@echo "Zepra.app: prebuilt bin/zepra"
clean:
	@true
.PHONY: all clean
EOF

# Copy Zepra.app into the NeolyxOS tree (for example to apps-prebuilt/Zepra.app)
# and add this line to config/image-apps.list
echo "apps-prebuilt/Zepra.app      bin/zepra      /apps/Zepra" > "$out/image-apps.line"

elf_bytes=$(stat -c %s "$app/bin/zepra")
total_bytes=$(du -sb "$app" | cut -f1)
limit=$((64 * 1024 * 1024))
echo "== Package: $app"
echo "   program   $elf_bytes bytes ($(( elf_bytes * 100 / limit ))% of the 64 MB spawn limit, SPAWN_FILE_MAX)"
echo "   bundle    $total_bytes bytes ($(( total_bytes * 100 / limit ))% of the 64 MB FAT32 boot image, shared with the OS)"
echo "   install   $(cat "$out/image-apps.line")   (append to config/image-apps.list)"
if (( elf_bytes > limit )); then
    echo "package_app: the program is over the 64 MB spawn limit" >&2
    exit 1
fi
echo "RESULT: PASS package"
