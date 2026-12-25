#!/usr/bin/env bash
# Run the ECMAScript conformance suite (tc39/test262) against zepra-repl.
#
#   tools/test262/run.sh                 # full run, prints the score
#   tools/test262/run.sh --check         # also fails when the score dropped
#   tools/test262/run.sh --sample 2000   # a quick sample, for a working branch
#   tools/test262/run.sh --filter language/statements/class
#
# The suite is a big checkout, so it lives outside the repository, in
# ${ZEPRA_TEST262_DIR:-~/.cache/zepra/test262}, pinned to TEST262_COMMIT below.
# Any other argument is passed to run.py; see its --help and README.md.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../../../.." && pwd)"

# The suite's commit this baseline was measured against. Bump it and the
# baseline together, in one commit, so a score change is never two things at
# once.
TEST262_COMMIT="e4a5a93b463b02653ce963c58c9fabbfaec528d3"
TEST262_DIR="${ZEPRA_TEST262_DIR:-$HOME/.cache/zepra/test262}"

if [ ! -d "$TEST262_DIR/.git" ]; then
  echo "fetching tc39/test262 into $TEST262_DIR"
  mkdir -p "$(dirname "$TEST262_DIR")"
  git clone --filter=blob:none --no-checkout https://github.com/tc39/test262 "$TEST262_DIR"
fi
if [ "$(git -C "$TEST262_DIR" rev-parse HEAD 2>/dev/null || true)" != "$TEST262_COMMIT" ]; then
  echo "checking out test262 $TEST262_COMMIT"
  git -C "$TEST262_DIR" fetch --filter=blob:none origin "$TEST262_COMMIT"
  git -C "$TEST262_DIR" checkout --force --detach "$TEST262_COMMIT"
fi

# The repl built by any of the usual build directories.
REPL="${ZEPRA_REPL:-}"
if [ -z "$REPL" ]; then
  for candidate in "$REPO"/build_ninja/bin/zepra-repl "$REPO"/build/bin/zepra-repl \
                   "$REPO"/build_ninja/zepraScript/tools/zepra-repl; do
    if [ -x "$candidate" ]; then REPL="$candidate"; break; fi
  done
fi
if [ -z "$REPL" ] || [ ! -x "$REPL" ]; then
  echo "zepra-repl not found. Build it first (./build.sh) or set ZEPRA_REPL." >&2
  exit 1
fi

exec python3 "$HERE/run.py" --repl "$REPL" --tests "$TEST262_DIR" "$@"
