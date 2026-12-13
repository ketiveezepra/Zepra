# Zepra 0.1.0 beta

Status: **approved by the owner** (2026-12-13); Phase 0 in progress.
Source: `docs/test-reports/2026-12-02-test-report.md` and a 12-site check on `main` at `2d147ced` (after PRs #113–#120).

## Where Zepra stands (2026-12-13)

From the test report, #2 (Wikipedia scroll), #3 (GitHub), #4 (Wikipedia scripts) and the hidden controls in #6 are fixed.
PR #116 made restyles faster. The full suite passes (1,042 tests); CI on GitHub-hosted runners is green.

The 12-site check: each site loaded with a clean profile, captured after 20 s.

| Site | Result |
| :-- | :-- |
| Wikipedia, GitHub, Hacker News, BBC News | Good |
| Bing results | Good apart from the header (no logo, oversized search box) |
| YouTube home | Shell renders; the feed needs a search or sign-in, as in other browsers |
| **Amazon.in** | **The browser crashes (SIGSEGV) while running the page's scripts** |
| Reddit | Comments render, but Lit templates print `Symbol(lit-noChange)` as text |
| MDN | The article is squeezed into a column a few words wide |
| Google search | "Unusual traffic" page |
| Stack Overflow | Cloudflare check never finishes |
| DuckDuckGo (html) | Bot challenge; its image grid is one column |

Google and DuckDuckGo likely react to the User-Agent: Zepra sends `ZepraBrowser/1.0 (NeolyxOS)` with no
`Mozilla/5.0` token, and `navigator.userAgent` is `ZepraBrowser/1.0`. That is a guess until Step 2.1 tests it.

The engine is further along than `TODO.md` (last updated 2026-10-25) says.
A probe on `main` shows these now work: regex lookbehind, named groups and backreferences, UTF-16 string lengths,
async generators and `for await`, `WeakRef`, `Intl.NumberFormat` and `structuredClone`.
Still missing: `{n,m}` quantifiers don't limit the count (`/^a{2,3}$/` matches `aaaa`), and there is no
`WebAssembly.Module`. Test report item #1 (Wasm `f32.abs`/`neg`/`copysign` emitted wrong on x86) is still open.

## Beta exit criteria (proposed; the owner confirms them in the question round)

1. **No crash on the beta site list** (Phase 0) across 3 runs each, Release build.
2. **Every site on the list is usable.** It renders its main content and passes any bot check, which needs no more than an ordinary click.
3. **Memory** (targets from `TODO.md`): 1 idle tab < 80 MB, 10 sites < 300 MB, < 100 MB after closing them, < 5 % growth over a 1-hour idle soak.
4. **Crash recovery:** after `kill -9` with 10 tabs open, the next start offers to restore them.
5. **Installers** for the beta platforms install, start and uninstall on a clean machine, from a `v0.1.0-beta` tag.
6. **Bug reports:** testers have one documented way to report a problem, with the crash log attached.

## Phases

Order: measurement first, then crashes, then site blockers, then speed and polish, then packaging. Each phase
ends with the Phase 0 sweep, so a regression shows up straight away.

### The beta site list (owner's choice, 2026-12-13: 25 global and Indian sites)

Wikipedia (English and Hindi), GitHub, Bing, Hacker News, YouTube, Google search, Stack Overflow, MDN, Amazon.in,
Reddit, DuckDuckGo, BBC News, Flipkart, IRCTC, Hindustan Times, a Hindi news site (Dainik Bhaskar), Gmail's
sign-in page (loads only; no sign-in), X, LinkedIn, Outlook's sign-in page, ChatGPT, Netflix's landing page, Zomato.
That is 24; the 25th is Zepra's own new-tab page.

### Phase 0: The beta sweep (the yardstick for every later phase)
Verified when: one command loads every site on the beta list and writes a report (crash, uncaught errors,
screenshot, RSS, load time), and its first report is committed.
Files to touch: `tools/beta-sweep/` (new), `docs/test-reports/`

#### Step 0.1: Sweep script (Size: S)
- Acceptance criteria: `tools/beta-sweep/run.sh [--runs N]` starts a virtual display, loads each URL in
  `sites.txt` with a fresh profile, and writes `report.md` plus a contact sheet. It exits non-zero on any crash.
- Verification command: `tools/beta-sweep/run.sh --runs 1`
- Files likely touched: `tools/beta-sweep/run.sh`, `tools/beta-sweep/sites.txt`, `tools/beta-sweep/sheet.py`
- Test seams: the script's own report, compared with this plan's 12-site table
- Blocked by: none

#### Step 0.2: Memory and soak measurements (Size: S)
- Acceptance criteria: the sweep records peak RSS per site. A `--memory` mode opens 10 sites in tabs, closes
  them, and records RSS at each stage. `--soak 60` runs one tab idle for 60 minutes.
- Verification command: `tools/beta-sweep/run.sh --memory`
- Files likely touched: `tools/beta-sweep/run.sh`
- Test seams: RSS read from `/proc/<pid>/status`
- Blocked by: 0.1

### Phase 1: Crashes and stability (highest risk first)
Verified when: the sweep shows no crash in 3 runs, and the ASan build loads the whole list without reports.

#### Step 1.1: Amazon.in crash (Size: S–M, until the cause is known)
- Acceptance criteria: a reduced repro in the unit or integration tests; Amazon.in loads without crashing.
- Verification command: `ctest --test-dir build_ninja -R <new test>` and the sweep
- Files likely touched: unknown until reproduced (the log ends while running a `data:text/javascript` module)
- Test seams: `zeprascript-unit-tests`, `webcore_dom_bindings_tests`
- Blocked by: 0.1
- Update (first sweep, 2026-12-13): Amazon.in did not crash in 6 runs; IRCTC and Netflix did (SIGSEGV). This step
  covers all three, one PR per cause.

#### Step 1.2: ASan sweep (Size: S)
- Acceptance criteria: an ASan/UBSan build runs the sweep; each report becomes a fix or a tracked issue.
- Verification command: the sweep against the `build_asan` binary
- Files likely touched: whatever it finds
- Test seams: a unit test per fix
- Blocked by: 0.1

#### Step 1.3: Crash recovery (Size: M)
- Acceptance criteria: open tabs are saved while browsing; after an unclean exit the next start offers to restore them; a clean exit does not ask.
- Verification command: a scripted `kill -9` test in `tools/beta-sweep/`
- Files likely touched: `source/storage/`, `source/integration/zepra_browser.cpp`
- Test seams: a storage unit test for the session file; the scripted kill test
- Blocked by: none

### Phase 2: Site blockers
Verified when: every site on the beta list meets exit criterion 2.

#### Step 2.1: User-Agent and bot checks (Size: S)
- Acceptance criteria: one Chrome-compatible UA with Zepra's name (owner's choice), e.g.
  `Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36 Zepra/0.1`,
  is used by HTTP requests, `navigator.userAgent`,
  `navigator.platform`/`appVersion` and image loads, from one place. Google search, DuckDuckGo and Stack Overflow are rechecked and the outcome recorded.
