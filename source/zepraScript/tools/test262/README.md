# test262: the ECMAScript conformance suite

[test262](https://github.com/tc39/test262) is TC39's own test suite for the
JavaScript language: about 47,000 tests covering the syntax, the semantics and
every built-in. It is how an engine's conformance is measured, and the number
it gives is the one to watch while ZepraScript grows.

```sh
tools/test262/run.sh                      # full run, prints the score
tools/test262/run.sh --check              # also fails when the score dropped
tools/test262/run.sh --sample 2000        # a quick sample while working
tools/test262/run.sh --filter language/statements/class
tools/test262/run.sh --dirs language      # one part of the suite
```

The first run clones the suite into `~/.cache/zepra/test262` (override with
`ZEPRA_TEST262_DIR`). It is pinned to a commit in `run.sh`, so the score only
moves when the engine does. `run.sh` finds `zepra-repl` in the usual build
directories; set `ZEPRA_REPL` to point at another one.

Each test may use up to 2 GiB, so the number run at the same time matters more
for memory than for the CPU. The default is one job per two CPUs, and fewer
when that many tests at their limit would take more than half of the memory
available. `--jobs N` overrides it; keep it low when other builds are running.

## How a test is judged

Each test becomes one file — the host prelude, the suite's harness files, then
the test's own code — and runs in a fresh `zepra-repl` process with a 10 second
timeout and a 2 GiB address-space limit. The front matter of the test says how
to read the result:

| Test | Passes when |
| :-- | :-- |
| ordinary | the appended `T262-DONE` line is printed (nothing threw) |
| `negative: phase: parse` | the repl reports a parse or compile error |
| `negative:` at runtime | the body threw the error the test names (`Uncaught TypeError: ...`) |
| `flags: [async]` | `Test262:AsyncTestComplete` is printed |
| `flags: [raw]` | the file runs with no harness and no error |

A test that is killed by a signal counts as `crash`, which is always worth
looking at: it is a bug in the engine, not a missing feature.

One shortcut is worth knowing when reading a result: `onlyStrict` tests get a
`"use strict";` prefix, and every other test runs in sloppy mode only. Tests
are not run in both modes, so the score hides some strict-mode gaps.

## Skipped tests

The runner cannot drive some kinds of test at all, and those are counted
separately as `skip` rather than as failures:

- `skip-module`: ES modules — the repl has no module loader.
- `skip-realm`: needs `$262.createRealm`.
- `skip-agent`: needs `$262.agent` (Atomics on workers) or `IsHTMLDDA`.

## The baseline

`baseline.json` holds the score of a full run: totals and per-directory counts.
`--check` compares a fresh full run against it and exits non-zero when the
number of passing tests in any directory drops, or when any directory gains a
crash or a timeout. That is the regression check to run on a branch that
touches the engine.

When a change raises the score, update the baseline in the same commit:

```sh
tools/test262/run.sh --update-baseline
```

Only a full run may write the baseline; `--sample`, `--filter` and `--dirs`
are refused for both `--check` and `--update-baseline`.

`intl402` (ECMA-402) and `staging` are not part of a run: the first needs
`Intl`, which is barely started, and the second holds proposals that are not
standard yet.

## Looking at the failures

`--results FILE` writes every test's path, status, and the first line of its
failure message as JSON, which is the quickest way to find a pattern:

```sh
tools/test262/run.sh --results /tmp/res.json
python3 - <<'PY'
import json, collections
rows = json.load(open('/tmp/res.json'))
print(collections.Counter(m.split(':')[0] for _, s, m, _ in rows if s == 'fail').most_common(20))
PY
```
