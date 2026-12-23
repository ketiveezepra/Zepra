#!/usr/bin/env bash
# Fails when source code turns TLS certificate checks off.
#
# Every HTTPS client in the browser verifies certificates and host names; a
# "temporary" verify_ssl = false or CURLOPT_SSL_VERIFYPEER, 0 is how that
# quietly stops being true. A line that only inspects a certificate (and
# verifies it itself) may carry the marker "ci-security-grep: allow".
# Run from anywhere; CI runs it on every push.
set -euo pipefail

cd "$(dirname "$0")/.."

patterns=(
    'verify_ssl[[:space:]]*=[[:space:]]*false'
    'verify_peer[[:space:]]*=[[:space:]]*false'
    '\.verify_ssl[[:space:]]*=[[:space:]]*0'
    'VERIFYPEER,[[:space:]]*0'
    'VERIFYHOST,[[:space:]]*0'
    'setVerifyCertificate\([[:space:]]*false'
    'SSL_CTX_set_verify\([^,]*,[[:space:]]*SSL_VERIFY_NONE'
)

status=0
for pattern in "${patterns[@]}"; do
    # Tests may build insecure clients against local servers; product code may not
    if matches=$(grep -rnE --include='*.c' --include='*.cc' --include='*.cpp' --include='*.h' --include='*.hpp' \
                 --exclude-dir=test --exclude-dir=tests --exclude-dir=build --exclude-dir=_deps \
                 "$pattern" source 2>/dev/null | grep -v 'ci-security-grep: allow'); then
        echo "TLS verification turned off ($pattern):"
        echo "$matches"
        status=1
    fi
done

if [ "$status" -eq 0 ]; then
    echo "ci_security_grep: TLS verification stays on everywhere"
fi
exit "$status"
