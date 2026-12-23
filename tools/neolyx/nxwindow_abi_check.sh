#!/usr/bin/env bash
# Compares Zepra's copy of the libnxwindow declarations
# (source/nxrender-cpp/platform/neolyx/nxwindow_api.h) with the NeolyxOS
# SDK's nxwindow.h: struct sizes, field offsets and constants.
#
#   tools/neolyx/nxwindow_abi_check.sh <neolyx-os tree> <work dir>

set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../.." && pwd)"
nx="${1:?usage: $0 <neolyx-os tree> <work dir>}"
work="${2:?usage: $0 <neolyx-os tree> <work dir>}"
mkdir -p "$work"
CC="${CC:-gcc}"

cat > "$work/abi_sdk.c" <<'EOF'
#include "nxwindow.h"
#include "nxwindow_abi_values.h"
const long abi_sdk[] = { ABI_VALUES(ABI_AS_ITEM) };
const char* const abi_names[] = { ABI_VALUES(ABI_AS_NAME) };
const unsigned long abi_count = sizeof(abi_sdk) / sizeof(abi_sdk[0]);
EOF
cat > "$work/abi_zepra.c" <<'EOF'
#include "nxwindow_api.h"
#include "nxwindow_abi_values.h"
const long abi_zepra[] = { ABI_VALUES(ABI_AS_ITEM) };
EOF
cat > "$work/abi_main.c" <<'EOF'
#include <stdio.h>
extern const long abi_sdk[], abi_zepra[];
extern const char* const abi_names[];
extern const unsigned long abi_count;
int main(void) {
    int bad = 0;
    for (unsigned long i = 0; i < abi_count; i++) {
        if (abi_sdk[i] != abi_zepra[i]) {
            printf("MISMATCH %s: SDK %ld, Zepra %ld\n", abi_names[i], abi_sdk[i], abi_zepra[i]);
            bad = 1;
        }
    }
    printf("%lu values compared\n", abi_count);
    puts(bad ? "RESULT: FAIL nxwindow ABI differs" : "RESULT: PASS nxwindow ABI matches");
    return bad;
}
EOF

"$CC" -std=c11 -c "$work/abi_sdk.c" -o "$work/abi_sdk.o" -I"$here" \
    -I"$nx/sdk/nxwindow" -I"$nx/desktop/include" -I"$nx/kernel/include/core"
"$CC" -std=c11 -c "$work/abi_zepra.c" -o "$work/abi_zepra.o" -I"$here" \
    -I"$root/source/nxrender-cpp/platform/neolyx"
"$CC" "$work/abi_main.c" "$work/abi_sdk.o" "$work/abi_zepra.o" -o "$work/abi_check"
"$work/abi_check"
