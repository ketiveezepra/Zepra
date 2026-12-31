# Release check (2026-12-31)

The exit checks of `plans/pending/zepra-beta.md` for 0.1.0-beta, on a **Release build** and a virtual display
(1440×900, software graphics). First on `b0c7a9a3` (`main` with #212). They found one bug, fixed below; what the fix
or #213 could change was then checked again on `dc1abc39` with the fix ("the last build").

| # | Criterion | Result |
| --: | :-- | :-- |
| 1 | No crash, 25 sites, 3 runs | **Met**: 75 loads, no crash. Two more passes with the fix, one on the last build: no crash |
| 2 | Sites usable | 22 of 25 on the last build. Google and DuckDuckGo show a bot check, IRCTC does not answer. Amazon.in asked for one click ("Continue shopping") in 2 of 5 passes. Signing in was not tried anywhere |
| 3 | 10 sites open under 550 MB, background tabs unloaded (`--unload 20`) | **Not met**: 817 and 827 MB (1,000 and 945 on 30 December) |
| 3 | After closing them, about 260 MB | **Not met**: 350 and 350 MB (374 and 381 on 30 December) |
| 3 | Idle for an hour, under 5 % growth | **Met** on `b0c7a9a3`: 249 MB after 2 minutes, never above 250, 156 at the end. Nothing was swapped out; why it fell was not checked |
| 4 | Crash recovery | **Met**, also on the last build |
| 5 | Packages install, start and uninstall on a clean Ubuntu 24.04 | **Met** for the .deb and the AppImage, on `b0c7a9a3`. Debian 13 was not repeated |

- One new tab uses 159 MB.
- Collection pauses with 10 sites: p99 63.8 and 49.9 ms, longest 126 and 143 ms (goal: p99 under 50 ms, **missed in one of
  two runs**; 33 ms on 30 December). Other pages were being loaded on the same machine during the first run, and the
  idle test ran beside both.
- test262, last build: 41,310 of 46,832 pass (88.2 %), no crash, no timeout.
- The project's own tests, last build: 1,646 of 1,646 pass; 2 more need the internet and are off by default.
- Memory, the idle hour and the packages were not repeated on the last build.

## Two results that were not Zepra's

At 10:39–10:41 the machine ran out of memory and the system stopped several programs. Bing did not start in the three
runs then under way, and the idle test ended after 2 minutes. Both were repeated: Bing loaded 3 of 3 times, and the
idle hour is the one above. Bing's three repeats replace the three loads that did not start in the count of 75.

## Found and fixed

**LinkedIn showed "Something went wrong" in 2 of 3 runs.** LinkedIn serves two start pages; the newer one loads a script
that puts an old-style class of its own at `window.EventTarget`. Zepra's web APIs are partly scripts, and those looked
that name up on each use, so `new BroadcastChannel()` was built on the page's class and `addEventListener` threw.
`AbortController`, `FileReader` and others had the same fault on any page that does this.

Zepra's scripts now keep the browser's own classes from the start of the page. The same goes for `Array.from` in XPath
and `document.fonts` (Prototype.js and MooTools replace it), the timers of the animation loop (zone.js, so Angular,
replaces them) and `document.createEvent('CustomEvent')`. LinkedIn loaded 6 of 6 times with the fix, 4 of them the
newer page. Test: `PlatformApis.ClassesThePageReplacesAreNotUsedByTheBrowser`; its animation, `document.fonts` and
`FileReader` reading parts are not covered.

## Still open

- Memory, above. What is left and its size: step 1.4t of the plan.
- A YouTube video stops after about a minute: YouTube's integrity check refuses Zepra.
- Not run here: ASan and UBSan, macOS and Windows with this fix (a pull request runs them).
