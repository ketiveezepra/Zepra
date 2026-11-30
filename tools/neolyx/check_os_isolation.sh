#!/usr/bin/env bash
# Keeps operating-system calls inside zepra::os (docs/neolyxos/PORTING.md).
#
#   tools/neolyx/check_os_isolation.sh            check (exit 1 on new files)
#   tools/neolyx/check_os_isolation.sh --update   rewrite the allowlist
#
# Fails when a file under source/ that is not in the allowlist uses POSIX or
# Linux-only interfaces that NeolyxOS does not have: <unistd.h>, <sys/...>,
# pthread_*, getenv("HOME"), signal(), /proc/, dlopen, std::filesystem.
# Allowed without listing: source/platform/src/os/ (the OS layer itself) and
# ThirdParty/. The allowlist holds the files that used them when the check
# was added; it should only shrink as files move to zepra::os.

set -euo pipefail

root="$(cd "$(dirname "$0")/../.." && pwd)"
allow="$root/tools/neolyx/os_isolation_allowlist.txt"
pattern='#[[:space:]]*include[[:space:]]*<(unistd\.h|sys/)|\bpthread_[a-z_]+\(|getenv\("HOME"\)|[^a-z_]signal\(|"/proc/|\bdlopen\(|std::filesystem'

cd "$root"
found="$(grep -rlE "$pattern" source \
            --include='*.c' --include='*.cc' --include='*.cpp' --include='*.h' --include='*.hpp' --include='*.mm' \
         | grep -vE '^source/platform/src/os/|/ThirdParty/|/third_party/' | LC_ALL=C sort -u || true)"

if [[ "${1:-}" == "--update" ]]; then
    {
        echo "# Files that call the OS directly (tools/neolyx/check_os_isolation.sh)."
        echo "# Move their system calls to zepra::os (source/platform/include/zepra/os) and"
        echo "# remove them from this list. Do not add files."
        echo "$found"
    } > "$allow"
    echo "allowlist: $(grep -vc '^#' "$allow") files"
    exit 0
fi

new="$(LC_ALL=C comm -23 <(echo "$found" | sed '/^$/d') <(grep -v '^#' "$allow" | sed '/^$/d' | LC_ALL=C sort -u))"
gone="$(LC_ALL=C comm -13 <(echo "$found" | sed '/^$/d') <(grep -v '^#' "$allow" | sed '/^$/d' | LC_ALL=C sort -u))"

if [[ -n "$gone" ]]; then
    echo "These allowlisted files no longer call the OS directly (or are gone); remove them from"
    echo "tools/neolyx/os_isolation_allowlist.txt:"
    echo "$gone" | sed 's/^/  /'
fi
if [[ -n "$new" ]]; then
    echo "FAIL: new files call the OS directly; use zepra::os (source/platform/include/zepra/os) instead:"
    while read -r f; do
        echo "  $f"
        grep -nE "$pattern" "$f" | head -3 | sed 's/^/      /'
    done <<<"$new"
    exit 1
fi
echo "RESULT: PASS OS isolation ($(echo "$found" | sed '/^$/d' | wc -l) allowlisted files left to move)"
