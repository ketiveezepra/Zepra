# Zepra test and demo report (2026-12-02)

Tested `main` at `87b4a76a` (after PR #107) on Ubuntu, GCC 15.2, CMake 4.2.3, Ninja, 20 cores. The browser ran
on a virtual X display (Xvfb, 1920x1080, Mesa) with a clean profile, driven with XTest and recorded with ffmpeg.

Demo video (1080p, 1:15, captioned, for the pitch): `/me/dev/search/zepra-demo/Zepra_pitch_demo.mp4`.
The raw take and the scripts used to drive, record and cut it are in the same folder
(`zstart.sh`, `xin.c`, `zgo.py`, `zrec.sh`, `edit.py`, `zepra_spec.json`).

## Build

A fresh checkout with the submodule builds cleanly with `./build.sh` (Debug, 1036 Ninja steps, 1 min 39 s with
10 jobs). The Release browser builds in 1 min 16 s. All 1035 tests pass (`ctest`, 15 s).

Fixed in this branch (`build.sh`, root `CMakeLists.txt`, `README.md`):

| Problem | Before | Now |
| :-- | :-- | :-- |
| Run from another folder (`../Zepra/build.sh`, CI, scripts) | `CMake Error: The source directory ... does not appear to contain CMakeLists.txt`; `build_ninja/` created in the wrong place | Always builds the checkout the script is in (`cmake -S . -B build_ninja`) |
| Clone without `--recursive` | `add_subdirectory given source "source/NXNet" which is not an existing directory` | `build.sh` runs `git submodule update --init --recursive`; plain CMake stops with a message that says what to run |
| `ctest` in the build folder | `No tests were found!!!` (`enable_testing()` was only called in `test/`) | `enable_testing()` at the top level; `ctest --test-dir build_ninja` runs all 1035 tests |
| Ninja missing | Ran `sudo apt-get install -y ninja-build` from the build script | Lists every missing tool and the install command, then stops |
| Options | `debug`, `release`, `clean` (clean only deletes) | Adds `rebuild`, `--test`, `--jobs N`, `--help`; rejects unknown arguments; re-creates a build folder made by another generator |
| README | No build instructions | "Building (Linux)" section |

Checked: `./build.sh rebuild --test` started from `/tmp` (clean build, then 1035/1035 tests pass), a checkout
with an empty `source/NXNet` (clear error), `--help`, and an unknown argument.

## What works

- Startup with a clean profile, What's New page, new-tab page, tabs (Ctrl+T, tab strip), back and forward.
- Real sites render well: Wikipedia articles (including the embedded video player), Hacker News (layout,
  wheel scrolling), Bing results.
- Address-bar search (Bing by default; ten engines in Settings).
- DevTools (F12): Inspector with live DOM tree, element highlight on hover, rules and computed styles; Console
  with error counts and a working JS prompt (`document.querySelectorAll('.titleline').length` returns 30 on HN);
  Network, Sources and Media tabs.
- Settings panel: search engine, home page, bookmarks bar, history, downloads, updates, site data.

## What is broken, most severe first

### 1. High: WebAssembly `f32.abs`, `f32.neg` and `f32.copysign` are compiled wrong (x86 baseline JIT)

`source/zepraScript/wasm/WasmBaselineOpcodes.cpp` lines 1419, 1431 and 1521-1522 call
`masm.and32(reg, 0x7FFFFFFF)` and `masm.xor32(reg, 0x80000000)`, but `and32`/`xor32` in
`WasmX86Assembler.h` take two register numbers (`uint8_t dst, uint8_t src`). The mask is truncated to a register
number (GCC: `-Woverflow ... changes value from '2147483647' to '255'`), so the emitted instruction ANDs/XORs
with some register instead of the sign mask. Suggested change: add `and32Imm(uint8_t dst, int32_t imm)` and
`xor32Imm` (opcode `81 /4` and `81 /6` with a 32-bit immediate), use them here, and add Wasm tests for
`f32.abs`, `f32.neg`, `f32.copysign` (and check the f64 versions next to them).

### 2. High: pages that give `<html>` a fixed height cannot scroll (Wikipedia)

On any Wikipedia article the wheel, Space, Page Down and the arrow keys do nothing. In the console:
`document.documentElement.scrollHeight` is 680 (the viewport), `document.body.scrollHeight` is 30480,
`overflow-y` is `visible` on both. Wikipedia's skin sets `html { height: 100% }`, and Zepra takes the page's
scroll range from the root box's own height instead of its scrollable overflow. Hacker News (no height on
`<html>`) scrolls fine. Suggested change: compute the viewport's scroll range from the root's scrollable
overflow area (the union of descendant boxes, including content that overflows a fixed-height `<html>` or
`<body>`), as CSS Overflow 3 describes, and return that from `documentElement.scrollHeight`.

