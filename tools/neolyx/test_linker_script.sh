#!/usr/bin/env bash
# Links tools/neolyx/hello_nx.cpp with cmake/neolyx/zepra_nxapp.ld and the
# NeolyxOS compile flags using the host compiler (no NeolyxOS SDK needed),
# then runs check_elf.sh on it. Also checks that the script refuses
# thread-local storage.
#
#   tools/neolyx/test_linker_script.sh <work dir>

set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../.." && pwd)"
work="${1:?usage: $0 <work dir>}"
mkdir -p "$work"
CXX="${CXX:-g++}"

flags=(-std=c++20 -O2 -m64 -march=x86-64 -mno-avx -mno-avx2 -mno-red-zone -fno-pie
       -fno-stack-protector -ffreestanding -fno-exceptions -fno-rtti -fno-threadsafe-statics
       -U__linux__ -U__gnu_linux__ -D__neolyx__=1)
link=(-nostdlib -static -no-pie -Wl,-z,noexecstack -Wl,--build-id=none -Wl,-T,"$root/cmake/neolyx/zepra_nxapp.ld")

"$CXX" "${flags[@]}" -DHELLO_NX_HOST_LINK_TEST -c "$here/hello_nx.cpp" -o "$work/hello_nx.o"
"$CXX" "${link[@]}" "$work/hello_nx.o" -o "$work/hello_nx"

bash "$here/check_elf.sh" "$work/hello_nx"

# The constructor must be in .init_array (kept by the script)
if ! readelf -SW "$work/hello_nx" | grep -q '\.init_array'; then
    echo "FAIL: .init_array missing" >&2
    exit 1
fi

# thread_local must be refused at link time
cat > "$work/tls.cpp" <<'EOF'
thread_local int t = 1;
extern "C" [[noreturn]] void _start() { volatile int v = t; (void)v; for (;;) {} }
EOF
"$CXX" "${flags[@]}" -c "$work/tls.cpp" -o "$work/tls.o"
if "$CXX" "${link[@]}" "$work/tls.o" -o "$work/tls" 2>"$work/tls.log"; then
    echo "FAIL: a program with thread-local storage linked" >&2
    exit 1
fi
grep -q "thread-local storage found" "$work/tls.log" || { cat "$work/tls.log" >&2; exit 1; }
echo "ok    thread-local storage is refused"

# An AVX instruction must be caught by check_elf.sh
cat > "$work/avx.cpp" <<'EOF'
extern "C" [[noreturn]] void _start() { asm volatile("vzeroupper"); for (;;) {} }
EOF
"$CXX" -std=c++20 -O2 -fno-pie -ffreestanding -c "$work/avx.cpp" -o "$work/avx.o"
"$CXX" "${link[@]}" "$work/avx.o" -o "$work/avx"
if bash "$here/check_elf.sh" "$work/avx" >"$work/avx.log"; then
    echo "FAIL: check_elf.sh accepted an AVX instruction" >&2
    exit 1
fi
echo "ok    check_elf.sh rejects AVX"
echo "RESULT: PASS linker script"
