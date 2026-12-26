#!/usr/bin/env bash
# Runs package_app.sh on a stand-in NeolyxOS program (hello_nx.cpp linked
# with the Zepra linker script on the host) and checks the bundle. Also
# checks that a Linux program is refused.
#
#   tools/neolyx/test_package_app.sh <work dir>

set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../.." && pwd)"
work="${1:?usage: $0 <work dir>}"
rm -rf "$work"
mkdir -p "$work/build/bin"
CXX="${CXX:-g++}"

"$CXX" -std=c++20 -O2 -m64 -march=x86-64 -mno-avx -mno-red-zone -fno-pie -fno-stack-protector \
    -ffreestanding -fno-exceptions -fno-rtti -fno-threadsafe-statics -U__linux__ -D__neolyx__=1 \
    -DHELLO_NX_HOST_LINK_TEST -c "$here/hello_nx.cpp" -o "$work/hello_nx.o"
"$CXX" -nostdlib -static -no-pie -Wl,-z,noexecstack -Wl,--build-id=none \
    -Wl,-T,"$root/cmake/neolyx/zepra_nxapp.ld" "$work/hello_nx.o" -o "$work/build/bin/zepra"

bash "$here/package_app.sh" "$work/build" --version 9.8.7 | tee "$work/package.log"

app="$work/build/package/Zepra.app"
fail() { echo "FAIL: $*" >&2; exit 1; }
[[ -x "$app/bin/zepra" ]] || fail "bin/zepra missing"
[[ -f "$app/resources/start.html" ]] || fail "start.html missing"
[[ "$(head -c 4 "$app/resources/zepra.nxi")" == NXIB ]] || fail "the app icon is missing or not an NXIB bitmap"
grep -q '"icon": "resources/zepra.nxi"' "$app/manifest.npa" || fail "manifest.npa does not name the icon"
[[ -f "$app/Makefile" ]] || fail "Makefile missing"
make -s -C "$app" >/dev/null || fail "the bundle's Makefile fails"
python3 -c 'import json,sys; m=json.load(open(sys.argv[1])); assert m["name"]=="Zepra" and m["version"]=="9.8.7" and m["binary"]=="bin/zepra", m' \
    "$app/manifest.npa" || fail "manifest.npa is not the expected JSON"
grep -qE '^[A-Za-z0-9_./-]+ +bin/zepra +/apps/Zepra$' "$work/build/package/image-apps.line" || fail "image-apps.line has the wrong form"
grep -q "of the 64 MB spawn limit" "$work/package.log" || fail "no size report"

# A Linux program must be refused
if bash "$here/package_app.sh" /bin/true --out "$work/linux" >"$work/linux.log" 2>&1; then
    fail "a Linux program was packaged"
fi
[[ ! -d "$work/linux/Zepra.app" ]] || fail "a bundle was left behind for a refused program"
echo "RESULT: PASS package test"