- Verification command: the sweep; `webcore_dom_bindings_tests` for `navigator`
- Files likely touched: `source/integration/zepra_browser.cpp`, `source/webCore/scripting/script_context.cpp`,
  `source/webCore/browser/lazy_image_loader.cpp`, a new `source/version` constant
- Test seams: `navigator.userAgent` test; request header test in `nxhttp_tests`
- Blocked by: 0.1
- Note: if Cloudflare still fails with a browser-like UA, the next suspects are its JS challenge (needs the APIs it
  probes) and the TLS fingerprint. That becomes its own step.

#### Step 2.2: Reddit, `Symbol(lit-noChange)` printed (Size: S)
- Acceptance criteria: Lit's `nothing`/`noChange` sentinels are never stringified into the page; Reddit's comment UI renders.
- Verification command: a `LanguageGaps` or DOM test reproducing Lit's template part update; the sweep
- Files likely touched: `source/zepraScript/` or `source/webCore/scripting/dom_bindings.cpp`
- Test seams: unit test on the reduced case
- Blocked by: 0.1

#### Step 2.3: MDN's narrow article column (Size: S)
- Acceptance criteria: MDN's article uses the grid column width; a layout test reproduces the reduced CSS.
- Verification command: `webcore_layout_tests`; the sweep
- Files likely touched: `source/webCore/browser/layout_engine.cpp` (grid)
- Test seams: `webcore_layout_tests`
- Blocked by: 0.1

#### Step 2.4: Regex `{n,m}` and the Bing header (Size: S each, done as separate PRs)
- Acceptance criteria: `{n}`, `{n,}` and `{n,m}` limit the count, both greedy and lazy. Bing's logo and search box are laid out at their real size.
- Verification command: `zeprascript-unit-tests`; the sweep
- Files likely touched: the regex engine in `source/zepraScript/`; layout or CSS for Bing
- Test seams: regex unit tests; a layout test for Bing's reduced header
- Blocked by: 0.1

#### Step 2.5: The rest of the beta list (Size: unknown, fog)
- Whatever the first full sweep finds on sites not checked yet. Each finding becomes a step of its own, S or M.
- Blocked by: 0.1

### Phase 3: Speed
Verified when: on a Release build, each site on the list paints its first content within 3 s and finishes loading within 10 s, measured on this machine's connection (median of 3 runs).

