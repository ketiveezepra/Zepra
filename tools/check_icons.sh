#!/usr/bin/env bash
# Fails when the browser's code names an icon that resources/icons lacks.
#
# Icons load at run time by file name (svg("close.svg"), toolbarIcon(...,
# "star.svg", ...)); a missing file draws nothing, so it is checked here
# instead. Every quoted "name.svg" literal (a bare file name, no folder) in
# the browser chrome's sources must exist in resources/icons. A line that
# names an SVG that is not an icon may carry the marker "check-icons: ignore".
# Run from anywhere; CI runs it on every push.
set -euo pipefail

cd "$(dirname "$0")/.."

dirs=(UI/browser source/integration)
status=0
names=$(grep -rhoE --include='*.cpp' --include='*.hpp' --include='*.h' \
            '"[A-Za-z0-9_-]+\.svg"' "${dirs[@]}" 2>/dev/null | grep -v '^$' | sort -u || true)
ignored=$(grep -rhE --include='*.cpp' --include='*.hpp' --include='*.h' 'check-icons: ignore' "${dirs[@]}" 2>/dev/null |
              grep -oE '"[A-Za-z0-9_-]+\.svg"' | sort -u || true)

count=0
for quoted in $names; do
    name=${quoted//\"/}
    if [ -n "$ignored" ] && grep -qxF "$quoted" <<<"$ignored"; then continue; fi
    count=$((count + 1))
    if [ ! -f "resources/icons/$name" ]; then
        echo "Missing icon: resources/icons/$name, used at:"
        grep -rnF --include='*.cpp' --include='*.hpp' --include='*.h' "$quoted" "${dirs[@]}" | sed 's/^/    /'
        status=1
    fi
done

if [ "$status" -eq 0 ]; then
    echo "check_icons: all $count icons named in the browser's sources exist"
fi
exit "$status"
