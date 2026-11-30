#!/usr/bin/env bash
# Checks that an ELF file can run as a NeolyxOS app (docs/neolyxos/PORTING.md).
#
#   tools/neolyx/check_elf.sh <elf>
#
# NeolyxOS loads static ELF64 x86-64 executables into the user window
# [0x1000000, 0x0FF7F000) (kernel/include/mm/addrspace.h), refuses files over
# 64 MB (SPAWN_FILE_MAX), has no dynamic loader, ignores PT_TLS and saves
# FPU state with FXSAVE only, so AVX instructions fault.
#
# Prints one line per check and exits 0 only when all pass.

set -u

elf="${1:-}"
if [[ -z "$elf" || ! -f "$elf" ]]; then
    echo "usage: $0 <elf>" >&2
    exit 2
fi

USER_LOW=$((0x1000000))
USER_HIGH=$((0x0FF7F000))
MAX_BYTES=$((64 * 1024 * 1024))

fail=0
ok()  { echo "ok    $*"; }
bad() { echo "FAIL  $*"; fail=1; }

header="$(readelf -hW "$elf" 2>/dev/null)" || { echo "FAIL  not an ELF file"; exit 1; }

grep -q 'Class:[[:space:]]*ELF64' <<<"$header" && ok "ELF64" || bad "not ELF64"
grep -q 'Machine:[[:space:]]*Advanced Micro Devices X86-64' <<<"$header" && ok "x86-64" || bad "not x86-64"
grep -q 'Type:[[:space:]]*EXEC' <<<"$header" && ok "ET_EXEC (static, not PIE)" || bad "not ET_EXEC (PIE or shared object)"

phdrs="$(readelf -lW "$elf" 2>/dev/null)"
if grep -qE '^[[:space:]]+INTERP' <<<"$phdrs"; then bad "has PT_INTERP (dynamically linked)"; else ok "no PT_INTERP"; fi
if grep -qE '^[[:space:]]+DYNAMIC' <<<"$phdrs"; then bad "has PT_DYNAMIC"; else ok "no PT_DYNAMIC"; fi

tls="$(awk '$1 == "TLS" { print $6 }' <<<"$phdrs")"
if [[ -z "$tls" ]]; then
    ok "no PT_TLS"
elif (( tls == 0 )); then
    ok "PT_TLS is empty"
else
    bad "PT_TLS has $((tls)) bytes (NeolyxOS has no thread-local storage)"
fi

loads=0
while read -r vaddr memsz; do
    loads=$((loads + 1))
    lo=$((vaddr))
    hi=$((vaddr + memsz))
    if (( lo < USER_LOW || hi > USER_HIGH )); then
        bad "PT_LOAD $(printf '0x%x-0x%x' "$lo" "$hi") is outside the user window 0x1000000-0xff7f000"
    fi
done < <(awk '$1 == "LOAD" { print $3, $6 }' <<<"$phdrs")
if (( loads == 0 )); then bad "no PT_LOAD segments"; else ok "$loads PT_LOAD segments checked against the user window"; fi

size=$(stat -c %s "$elf")
if (( size > MAX_BYTES )); then
    bad "file is $size bytes, over the 64 MB spawn limit"
else
    ok "file is $size bytes ($(( size * 100 / MAX_BYTES ))% of the 64 MB spawn limit)"
fi

avx="$(objdump -d --no-show-raw-insn "$elf" 2>/dev/null | grep -cE '%[yz]mm[0-9]|%k[0-7]\b|[[:space:]]v[a-z][a-z0-9]*[[:space:]].*%xmm|[[:space:]]vzero(upper|all)' || true)"
if (( avx > 0 )); then
    bad "$avx AVX/VEX instructions (build with -mno-avx; the kernel saves FPU state with FXSAVE)"
else
    ok "no AVX instructions"
fi

if (( fail )); then
    echo "RESULT: FAIL $elf is not a valid NeolyxOS app"
    exit 1
fi
echo "RESULT: PASS $elf"