### 3. High: GitHub repository pages are unusable

`https://github.com/torvalds/linux`: octicons render at hundreds of pixels, text overlaps, the file list never
appears. The log shows `TypeError: e.slice is not a function` in `codespaces-*.js`, `repositories-*.js`,
`code-menu-*.js` and `code-view-*.js`, so GitHub's React views never mount and the server HTML is left with
icons sized by CSS that expects JS. Suggested change: reproduce in `test/manualtest` with GitHub's webpack
chunk loader (`self.webpackChunk...push` and `Array.prototype.slice` on what it passes), find which object lacks
`slice` (likely an array-like or a typed array/String wrapper), then check SVG sizing when `width`/`height`
come only from CSS.

### 4. High: Wikipedia's scripts fail in the JS engine

65 console errors on one article, starting with `SyntaxError: 1:38: Expected ']' after array` inside
`indirectEval` while MediaWiki's ResourceLoader restores modules from `localStorage` (`store-eval`), then
`TypeError: Cannot read properties of undefined (reading 'match')` and `module already implemented` errors. The
page still renders because the HTML is server-side, but menus, the language picker and reference previews do
not work. Suggested change: capture the string passed to `indirectEval` (the debug script-override hooks can
dump it) and add it to the parser tests; column 38 of line 1 points at the array literal it chokes on.

### 5. Medium: every DOM change re-runs the whole layout

A Wikipedia article (8,400 boxes) logged 33 full layout passes while its scripts ran. In a Debug build each
pass takes 1.1-1.2 s on the main thread, and input is ignored while it runs; in Release it is 8-10 ms (196 ms for
the first). Suggested change: mark boxes dirty on mutation and lay out only dirty subtrees, and batch
mutations into one layout per frame. Until then, demo and test with `./build.sh release`.

### 6. Medium: search and site rendering gaps

- Bing: the header (logo and search box) is broken, a hidden "Accessibility Feedback" skip link is drawn,
  and result favicons are empty circles.
- Wikipedia: CSS-hidden checkboxes (the menu toggles) are drawn as empty squares next to the logo, the
  title and the tabs; the "Appearance" panel is empty.
- DuckDuckGo (`html.duckduckgo.com`) shows its bot challenge to Zepra on the first search, and the challenge's
  image grid is laid out as one column. Worth checking the User-Agent and other headers Zepra sends.

### 7. Medium: CI runs on GitHub-hosted runners, and the last PR's macOS build failed

`.github/workflows/ci.yml` and `nightly.yml` use `ubuntu-24.04`, `ubuntu-22.04`, `windows-latest` and a macOS
runner. On PR #107 Linux, ASan/UBSan and Windows passed and **macOS (arm64) failed at Build**; the log has
expired, so re-run it to see the error. If this organisation's hosted minutes get switched off like
`scalemindmedia`'s, these jobs will need a self-hosted runner.

### 8. Low: keyboard shortcuts and panels

- With the DevTools console input focused, browser shortcuts are swallowed: F12 does not close DevTools and
  Ctrl+T does not open a tab.
- Escape does not close the Settings panel.

### 9. Low: names, versions and text

- Startup banner and `--help` say "ZepraBrowser v1.0.0"; CMake, the What's New page and Settings say
  `0.1.0-beta`. Print `ZEPRA_VERSION_STRING`.
- Startup log and `--help` list `source/nxrender/` and `source/nxrender/nxgfx/`; the folder is
  `source/nxrender-cpp`.
- New-tab prompt reads "Let's give your dream life. What you create today?". Suggest
  "What do you want to create today?".

### 10. Low: build and repository hygiene

- 131 compiler warnings in a Debug build (56 unused-parameter, 14 pedantic, 13 missing-field-initializers,
  12 reorder, 10 sign-compare, 9 overflow). The 9 `-Woverflow` ones include item 1; the rest deserve the same look.
- Root `CMakeLists.txt` computes `PARALLEL_JOBS` and declares `JOB_POOLS link_pool=2` but uses neither
  (`CMAKE_JOB_POOL_LINK` is never set), so they do nothing.
- Build output is committed: `build-win/` (9 files with `C:/Users/...` paths), `CTestTestfile.cmake`,
  `ZepraConfigVersion.cmake`, `build_*.txt`, `err*.txt` at the top level.

## Not tested

Windows and macOS builds, downloads, media playback beyond the Wikipedia player rendering, extensions,
sign-in flows, running on NeolyxOS.
