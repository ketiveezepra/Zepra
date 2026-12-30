#!/usr/bin/env bash
# Fails when the public documentation claims process isolation or a sandbox
# that the browser does not have.
#
# Today every page runs in the browser's single process with no OS sandbox.
# Documentation may describe the planned design, but each line that names it
# must say so ("planned", "not built yet", an unticked "[ ]" task...).
# When isolation ships, change this script together with the documentation.
#
# It reads one line at a time and knows only the phrases below, so it catches
# old claims coming back, not every possible new wording.
#
# Usage: tools/ci_claims_check.sh [folder]   (default: this repository)
set -euo pipefail

root="${1:-$(dirname "$0")/..}"
cd "$root"

claims=(
    'multi-?process'
    'site[- ]isolat(ed|ion)'
    '(process|capability|ipc|kernel|os) sandbox'
    'sandbox mode'
    'sandboxing enforcement'
    'sandbox(ed)? (renderer|tab|process|page)'
    'integrates? with the sandbox'
    '(→|->|:) *process isolation'
    'process isolation,'
    '(renderer|render|gpu|extension|tab) process'
    'render pid'
    'isolated webcontents'
    'ipc (broker|router|tunnel|bridging|messaging|channels)'
    'inter-process communication'
    'ipc between'
    'seccomp'
    'landlock'
    'namespace jail|chroot|ipc namespaces'
    'dropped caps|capabilities dropping|cap_sys_admin'
    'unprivileged accounts|restricted alternate user'
    '(separate|own|isolated) process(es)?( |$|\.|,)'
    'complete isolation'
    'prevents? cross-(tab|site|origin) attacks'
)
pattern=$(IFS='|'; echo "${claims[*]}")

# Wording that makes a line a plan or a denial. "WebGL implementations" is
# text copied from the WebGL specification.
allowed='planned|not built|\bstub\b|\[ \]|does not isolate|not isolated|no (os|operating system|process) sandbox|not an os sandbox|must not claim|webgl implementations'

files=()
while IFS= read -r file; do
    files+=("$file")
done < <({ find . -maxdepth 1 -name '*.md'; find docs -type f \( -name '*.md' -o -name '*.html' \); } | sed 's|^\./||' | sort)

if [ "${#files[@]}" -eq 0 ]; then
    echo "ci_claims_check: no documentation found in $PWD" >&2
    exit 2
fi

status=0
for file in "${files[@]}"; do
    # Tags go first, so markup inside a phrase does not hide it
    if matches=$(sed -E 's/<[^>]*>//g' "$file" | grep -niE -e "$pattern" | grep -viE -e "$allowed"); then
        while IFS= read -r line; do
            printf '%s:%s\n' "$file" "$(sed -E 's/^([0-9]+:)[[:space:]]+/\1 /' <<<"$line")"
        done <<<"$matches"
        status=1
    fi
done

if [ "$status" -eq 0 ]; then
    echo "ci_claims_check: no present-tense isolation or sandbox claims in ${#files[@]} files"
else
    echo
    echo "Zepra has no process isolation or OS sandbox yet. Say it is planned, or remove the claim."
fi
exit "$status"
