# Release check (2026-12-30)

The exit checks of `plans/pending/zepra-beta.md` for 0.1.0-beta, repeated on `cba15a75` (`main`), on a **Release build**
and a virtual display (1440×900, software graphics).

| # | Criterion | Result |
| --: | :-- | :-- |
| 1 | No crash, 25 sites, 3 runs | **Met**: 75 loads, no crash |
| 2 | Sites usable | 19 of 25. Google, Stack Overflow, DuckDuckGo and Amazon.in showed a bot check, Hindi Wikipedia refused Zepra as automated, IRCTC did not answer. Signing in was not tried anywhere |
| 3 | 10 sites open under 550 MB, background tabs unloaded (`--unload 20`) | **Not met**: 1,000 and 945 MB |
| 3 | After closing them, about 260 MB | **Not met**: 374 and 381 MB |
| 4 | Idle for an hour, crash recovery | Not repeated; both met on 22 December |
| 5 | Packages | The release workflow's trial run stopped at its tests, see below. Packages not repeated |

- One new tab uses 160 MB (145 MB on 22 December). With all ten tabs kept loaded: 2,234 MB open, 456 MB after closing.
- Collection pauses: p99 33 ms, longest 113 ms (goal: p99 under 50 ms, **met**).
- test262: 41,309 of 46,832 pass (88.2 %), no crash, no timeout.
- The project's own tests: 1,613 of 1,613 pass; 2 more need the internet and are off by default.

## Memory grew

Older Release builds on the same day's sites, in MB, one run each. Ten sites with `--unload 20`:

| Build | New tab | 10 sites open | After closing |
| :-- | --: | --: | --: |
| 24 December (`336172ee`) | 144 | 547 | 327 |
| `cba15a75` (two runs) | 161, 160 | 1,000, 945 | 374, 381 |

BBC News alone:

| Build | Open | After closing |
| :-- | --: | --: |
| 24 December (`336172ee`) | 446 | 220 |
| 26 December (`406bc69a`, a trial merge) | 413 | 211 |
| `cba15a75` | 747 | 333 |

The growth came after 26 December. Pages load their iframes since then (#197, #199), which is the first thing to
look at; the cause has not been looked into.

## Found by the trial run

`VMStack.AsyncBodiesRunDeepAfterAnAwait` failed on GitHub's runner. Where Linux gives huge pages to every program
(`transparent_hugepage/enabled` is `always`), the script stack's first write took 2 MB, and giving pages back left the
rest of it resident. The stack now asks for normal pages. With huge pages forced, the stack tests failed in 3 of 3
runs before and passed in 3 of 3 after.