#### Step 3.1: Measure, then fix the worst (Size: M)
- Acceptance criteria: load time and time-to-first-paint per site in the sweep report. The slowest stage on the
  three slowest sites is profiled, and the top cause is fixed. `TODO.md` says the HTTP client waits on a 1 s `poll()` without keep-alive; check first whether that is still true.
- Verification command: the sweep with `--runs 3`
- Files likely touched: `source/NXNet/`, `source/webCore/browser/layout_engine.cpp`
- Test seams: `nxhttp_tests`; the sweep's timing
- Blocked by: 0.1

### Phase 4: Product polish
Verified when: the checklist below is ticked on a Release build on each beta platform.

#### Step 4.1: Test report items #8–#10 (Size: S)
- Acceptance criteria: browser shortcuts work while DevTools has focus, and Escape closes Settings. Version strings
  all come from `ZEPRA_VERSION_STRING`. The 20 build-output files at the repo root (`build-win/`, `build_*.txt`,
  `err*.txt`, `CTestTestfile.cmake`, `ZepraConfigVersion.cmake`) are removed and ignored. Re-verify each item first; some may already be fixed.
- Verification command: manual checklist; `git ls-files` for the build files
- Files likely touched: `source/integration/`, `.gitignore`
- Blocked by: none

#### Step 4.2: Bug reporting (Size: S)
- Acceptance criteria: Help → "Report a problem" opens a new GitHub issue on `ketiveezepra/Zepra` in the
  system browser (owner's choice), with the version, OS and the last crash log (`[FATAL]` output) filled in.
  Long logs are put on the clipboard for pasting, because issue URLs have a length limit. Nothing leaves the machine without the tester's click.
- Files likely touched: `source/integration/`, crash handler
- Blocked by: none

#### Step 4.3: Update `TODO.md` and the beta guide (Size: S)
- Acceptance criteria: `TODO.md` lists what is true on `main`; `docs/beta-guide.html` gives the real install steps, known issues and how to report bugs.
- Blocked by: Phases 1–3 (known issues come from them)

### Phase 5: Packaging and release
Verified when: exit criterion 5 holds for each beta platform.

#### Step 5.1: Linux packages (Size: M)
- Acceptance criteria: `installer/linux/build-deb.sh` and `build-appimage.sh` produce packages from a Release
  build. They install, start and uninstall on a clean Ubuntu 24.04 VM. FFmpeg stays optional, as decided 2026-11-30.
- Verification command: install test on a clean VM or container with a display
- Blocked by: Phase 1

#### Step 5.3: Release workflow and tag (Size: S)
- Acceptance criteria: pushing tag `v0.1.0-beta` runs `release.yml`, which attaches the packages and release notes to a GitHub prerelease. The owner pushes the tag.
- Blocked by: 5.1, 4.3

## Decision log
| Decision | Chosen option | Why |
| --- | --- | --- |
| Measure before fixing | Phase 0 sweep first | Every later phase is judged by it; the 12-site check already found a crash the report missed |
| Media codecs | FFmpeg at run time, optional (2026-11-30) | Already decided by the owner; not reopened |
| Beta platforms | Linux x64 only (.deb and AppImage) | Owner's choice 2026-12-13; Windows and macOS in a later beta |
| User-Agent | Chrome-compatible string ending in `Zepra/0.1` | Owner's choice 2026-12-13; what Edge and Brave do |
| Bug reports | Prefilled GitHub issue, opened by the tester | Owner's choice 2026-12-13; no server, nothing sent without a click |
| NeolyxOS | Ordinary userspace app; `--recovery` mode belongs to NeolyxOS Rescue (2026-11-30) | Already decided; the Linux beta does not depend on it |

## Not yet specified
- Phase 2: answered by the first sweep (`docs/test-reports/2026-12-13-beta-sweep.md`): Flipkart, Gmail sign-in,
  Outlook sign-in, ChatGPT and X are not usable yet; IRCTC and Netflix crash.
- Phase 2: whether Cloudflare's check passes with a browser-like UA, or needs JS APIs or TLS changes (answered by Step 2.1).

## Always / Never
- Always: one PR per step, tests with each fix, the sweep after each phase, ops tasks for each PR.
- Always: fixes follow the web standards; no site-specific hacks keyed on a domain.
- Never in the beta: extensions, sync or accounts, WebGL/WebGPU apps, sign-in to Google or Microsoft accounts, DRM video.
- Never: push to `main`, merge, or push the release tag (the owner does those).

## Progress
| Phase | Status |
| --- | --- |
| 0. Beta sweep | script and first report in review (#121); 2 crashes (IRCTC, Netflix), memory far over targets |
| 1. Crashes and stability | 1.1 in review (#122: IRCTC and Netflix, one cause); memory cause found (JS objects never freed), step proposed |
| 2. Site blockers | not started |
| 3. Speed | not started |
| 4. Product polish | not started |
| 5. Packaging and release | not started |
