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

## Road to release (2026-12-17)

Checked on `origin/main` at `393d107b` by reading the code, reports and PRs. No new sweep was run: the last one is
from 2026-12-14, before #145–#149.

### Where we are

| Area | State | Evidence |
| :-- | :-- | :-- |
| Crashes | None in the second sweep (25 sites); ASan sweep clean. Exit criterion 1 (3 runs, Release) not run yet | Progress table |
| Idle memory | Met: +0.6 % in an hour | 1.4h |
| Memory, 10 sites open / closed | 3.0 GB / 424–451 MB; targets 300 / about 260 | 1.4h, 1.4i |
| Rendering against Chrome | 45 of 91 cases at the second sweep; `baseline.txt` now lists 51 | `tools/render-compat` |
| JavaScript conformance | 23,066 of 46,832 test262 tests pass (49 %), 20 crash | `test262/baseline.json` |
| Bot checks | Google, Stack Overflow and DuckDuckGo still challenge Zepra, also with the new User-Agent | Progress table |
| APIs pages cannot use | `WebSocket`, `EventSource`, `indexedDB`, `crypto.subtle`, `BroadcastChannel`, service workers, `MediaSource`: no script binding found (some have unused C++ headers) | code search |
| Isolation | Pages run in the browser's own process; `source/sandbox` starts no process and applies no OS sandbox | code search |
| Polish, packaging | Not finished; Linux packages have one commit on `claude/linux-packages-e57f38` | Phases 4, 5 |

**Merged work that is not on `main`:** #144 was merged into `claude/uncaught-error-reporting` after that branch had
landed, so its 4 commits are missing. They merge into `main` without conflicts and add 1,068 passing test262 tests.

### Releases

One release cannot both ship soon and match Chrome. Each release makes one promise and keeps it.

| Release | Promise | Gate |
| :-- | :-- | :-- |
| **0.1.0-beta** | Read the web on Linux without crashes | The exit criteria, memory included |
| **0.2.0-beta** | Use web apps, also on Windows | Missing APIs above; pages in a sandboxed process; signed updates; 100 sites |
| **0.3.0-beta** | Use it as the daily browser | Password manager and import, screen readers, service workers, macOS |
| **1.0** | Stable | 4 weeks of beta use with no open crash or security bug; 200 sites; outside security review |

### The 0.1.0 exit criteria

1. **Memory (criterion 3) is unchanged and blocks the release** (owner, 2026-12-17). Testers run AI models on the same
   machine, so a browser that takes most of the RAM is not a stable beta. The collector (1.4j, 1.4k, 1.4o) and
   unloading (1.4l, 1.4m) all land in 0.1.0, as does the NXRender and ZepraScript memory work they need. Under memory
   pressure Zepra gives memory back first. The active BBC News tab alone is 1.3 GB, so the 300 MB target also needs
   that page to shrink: "Where the memory is", items 2 to 5.
2. **Bot checks (criterion 2), proposed, not yet confirmed by the owner.** A site that only refuses Zepra at its bot check is a listed known issue, not a
   blocker, once Zepra fails no standard API that the check uses. Fix the missing standards, then ask Cloudflare
   and Google to recognise the browser. Never copy Chrome's TLS fingerprint or solve challenges automatically.

### Order of work for 0.1.0

The first unfinished row comes first; rows with no open blocker may run in parallel chats, with one heavy build at a time.

| # | Work | Size | Done when | Blocked by |
| --: | :-- | :-- | :-- | :-- |
| R1 | Land #144's commits on `main` | XS | `tools/test262/run.sh --check` passes at 24,134 or more | none |
| R2 | Land the open chats: regex, Wasm sign bits, network speed, web security, Linux packages, font matching | S each | Each PR merged with its tests | none |
| R3 | 1.4j: remove pinning | M | Verify and ASan sweeps clean | none |
| R4 | Fresh Release sweep, `--runs 3`, with `--memory`; commit the report | S | Every site is marked usable, broken or bot check | R1, R2, R3 |
| R5 | 1.4l and 1.4m: unload background tabs, and drop images no page uses | M + M | No tab with unsaved input is ever unloaded; memory measured with each of the 10 sites active | none |
| R5a | 1.4k and 1.4o, then smaller objects, shared styles and lazy function compilation | M each | Exit criterion 3 | R3 |
| R6 | Fix what R4 finds. Already known: Flipkart, Gmail and Outlook sign-in pages, ChatGPT, X | S–M each | The site is usable in the sweep, with a reduced test | R4 |
| R7 | The 20 test262 tests that crash the engine | S–M | 0 crashes in `baseline.json` | R1 |
| R8 | Render-compat: grid, inline text and boxes (2.8a–2.8c) | M each | 70 of 91 cases match | none |
| R8a | JavaScript: 2.7b–2.7e | M each | 70 % of test262 passes, no site worse in the sweep | none |
| R8b | Dev tools: breakpoints (2.9a), then 2.9b and 2.9c | L, S, S | A script can be paused, stepped and inspected | none |
| R9 | Speed (3.1) | M | First content < 3 s, loaded < 10 s, median of 3 runs | R4 |
| R10 | Polish: 4.1, 4.2, 4.3. The beta guide says not to use Zepra for banking or other sensitive accounts, because pages are not isolated | S each | Checklist done on a Release build | 4.3: R6 |
| R11 | Packages: install, start, update and uninstall on a clean Ubuntu 24.04 | M | 5.1's check | R2 |
| R12 | Freeze: only crash, security and data-loss fixes. 20 testers use it for 7 days | S | No open crash, security or data-loss bug | R5–R11 |
| R13 | The owner pushes `v0.1.0-beta` | XS | Packages are on the prerelease page | R12 |

Memory (R3, R5, R5a) goes first. Keep the order "crash, security, data loss, unusable site, speed, looks" when two
things compete.

### Where Zepra can win

Chrome's lead is compatibility, so Zepra has to be good enough there and better elsewhere. Candidates, each to be
measured before it is advertised: less memory with many tabs (unloading), no tracking by the browser, its own
engine, and correct Indian-language text. No claim goes in release notes without a number from the sweep.

### Not yet specified

- 0.2.0: process split. Which parts leave the browser process first, and how drawing crosses over: needs a design.
- 0.2.0 and 0.3.0: steps and sizes are written when the release before them freezes.

## Beta exit criteria (proposed; the owner confirms them in the question round)

1. **No crash on the beta site list** (Phase 0) across 3 runs each, Release build.
2. **Every site on the list is usable.** It renders its main content and passes any bot check, which needs no more than an ordinary click.
3. **Memory** (changed by the owner 2026-12-16 and 2026-12-24, see the decision log):
   - 10 sites open: < 550 MB, measured with background tab unloading on (steps 1.4l and 1.4m).
   - After closing all tabs: within 100 MB of the same build freshly started with a new tab (157–159 MB today, so about 260 MB).
   - Idle new tab: to be set from the breakdown of the 157–159 MB baseline (step 1.4n; the owner approves the number).
   - Idle soak: < 5 % growth over 1 hour.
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

#### Step 1.4: JS memory is reclaimed: a tracing garbage collector (Size: XL, as the S/M steps below)
Cause (Phase 0, `docs/test-reports/2026-12-13-beta-sweep.md`): the browser's VMs have no GC heap; about 900
`new Object/Array/Function/String/Promise` sites in zepraScript and webCore make objects that are never freed, not
even when a tab closes. JS objects are 72–88 % of the live heap. Owner's choice (2026-12-13): a full GC in the
beta, and exit criterion 3 stays as written (its targets were changed on 2026-12-16).

Design (see the decision log):
- Non-moving mark-and-sweep. Only heap allocations register, through `operator new` on the GC cell base class, so
  no allocation site has to change. An object that lives by value (on the stack, as a member, in a static) is never
  registered or swept. One heap per thread: all tabs on the main thread share it, and a worker has its own.
- Cell kinds (all traced and swept):
  - `Object` and every subclass. That includes `Runtime::String` (about 300 `new String` sites), Array,
    Function, Promise, errors, Map/Set, Proxy, `IteratorState`, BigInt, Date, Temporal and Intl objects, and the
    webCore host objects (wrappers, events, Headers, Blob, streams).
  - `RuntimeUpvalue` cells (closures' captured variables).
  - Non-cell holders, traced as roots for as long as they live: `AsyncFunctionState` and generator frames
    (stack values, args), and `BytecodeChunk` constants (strings and functions of compiled scripts, freed with
    their script's context).
  - Zepra has no shapes or environment objects: properties are per-object maps, and closures hold upvalues.
    1.4a confirms that this list is complete by checking every `new` of a type that holds a `Value`.
- Trigger by allocation: collect when the bytes allocated since the last collection pass a threshold that scales
  with the live heap (start at 8 MB, then 1.5× the live size after each collection), so a big heap isn't marked
  every frame. The sweep report records each pause; the 99th percentile must stay under 50 ms on Wikipedia,
  Release build.
- Where collection runs:
  - At task boundaries, when no VM on the thread is running.
  - At safepoints inside a long task (1.4e2): loop back-edges and calls, only when every frame on the thread
    is an interpreter frame (no native frame holds JS values in C++ locals).
  - The C++ stack is never scanned.
- Sweep order: mark, then run all finalizers (destructors) of the dead cells, then free them all. A destructor
  never sees a freed cell (wrappers that own a detached node, canvases, media).
- Roots: the VMs (stacks, frames, upvalues, suspended generator and async frames, queued jobs, globals,
  intrinsics, registries) and every C++ place that keeps a JS value between tasks. Those places hold a
  `GCRoot<T>` handle or are traced members. About 550 fields and 109 capturing native lambdas hold JS values today.
- Expand, migrate, contract. Objects start pinned: never freed, and traced as roots. Each migration batch makes
  one category of objects collectable. `ZEPRA_GC_VERIFY=1` poisons swept objects instead of freeing them, and any
  later use aborts and names the object's kind. `ZEPRA_GC_STRESS=N` collects at every Nth task boundary.

Each step below is one PR, green on its own, with a test that frees objects and checks memory:

- **1.4a Tracing and dry run (M).** A registry fed by the cell base's `operator new`, and an iterative marker
  (a worklist, not recursion). `trace()` for every cell kind in the list above: properties, elements, accessors,
  internal slots, prototype, upvalues, bound functions, Map/Set, Promise, Proxy, generators. A dry run reports
  "would free N of M" by cell kind; nothing is freed. Test: unit graphs with known reachable and unreachable
  counts, including a by-value `Object` that is never registered.
- **1.4b Roots: VM and zepraScript (M, riskiest; first).** Root the VM stacks and frames, suspended generator and
  async frames, open and closed upvalues, the microtask queue (jobs carry traced values instead of opaque
  captures), native promise reactions, globals, intrinsics, and the symbol and module registries. Convert
  zepraScript's C++ holders to `GCRoot`. Test: the verify-mode collector run on the zepraScript test suite and a
  JS corpus (async/await, generators, closures, promises), with no use of a swept object.
- **1.4c Roots: DOM wrappers (M, riskiest; first).** A wrapper stays alive while JS holds it or its node is
  alive, so expandos survive. Covers the node↔wrapper cache, `dataset`, `style` and `classList` objects, and
  event listeners. Test: verify mode over `webcore_dom_bindings_tests`; a test that drops a wrapper, collects,
  and reads an expando on a fresh lookup; and one that drops a detached wrapper owning its node (finalizers run
  before anything is freed).
- **1.4d Roots: webCore callbacks (M).** Timers, rAF, idle callbacks, observers, fetch, XHR, WebSocket, workers'
  message ports, media and devtools hooks. Test: verify mode over the webcore tests, then the 25-site sweep under
  `ZEPRA_GC_VERIFY=1 ZEPRA_GC_STRESS=1` and under ASan, with no reports.
- **1.4e Collector on: bytecode objects (S–M).** Freeing turns on by default, at task boundaries, for cells
  made by bytecode: literals, closures, arguments, upvalue cells, and strings from concatenation and templates.
  Everything else stays pinned. The allocation trigger and the pause log come with it. Test: the zepra-repl probe
  makes 3M short-lived objects in 30 batches, one task each, and stays under 100 MB (3.7 GB today). Verify sweep
  is clean, and pause p99 is under 50 ms on Wikipedia.
- **1.4e1 Write barrier and minor collections (M).** Cause (1.4e, #132): every collection traces every pinned
  cell, so pauses grow with the heap: up to 1.5 s with 7M cells in the sweep's memory mode (Release). At 1M
  pinned cells a pause is about 77 ms: walking the cell list 15, marking 40, the weak step 10, unlinking 10.
  Removing pinning (1.4j) does not fix this, because then the same cells are live instead of pinned.
  - Young and old: a cell that survives a collection becomes old (its mark bit stays set), and pinned cells are
    always old. A minor collection marks from the roots, the remembered set and the young cells only, and frees
    dead young cells. A major collection (today's full one) runs when the old heap has grown by half since the
    last major, and clears the marks.
  - Write barrier: storing a cell into an old cell puts the holder in the remembered set (a flag bit per cell, so
    once). One inline `writeBarrier(holder, value)` on every path that writes a traced field: Object properties,
    elements, internal slots, prototype and accessors; upvalues; Map, Set and WeakMap; promise state and
    reactions; Proxy; bound functions; generator and async states; class fields; webCore host objects' traced
    members. The 76 `trace()` overrides (about 30 files) list the fields; every writer of each gets the barrier.
  - Separate lists for young, old and pinned cells, so a minor collection walks only the young list and the
    remembered set; the weak step visits only cells that hold weak entries.
  - Check mode checks the barrier: with `ZEPRA_GC_CHECK=1` every collection is followed by a full mark, and a
    collectable cell that only the full mark reached aborts the run and names its holder's kind (the missing
    barrier). Its own switch, because `ZEPRA_GC_VERIFY=1` is the poison mode, which never frees (#134).
  - `ZEPRA_GC_MINOR=0` makes every collection major, as in 1.4e.
  - Test: a young cell kept alive only through a store into an old object, a pinned object, an array element, a
    Map entry and an upvalue survives a minor collection; dropping one barrier fails verify mode (mutation
    check). Verify, stress-1 and ASan sweeps clean on the 25 sites. Pause p99 < 50 ms on Wikipedia (as now) and
    for minor collections in the memory mode with 10 sites open; major pauses are recorded, not gated
    (incremental marking is after the beta). The 1.4e probe stays under 100 MB.
- **1.4e2 Safepoints inside a task (S–M).** Collect at loop back-edges and calls when the trigger fires and only
  interpreter frames are on the thread; otherwise wait for the next safepoint or task boundary. Test: the same
  3M objects in a single script stay under 100 MB; verify and stress sweep clean.
  As built (#135): a safepoint is any instruction boundary of the outermost run of a script started at a task
  boundary or of a host callback run with `VM::callTask` (timers, animation frames, posted messages), checked
  every 4096 instructions; event listeners and jobs are not safepoints yet. Collections there defer their
  destructors to 1 ms slices. The same 3M objects in one script peak at 30 MB.
- **1.4f Migrate: builtins (S).** Results of Array, String (`new String` in builtins), JSON, RegExp, Map/Set,
  Object, Date, BigInt, Temporal and Intl builtins, and `IteratorState`. Test: a probe per family frees what it
  makes; verify sweep clean.
  As built (#136): also the runtime's string and BigInt results, `for-in` key lists, `.prototype` objects made
  for script functions, and the object `new` builds (collectable at once for a base constructor in bytecode;
  for a derived class once `super()` reaches one; for a builtin or host constructor only if it returned an
  object of its own, since a host constructor may keep `this` in C++). `typeof` returns one string per type
  name: it was 71% of the strings BBC made. Left pinned: functions, promises and generators (1.4g), weak
  holders (1.4j), typed arrays and buffers, Error and structured clone.
- **1.4g Migrate: promises, async and generators (S).** Promises, reactions, generator objects, and the
  frames of finished async functions. Test: an await-heavy probe frees its promises; verify sweep clean.
  As built (#141): promises the engine makes (`new Promise`, `then`, the statics, `await`), the resolving,
  capability, combinator-element and `finally` functions made for one promise, the combinators' state, the
  async function state (no longer deleted by hand: it drops what it held when the body ends) and generator
  objects with their `next()` results. Each running generator or async body and the cell it belongs to are
  roots while it runs, since at a safepoint an outer one may be held only by a C++ local. Promises webCore
  makes (fetch, workers, modules, custom elements) stay pinned until 1.4h.
- **1.4g1 Observer delivery at task boundaries (S).** `ScriptContext::deliverObservations()` runs every
  observer's callback (mutation, intersection, resize, performance) from `runAnimationFrames()` with plain
  `VM::call`, so a frame's callbacks are one stretch with no boundary or safepoint: about 1,200 calls and
  120–165 MB before the slowest 10-site minor (224–268 ms after 1.4f and 1.4g). Deliver each observer's
  records as a task of its own (`callTask`), with the callback, the record list and the observer rooted
  until it runs, since `callTask`'s boundary comes before the call. Test: observers that allocate in every
  frame see collections between their callbacks, and none sees a freed record; the 10-site run has no minor
  over 50 ms from that stretch.
  As built (#142): no per-observer tasks were needed. The deliverer is one script function that the
  frame called with a plain `VM::call`, which is no task boundary, so nothing could be collected across
  hundreds of frames; it is now called with `callTask`, like timer and animation-frame callbacks: a
  boundary before every frame's delivery and safepoints in the deliverer's own code. It is a global
  called with no arguments, so nothing else needs rooting.
- **1.4h Migrate: webCore objects (S–M).** Events, observer entries, fetch Request and Response, Headers,
  Blob, streams, DOM lists, strings made by bindings, and wrappers last. Test: the idle Wikipedia soak grows < 5 % in an hour.
  As built: DOM wrappers, events, observer records, DOM lists and rects, style, classList and dataset objects,
  fetch Headers, Request and Response, and the strings bindings return are collectable. Blob and the streams
  are script classes, so they already were. A dead wrapper is taken off its node in the weak step, before its
  destructor runs: a deferred destructor had left the node handing out the dying wrapper. A removed tree that
  script still holds keeps all its wrappers, in minors too: the DOM makes those edges with no write barrier. A
  `<script>` waiting for its load event is kept by its store entry until the event has run (ops #405). Still
  pinned until 1.4j: XMLHttpRequest and MutationObserver objects, DataTransfer, what structured clone makes,
  module records, and the promises that modules and custom elements make.
- **1.4i Tab close and navigation (S).** A closed context drops its roots, and the next collection frees its
  objects. Test: the sweep's memory mode, after closing all 10 tabs RSS is within 100 MB of a fresh start (the
  300 MB with 10 open is 1.4l's).
  As built: a compiled function owns its bytecode, so it goes with its last closure (before, a process-wide list
  kept every function body ever compiled and rooted its constants). Once a page's or worker's VM is gone, the
  event loop runs a Realm collection: it marks from the registered roots alone, as verify mode does, and frees
  pinned cells too; destructors run in slices, then `malloc_trim` hands empty pages back. Tests: a page closed
  with a timer, fetch, XHR, script load, worker and observers pending leaves no cell; navigating away frees the
  old page while the new one works on; a terminated worker's objects go. With 10 sites open and then closed the
  heap holds 2.9 MB of cells. The fonts only closed pages used are dropped too (a font keeps a texture per glyph,
  and its small blocks were spread over the heap, so 114 MB of nearly empty pages could not be given back), and
  so are expired media query entries. After closing, RSS is 424 and 451 MB (3,078 before; 612–708 without the
  font part). **That is still 165–190 MB over the target of about 260 MB**; see "Where the memory is" for what is
  left. A Realm collection costs 130–340 ms with many tabs open, once per close or navigation. Minor pauses did
  not get slower: in alternating runs on one evening the p99 was 55.0 and 60.1 ms with 1.4h, 53.9 and 57.1 with
  1.4i (1.4h measured 48.1 and 52.8 earlier; the live pages change from run to run). An ASan run also found a
  use-after-free older than the GC: an animation or scroll event queued for an element that was destroyed before
  it fired (GitHub). A destroyed element now leaves both queues.
- **1.4j Contract (S–M).** Remove pinning (every object collectable), make WeakMap, WeakRef and
  FinalizationRegistry weak, remove the unused `GCHeap` young-generation and `addRoot` paths, and add verify
  mode to ctest. Bring the per-cell overhead from 32 bytes (1.4a) down to 16 or less, for example a header in
  the `operator new` block instead of fields in each object, or mark bits in a side table; measure BBC News's
  peak again afterwards (1.4a: 3.47 GB on `main`, 3.57 GB with the registry, Debug). Test: exit criterion 3 in the sweep's memory and soak modes, Release build.
  As built: pinning, its tables and its two collection kinds (Full, Realm) are gone: a collection is minor or
  major, and a closed page needs only a major one. The old `GCHeap` and its controller, about 5,000 lines no page
  used, are removed. Mutation observers and matchMedia lists that do nothing are held weakly. `WeakRef` and
  `FinalizationRegistry` had two versions, and scripts got the one that never ran its callbacks: there is one now,
  it runs them, and a target stays alive until the job that read it ends. Verify and check mode run in ctest on the
  DOM and worker tests. 10 sites, Release, one run each, before and after: open 2,812 and 2,756 MB, closed 415 and
  407, minor p99 55.4 and 42.8 ms (goal 50), worst major 635 and 586 ms. **Not done here: the header, still 32
  bytes.** It is a tenth of what a cell costs (an empty object is 336 bytes, a string 408, a function 688), so
  the objects go first (step 1.4p) and the header goes with the blocks of 1.4o.
- **1.4k Make minor marking cost track live cells, not young cells (S–M).** Profiled in 1.4h (timers in
  `CellHeap::collect`, Release, 10 sites; they slow the minors down, so read the shares). The slowest minor:
  547k young cells, 94 % dead, 101 ms. Roots 10 %, remembered cells (3,856) 3 %, the pass over the young list
  28 %, and the remaining 59 % is the weak step and unlinking the dead, which the log's "mark" time includes.
  Dead cells are not traced, but every young cell is visited twice: once to find the pinned ones (380 of 473k
  cells in one 35 ms pass), once to unlink it. Two changes follow: a list of their own for young pinned cells,
  which 1.4j makes unnecessary, and unlinking in slices or by whole list instead of cell by cell in the pause.
  Test: the 10-site minor p99 < 50 ms, and a minor of 500k dead cells costs about as much as one of 50k.
  **Status (2026-12-18): the goal is met without this step.** 1.4j removed pinning and 1.4p made cells smaller:
  over seven 10-site runs on the 1.4q build, minor p99 was 27.6–30.7 ms (one run 46.6), largest 46.6 ms. Left
  for Phase 3: majors take 190–620 ms on a busy heap (incremental or concurrent marking).
  **Majors mark in steps (2026-12-24): the goal is met for all pauses.** Measured first, on the build before the
  change: the slowest majors of the 10-site run were 94–108 ms (820–890k old cells). Marking was 57–63 % of them,
  clearing the marks 17–20 %, the sweep 16–22 %, roots 2 %, the weak step 1–2 %.
  As built: a major marks old cells with an epoch number instead of a bit, so no pass clears marks. A major that
  is due marks old cells for 5 ms at a time, at boundaries and safepoints, and ends with a final step: roots again,
  young cells, weak step, sweep. While it marks, the write barrier marks and queues any old target not reached yet,
  minors go on, and a young cell a minor makes old is queued. The invariant is in `heap/heap.hpp` ("Marking in
  steps"), the steps in `heap/incremental.cpp`. A store into a cell by value or a page closing drops the marking,
  and the next major starts over. The idle collection marks in 4 ms slices, the one after a page closes in 8 ms
  slices (at 4 ms, closing tabs one after another kept restarting it, and 384–402 MB stayed after closing).
  `ZEPRA_GC_INCREMENTAL=0` keeps the one-pause major; `ZEPRA_GC_CHECK=1` checks the final step too.

  | 10 sites, Release | Before, runs 1 / 2 / 3 | After, runs 1 / 2 / 3 |
  | --- | --- | --- |
  | All pauses: p99 | 116.4 / 99.7 / 102.8 ms | 29.7 / 35.1 / 25.3 ms |
  | All pauses: largest | 116.4 / 99.7 / 102.8 ms | 39.5 / 69.9 / 34.4 ms |
  | Pauses over 50 ms | 17 / 20 / 14 | 0 / 1 / 0 |
  | Major p99 (after: the final step) | 116.4 / 99.7 / 102.8 ms | 39.5 / 69.9 / 34.4 ms |
  | Marking step p99 | none | 9.5 / 13.7 / 10.2 ms |
  | Minor p99 | 79.6 / 13.9 / 13.5 ms | 39.1 / 22.8 / 32.9 ms |
  | GC time, total | 2,381 / 2,258 / 2,002 ms | 2,015 / 1,924 / 1,851 ms |
  | UI thread CPU | 70.9 / 79.1 / 69.8 s | 76.9 / 74.3 / 73.7 s |
  | RSS, 10 open | 1,123 / 1,090 / 1,088 MB | 1,077 / 1,112 / 1,167 MB |
  | RSS, closed | 355 / 348 / 333 MB | 312 / 327 / 350 MB |

  GC time fell by 13 %. UI thread CPU is 2 % higher on average (75.0 and 73.3 s), less than the runs differ
  among themselves. What is left in the pauses: the sweep, 17–23 ms of the longest final steps because it visits
  every old cell, and destructors, which a collection at a task boundary runs in its pause (50 of the 69.9 ms).
  Next, if needed: sweep in slices, and defer the destructors at task boundaries as safepoints already do.
  **The text a string owns counts too (2026-12-25).** A string cell counted as its block only, so dropped large
  strings never brought a collection. The cell's size now includes its text (a rope's when it is flattened) and its
  UTF-16 copy; `ArrayBuffer` does the same with its data. Peak RSS of `zepra-repl`, before and after: 10,000 dropped
  strings of 180 KB 1,725 and 64 MB, a ring of 600 such strings (103 MB live) 3,445 and 238 MB. The 10-site run
  is unchanged within its noise (three runs each: peak 1,513–1,589 and 1,499–1,593 MB, UI thread CPU 91 and 90 s).
  Text made between two safepoints (4,096 instructions) or inside one builtin still waits for the next safepoint.
- **1.4l Background tabs: unload and reload (M).** A tab not used for a while gives up its page (script context,
  DOM, styles, layout, its images) and loads again when the user returns to it. Split from 1.4m because the whole
  is larger than M; 1.4l stays behind a setting that is off until 1.4m's rules are in.
  - Frees the page through 1.4i's close path (drop the context, Realm collection, `malloc_trim`): no second one.
  - The tab keeps its title, icon, URL, back and forward history and scroll position. On return it loads as a
    restored tab does (`pendingLoad`), then scrolls back once the page is tall enough.
  - Crash recovery (#124) still restores unloaded tabs: the session file lists them like any other.
  - Images: the texture cache is shared by all tabs and never evicts, so it needs to drop what no open page uses.
  - Test: unload and return restores all of the above; `kill -9` with unloaded tabs, then restore, brings back all
    of them; after unloading, no cell of the page is left (1.4i's test); ASan clean. The sweep's memory mode gets
    a stage with unloading on (with a short idle time, as it opens a tab every 15 s): 10 sites < 300 MB.
  As built (2026-12-18, together with 1.4m, so it is on by default, with a switch in Settings): the old `TabSuspender`
  never unloaded anything and read each tab through the wrong struct; it is gone. Images: each cached image knows which
  tabs' pages asked for it, and goes once none of them is open. Release, 10 sites, tabs unloaded after 20 s instead of
  10 minutes: 2,811 -> 1,144 MB with all 10 open (BBC News active), 414 -> 336 MB after closing. **The 300 and
  260 MB targets are not met.** What is left with 10 open is mostly the active page. ASan and UBSan: no reports.
- **1.4m Background tabs: what is never unloaded (M).** The active tab, and any tab that is playing media, has
  unsaved form input, has an active download or upload, or holds an open WebSocket, unless that state can be saved
  and restored. Pages have no `WebSocket` today; the rule goes in with the API. In the first version none of it is
  saved: such a tab simply stays loaded. Test: one tab of each kind stays loaded past the idle time and under
  memory pressure, and can be unloaded once the reason ends. Then the setting goes on by default.
  - **Risk to the 300 MB:** the active tab stays loaded, and in the sweep that is BBC News, 1.3 GB by itself after
    `malloc_trim`. Unloading the other nine cannot bring that run under 300 MB; BBC News must shrink too (heap
    holes, objects: see "Where the memory is"). Report the number with each of the 10 sites active, not only the last.
  - **Open question for the owner, idle time:** recommended 10 minutes since the tab was last active. Shorter costs
    reloads for people who switch between a few tabs; longer leaves the memory in use for most of a session.
  - **Open question for the owner, memory pressure:** recommended yes: when the system has less than 15 % of its
    memory available, unload the least recently used tab, one at a time, if it has been idle for at least 1 minute.
  - As built: kept loaded are the active tab, a loading tab, playing media, text or a choice the user entered that is
    still there, a page that handles typed keys itself, and the answer to a form POST. 10 minutes idle, or 1 minute when
    less than 15 % of memory is available (one tab every 5 s); the owner can still change these numbers. Downloads do
    not depend on their tab. Not covered yet: an upload a page's script is still sending, and `beforeunload`, which
    Zepra does not fire.
- **1.4n New-tab baseline (S).** Break down the 157–159 MB of a fresh start by the method of "Where the memory is",
  without the profiler's own share and on a real GPU driver as well as software GL, then propose the idle target.
  The owner approves the number. Known so far: about 100 MB mapped libraries and fonts, 50 GL, 8 the VM's stack.
  - **VM stacks as built (2026-12-24, in review).** The 8 MB here, and the 40 MB with 10 sites open, were address
    space, not memory: the profiler counts the bytes malloc is asked for, and the 4 MB a VM reserved for its operand
    stack was never written. What a VM did cost was 122 KB, 113 of it the frame array its constructor filled. Both
    stacks are now reserved once (`memory/reserved_memory.hpp`, `reserved_stack.hpp`): pages come with use, and go
    back when a deep call chain ends. The stack does not move, since open upvalues point into it. Same limit.

    | Resident per VM (50 VMs, KB) | Before | After |
    |:--|--:|--:|
    | Created | 122 | 2 |
    | After a small script | 126 | 15 |
    | After a recursion 60,000 deep | 2,054 | 131 |

    - **The browser's memory does not change measurably.** Three runs each with `--unload 20` (MB), before against
      after: new tab 144, 145, 145 against 145, 145, 145; 10 sites open 568, 551, 551 against 565, 551, 552; closed
      318, 323, 317 against 337, 319, 305. Script time on the 117 scripts all six runs share, best of three for
      each: 1,257 against 1,252 ms.
    - So a smaller VM stack does nothing for the 300 MB target. Check large single blocks in a memprof report
      against `Rss` in `/proc/PID/smaps` before planning a step on them.
- **1.4o Pack small heap blocks together (M).** Today cells and their small native blocks come from the general
  heap, so a few live ones keep whole 4 KB pages that `malloc_trim` cannot return. Runs after 1.4k and before 1.4l:
  1.4j changes the cell header, and so the sizes, and 1.4m's 300 MB needs BBC News smaller.
  - First, find what makes the holes: which sizes and which owners hold the nearly empty pages, on BBC News with the
    page open and on the new tab after closing 10 sites. If most are not cells or what cells own, say so and change
    the plan before building.
  - Then give cells blocks of their own, one size class per block, still non-moving. An empty block goes back to the
    system; new cells fill the fullest blocks first. Small buffers that cells own follow if the measurement says so.
  - ASan must still see each cell: poison free slots, or use the general heap in ASan builds.
  - Test: free 90 % of a mixed set of cells at random, allocate again, and the number of blocks stays near what the
    live cells need; freeing all of them returns every block. ASan and check-mode sweeps clean.
  - Measure, before and after: holes with 10 sites open (1.0 GB today), RSS after closing (424 and 451 MB today,
    target about 260), minor p99 and allocation speed, neither worse than before. Expected after closing: up to
    about 80 MB less, which does not reach the target by itself.
  - **What makes the holes (2026-12-18, 1.4q build).** Measured with memprof's page mode (#158: every live block's
    start marked, every resident heap page scored by how full it is). With BBC News open (the run hit its
    intermittent spike): 793 MB of resident pages hold no live block at all, 279 MB are under 25 % full (22 MB of
    data on them), 880 MB are 25–100 % full. Before BBC News (9 sites) only 89 MB are free pages and almost none
    are sparse. After closing all 10: 36 MB free pages, 86 MB under 25 % full (3.8 MB of data).
    - The free pages are glibc's: `free()` returns memory only from the top of the heap, and the rest waits for
      `malloc_trim`, which only closing a page called. BBC News builds a large live set inside a task (strings
      from `split`, closures, errors with stack traces), then drops it: in use goes from 1.19 GB to 0.36 GB in
      20 s and the freed pages stay resident.
    - The sparse pages with BBC News open are held mostly by strings (`String::concatenate`, 146 of 250 MB
      attributed) and property tables (31). After closing: OpenSSL (21 MB), closures, the selector cache, fonts.
    - So the plan changes: **1.4o-a** gives free pages back during the session (S); **1.4o-b** is the blocks of
      their own above, aimed at the 279 MB with BBC News open and the 86 MB after closing.
  - **1.4o-a as built.** Two parts. The browser trims the heap (`malloc_trim`) once collections have freed
    64 MB of cells since the last trim, at most every 5 s, after their destructors ran. The count is the
    collector's (`CellHeap::sweptBytes()`), not live bytes seen at frames: BBC News builds and drops half a
    gigabyte inside one task. And a page that drops a large live set and goes quiet allocates nothing, so no
    trigger ever freed it: after 2 s with no input and under 1 MB of cells allocated, the browser calls
    `CellHeap::collectWhenIdle()`, a major collection when a quarter of the major trigger was allocated since the
    last one (its destructors in slices over the next frames). `ZEPRA_HEAP_TRIM=0` turns both off.
    Checks: ctest 1,138 of 1,138 (a new test: an idle heap frees a live set a script dropped); the 25 sites in
    GC check mode. A trim takes 0–21 ms on the 10 sites (20–21 a run) and 45–53 ms after a 1 GB drop.
    A page that builds about 1 GB live and drops it: 1,219 MB while it stays open before, **152 MB** after.
    10 sites, four runs: open 1,058–1,095 MB, closed 313–327, minor p99 27.6–30.7 ms, as before (1.4q: 1,099–1,132
    and 288–348). None of these runs hit the BBC News spike, so the spike itself is shown only by the page above.
  - **1.4o-b as built (2026-12-23, #171).** `heap/cell_blocks.*`: a cell of up to 512 bytes comes from a
    64 KB block of its size class (16-byte steps), inside one reserved address range, so a pointer check tells a
    block cell from a general-heap one. New cells go to the fullest block of their class; an empty block gives its
    pages back (16 are kept for reuse, and the heap trim returns those too). One lock for the process, since a cell
    may be freed on another thread. Off in ASan builds and outside Linux; `ZEPRA_CELL_BLOCKS=0` turns it off. The
    cell header is still 32 bytes, and small buffers that cells own are still in the general heap.
    - **Measured first, on `bc033c4f`:** with 10 sites open the heap is live data, not holes. Of about 820 MB,
      688 MB is on pages 75–100 % full, 24 MB on pages under 25 % full, 130 MB free pages the trim returns.
      Live by owner (MB): cells 108, selectors, style and custom properties about 165, strings 56, GL and video
      drivers about 83, bytecode about 60, elements and property tables 78, VM stacks 40.
    - **Result, Release, 10 sites (MB), blocks on against off.** With unloading at 20 s (`--unload 20`), three
      runs each: open 271, 512, 513 against 526, 523, 499; after closing 225, 240, 252 against 268, 285, 252.
      The 271 is a run where Reddit and BBC News served less, not a saving. Without unloading, one run each: open
      1,048 against 1,066, closed 312 against 337. So: **about 25 MB less after closing, which meets the target of
      about 260; nothing with pages open.** BBC News' intermittent spike (peak 2.4–2.9 GB) came with blocks on and
      off. Pauses did not change (p99 111–148 ms in these runs, all majors).
    - Checks: ctest 1,178 of 1,178, 6 new tests in `cell_blocks_tests.cpp`. Not run: the 25-site check-mode sweep
      and the ASan sweep (ASan builds do not use the blocks).
    - **What the 300 MB still needs:** with nine tabs unloaded, the active BBC News page is about 370 MB over a
      new tab, all of it live. Next, largest first: style (one parse per selector, shared computed style), the
      page's cells and strings, bytecode flushing. (Not the VM stack: see 1.4n.)
  - **HTTP cache copies go when pages close (2026-12-24, not merged yet).** Release 1's HTTP cache (#172) kept up to
    64 MB of answers in memory, and nothing emptied it: memprof found 45 MB of them after closing 10 tabs. Now the
    tidy-up after a closed or unloaded page drops the copies the disk also has (`Store::releaseMemoryCopies`);
    private answers and any not yet on disk stay. 2.8 MB is left. Also: a cache file cut short by a full disk is no
    longer taken as written.
    - **Result, Release, 10 sites, `--unload 20`, seven runs each (MB).** After closing: 279, 284, 280, 254, 273,
      261, 222 (median 274) against 279, 283, 333, 320, 319, 343, 315 (median 319). 10 open: median 507 against 548.
      Lower in 5 of 7 pairs for both. Runs of one build differ by up to 60 MB after closing and 125 MB with 10 open.
- **1.4p Small objects (M), before 1.4k.** Every object carries four hash maps and two vectors, and stores each
  property's name up to three times. A string is a whole object around its text. Keep one compact table of
  properties per object, made on first use, with names shared by the whole engine; keep rare state (accessors,
  internal slots) out of line. Test: an empty object, a string and a function are each under a third of today's
  size; property order, descriptors and inline caches behave as before (test262 does not drop); BBC News open and
  10 sites open are measured before and after.
  As built: `PropertyTable` (`runtime/objects/property_table.*`), 16 bytes a property in one block, names shared by
  all threads; a hash index only above 8 places. The closures of one function share its code. A rope's halves use the
  place of its text. Bytes, before and after: object 336 and 88, array 376 and 96, string 408 and 128, function 688
  and 144. 300,000 objects of four properties: 698 and 159 MB. The slot numbers and shape ids no inline cache read
  are gone, and so are five files of the old collector that needed them. 10 sites, Release, one run each, without
  unloading, 1.4j and 1.4p: open 2,756 and **1,236 MB**, BBC News' share 1,434 and 231, closed 407 and 360, minor p99
  42.8 and 29.6 ms, worst major 586 and 205 ms. Scripts are as fast or faster: object literals, dictionaries and
  JSON.parse take about half the time.
  - **Left over:** `source/zepraScript/heap/` still has about 170 files (over 50,000 lines) of collectors no page
    uses; only `handle.hpp` is included from outside. Removing them is the owner's call.
- **1.4q Compile functions on their first call (M), after 1.4p.** Source and bytecode were 192 MB with 10 sites
  open, most of it bodies of functions no page ever calls. Keep a function's body only once it is called; report
  early errors when the script loads, as before. Test: test262 does not drop; a check mode compares each body
  compiled on first call with the one the script's compile made; 10 sites and BBC News are measured before and after.
  As built: each plain function, arrow and object-literal method of at least 128 bytes of source is still compiled
  once with its script, for its early errors and to settle what it captures, and then its body is dropped and a small
  record kept (`Bytecode::LazyFunction`). Its first call parses it again from the script's one shared copy of the
  source and compiles it with the same captures in the same order. Functions inside it that were deferred too are
  jumped over, not parsed again, and their closures are made from their records (V8's skippable functions), so a
  function's text is parsed twice in all however deep it is nested. Classes and modules compile as before, and so
  do functions in parentheses or called where they are written (bundle wrappers, IIFEs). A body compiled on the
  first call of an old closure keeps its new constants through the next minor collection (`CellHeap::keepUntilOld`).
  `ZEPRA_LAZY=0` compiles everything with its script; `ZEPRA_LAZY_VERIFY=1` stores each dry run's code, lines and
  constants and stops at the first call whose compiled body differs.
  Checks: ctest 1,137 of 1,137 (9 new tests in `lazy_compile_tests.cpp`); test262 23,094 with lazy compilation on
  and off; in check mode 0 differences over all of test262 and the 25 sites, with only the 20 crashes that are
  there without it. The two sites with uncaught errors in the check sweep (Hindustan Times 5, Netflix 1) have the
  same errors with it off.
  10 sites, Release, without unloading, two runs each, on and off (MB): 9 open (BBC News not yet) 924 and 908
  against 980 and 963; 10 open 1,132 and 1,099 against 1,168 (the other run off hit BBC News' intermittent spike,
  2,176). The 10-open number moves by up to 60 MB between runs of one build. Script time over the 10 sites is the
  same (2,843 against 2,778 and 2,839 ms; one run on took 3,494). Deferring small functions too saved about 90 MB
  with 10 open but cost about 8 % script time, so they compile with their script. A 3.6 MB bundle all of whose
  functions run is 10 MB smaller after its compile but takes 56–76 ms more to run, the price when everything runs.
  - **Left over:** each function is still compiled once with its script, so loading is no faster; skipping that
    needs the parser to report early errors and captures by itself (V8's preparser). BBC News sometimes leaves
    about 1 GB free inside malloc, with this on or off (ops #493).
  - **Bytecode flushing (2026-12-24).** Measured first: bodies not called during the last 4 major collections, MB
    (code, line tables, constant arrays and debug names, without the strings the constants point at):

    | | Compiled on a call | With their script, 128 bytes of source or more | With their script, smaller | All cold |
    |:--|--:|--:|--:|--:|
    | BBC News alone | 7.5 | 3.1 | 11.4 | 22 |
    | 10 sites open | 8.2 | 30.3 | 30.2 | 69 |
    | 10 sites, `--unload 20` (BBC News active) | 6.3 | 2.9 | 10.6 | 20 |

    As built: a call resets its body's age and each finished major collection raises it. A body idle for 4 of them
    is dropped and its next call compiles it again from its `LazyFunction` record, which is now kept. Every frame
    that may run it (a call on the stack, a suspended generator or async body) resets the age when the collector
    traces it, so such a body never goes. Functions in parentheses or called where they are written keep a record
    too and are flushed once idle. No inline cache is keyed on a body (`inline_cache.hpp` has no user).
    `ZEPRA_BYTECODE_FLUSH=0` turns it off, `ZEPRA_BYTECODE_FLUSH_AGE=N` sets the age (at least 2), and
    `ZEPRA_BYTECODE_FLUSH_LOG=1` prints the bodies by age after each major. `ZEPRA_LAZY_VERIFY=1` compares
    recompiled bodies too.
    Result, Release, the same build with flushing off and on, MB, every run:

    | | Off | On |
    |:--|:--|:--|
    | 10 open, RSS | 1,116 1,094 1,095 1,095 1,116 1,054 | 1,065 1,085 1,076 1,023 1,084 1,091 |
    | 10 open, malloc in use | 686 690 681 | 671 672 682 |
    | `--unload 20`, RSS | 559 546 553 | 558 546 475 (¹) |
    | `--unload 20`, malloc in use, BBC News just opened | 386 378 388 | 378 365 370 |
    | Script CPU over the 10 sites, ms | 22,540 22,733 24,693 | 22,736 22,245 26,510 |

    ¹ That run was already 75 MB lower at the seventh tab, with the same malloc in use: not flushing.
    About 8,700 bodies (12 MB) are flushed in a run and about 450 of them compiled again, in 32 ms. **It saves about
    11–13 MB of live memory, and the exit check (10 sites, background tabs unloaded) does not move measurably.**
    Script time is the same within its noise. These runs are from before #174 and #176 were merged in; one pair
    after them (`--unload 20`) shows no saving: RSS 569 off and 580 on, malloc in use 381 and 383.
    Checks, after that merge: ctest 1,234 of 1,234, also in GC check mode (15 new tests in
    `bytecode_flush_tests.cpp`); test262 25,231, as the baseline; 10 sites with `ZEPRA_LAZY_VERIFY=1`,
    `ZEPRA_GC_CHECK=1` and an age of 2: 695 bodies compiled again, no difference.
    - **Left over:** most cold code has no record to go back to: small functions (10–30 MB; a record is about as
      large as the body) and, with all tabs loaded, larger ones in classes and modules (up to 30 MB), which cannot be
      compiled apart from their class or module. Unloading background tabs removes most of the latter already.
    needs the parser to report early errors and captures by itself (V8's preparser). Bodies are never dropped
    again once compiled (bytecode flushing). BBC News sometimes leaves about 1 GB free inside malloc, with this on
    or off (ops #493).
- **1.4r Shared styles (M).** Style (selectors, declarations, computed styles, custom properties) was 210 MB of the live
  data with 10 sites loaded: Reddit about 72, GitHub 55, YouTube 34, the two Wikipedias 33, BBC News 12.
  - **As built (2026-12-24, in review).** Elements (and pseudo-elements) with the same matched rules and the same
    inherited style hold one computed style object, unless they have a `style` attribute, presentational hints or
    animations of their own. ::before/::after that generate no box share one style per element style. Rules with
    the same selector text share one parsed selector, across sheets, shadow trees and tabs. Elements that declare the
    same custom properties over the same inherited map share the resulting map. A declaration is a name shared by all
    declarations of that property plus its value, in one array, instead of a hash map and a second list of names.
  - **Live style bytes by owner** (memprof, sampled; one run before, one after; MB), with 10 sites loaded:

    | Owner | Before | After |
    | :-- | --: | --: |
    | Selectors parsed (`parseSelectorList`, `ComplexParser`) | 54 | 25 |
    | `getPseudoElementStyle` | 35 | 8 |
    | `resolveCustomProperties` | 28 | 14 |
    | `getComputedStyle` (now `styleOf`) | 26 | 13 |
    | `CSSStyleDeclaration::setProperty` | 25 | 16 |
    | `buildIndex`, `indexSelector` | 19 | 13 |
    | Rules (`newStyleRule`, `CSSStyleRule`) | 15 | 10 |
    | All style owners | 210 | 112 |

    BBC News alone: 12.3 before, 4.7 after.
  - **RSS, Release, three alternating runs each (MB), before against after:**

    | Run | Before | After |
    | :-- | :-- | :-- |
    | 10 sites open, all loaded | 1,077, 1,090, 1,097 | 964, 956, 948 |
    | then all closed | 348, 343, 336 | 346, 351, 338 |
    | 10 sites open, `--unload 20` | 554, 544, 553 | 527, 546, 544 |
    | then all closed | 310, 317, 296 | 317, 328, 323 |
    | BBC News alone, open | 410, 419, 429 | 413, 418, 426 |
    | then closed | 235, 234, 232 | 214, 244, 233 |
    | New tab | 141–143 | 144–145 |

    So: **about 130 MB less with 10 loaded sites; no measurable change with background tabs unloaded** (11 MB
    less on average, inside the spread) or on BBC News alone, which has little style to share. A new tab is 2 MB
    larger; closing after `--unload 20` averaged 15 MB more, cause not found. BBC News' spike (peak 2.2–2.5 GB)
    came once before and twice after.
  - Checks: `tools/render-compat` 51 of 91, as in the baseline; `ZEPRA_STYLE_VERIFY=1` (each targeted restyle against a
    full one) found no stale style on GitHub, Reddit, YouTube and BBC News; tests in `style_sharing_tests.cpp`.
    Not run: the 25-site sweep and an ASan build. The numbers are from before the VM stacks and stepped major
    collections were merged in.
  - Left with 10 loaded sites, largest first: selectors 25 MB, declaration values 16, custom-property maps 14.
    **The 300 MB does not come from style**: with nine tabs unloaded the open page is BBC News.
- **1.4s Frames without scripts, and tabs that never unloaded (M).** The release check of 30 December had 10 sites at
  945 and 1,000 MB, after iframes began to load. Written and tested on Linux on 31 December.
  - A frame whose document has no script, `on…` attribute, media or frame of its own gets a script context only when a
    script reaches for its window or the user turns to it. On BBC News about 40 frames were such pages, on Stack
    Overflow about 55. 40 of them on a test page: 163 and 165 MB, with a handler in each 305 and 307 (3.5 MB a frame).
  - A tab whose page a site's check of the browser fetched with a form (Stack Overflow, Cloudflare) counted as the
    answer to the user's form and was never unloaded. It may go when the form went back to the page's own address and
    the user did nothing since asking for that address. After a click on the way there it stays, as a payment's page
    must; so a site reached by a link that runs such a check stays loaded too. The log says why a tab is kept.
  - Pictures that arrive after their page is gone, and the 48 MB of SVG and gradient textures, go when pages close.
  - **Result, Release, 10 sites, `--unload 20` (MB).** One run before, two after: open 1,242, then 909 and 902; after
    closing 431, then 349 and 352. **Neither target is met** (550, about 260). A third run after gave 860 and does not
    count: Stack Overflow stayed at its check.
  - Checks: 1,639 of 1,639 tests, with new cases in `frames_test.py` and the new `tab_unload_test.py`. Not run: an ASan
    build, macOS, Windows, the 25-site sweep.
  - Left: BBC News as the open page, and what it leaves behind when closed: step 1.4t.
- **1.4t Zepra's own scripts compiled once (M).** Each page and frame parsed and compiled the 20 scripts Zepra runs before
  the page's own, 42 times on BBC News, and kept 34 MB of the same code. Written and tested on Linux on 31 December.
  - The first page of a thread compiles them; the others run the same bytecode, which makes functions of their own.
    `ZEPRA_SHARE_OWN_SCRIPTS=0` turns it off. Workers still compile theirs.
  - Finished functions no longer carry the compiler's three constant tables (128 bytes each); the collector's list of dead
    cells (12 MB after a large collection) and the index of a closed page's boxes go when the heap is trimmed.
  - **Result, Release, old and new at the same time on the live sites (MB).** BBC News alone, two runs each: open 639 and
    619, then 591 and 579; after closing 340 and 319, then 306 and 307. 10 sites, `--unload 20`, four runs each: open 818,
    757, 853 and 842 (average 818), then 746, 777, 754 and 717 (749); after closing 387, 390, 393 and 424 (399), then 375,
    388, 379 and 365 (377). Stack Overflow stayed at its check in two of the old runs and three of the new, which lowers
    those totals; the runs where it loaded were 853 and 842, then 777. UI thread CPU 98-102 s, then 92-104.
    **The 550 MB and 260 MB are still not met.**
  - Checks: the full test suite on Linux; two reviews of the change for leaks between pages and for lifetimes found nothing.
    Not run: an ASan build, macOS, Windows, test262, the 25-site sweep.
  - Left with BBC News open (sampled): 57 MB in tables of plain objects keyed by large numbers, which are stored as arrays
    up to the highest one (about 25 MB to gain; it changes how every object stores numbers, so not just before a
    release); 23 MB of records of native functions (7-12); 30 MB of property tables (3.5 in their index); interfaces for
    WebGL and canvas made in every frame (8). After closing: about 80 MB of nearly empty heap pages, held by a few small
    blocks each (saved TLS sessions with their certificates, the new tab page's functions).

- Verification command: `ctest --test-dir build_ninja -j 12 -E NxHttpTests`; `tools/beta-sweep/run.sh --memory` and `--soak 60`; the verify-mode sweep
- Files likely touched: `source/zepraScript/runtime/objects/`, `runtime/execution/vm.*`, `heap/`, `builtins/`,
  `source/webCore/scripting/`
- Blocked by: 1.2 for the ASan baseline. Step C from the proposal (idle observer delivery allocating every frame)
  is folded into 1.4h if the soak still misses.

#### Where the memory is (2026-12-16, 1.4h build, before 1.4i)

MB, Release, 1440×900 under Xvfb with software GL. Native memory is from a sampling malloc profiler (one sample
per 64 KB, live bytes by call stack), cells from a census against the registered roots. The profiler itself adds
about 34 MB to every column. "Closed" is 30 s after closing every tab.

| | New tab | BBC open | BBC closed | 10 sites open | 10 closed |
|:--|--:|--:|--:|--:|--:|
| **RSS** | 193 | 1,853 | 1,320 | 3,265 | 2,772 |
| RSS after `malloc_trim` | 191 | 1,311 | 1,260 | 2,661 | 2,493 |
| Free inside malloc's heap (¹) | 9 | 1,007 | 1,067 | 1,056 | 1,465 |
| GC cells | 4 | 157 | 158 | 563 | 565 |
| Native memory owned by cells (property maps, elements, stack traces) | 1 | 228 | 225 | 445 | 438 |
| Stylesheets and computed style | 0 | 13 | 0 | 252 | 1 |
| Source, AST, bytecode | 1 | 33 | 29 | 192 | 176 |
| Mapped files (libraries, fonts) | 103 | 108 | 108 | 127 | 168 |
| Textures and GL, decoded images included (²) | 52 | 60 | 60 | 75 | 136 |
| Collector tables | 0 | 48 | 48 | 48 | 48 |
| VM stacks | 8 | 12 | 8 | 48 | 8 |
| DOM tree | 0 | 4 | 0 | 45 | 0 |
| Layout boxes | 0 | 3 | 0 | 28 | 1 |
| HTTP, TLS, network log (³) | 1 | 6 | 2 | 26 | 5 |
| Font data | 0 | 14 | 6 | 16 | 23 |

¹ Partly not resident, so the closed columns add up to more than RSS. ² Images are uploaded and their pixels
freed; the texture cache is shared by all tabs and never evicts. ³ No separate in-memory HTTP cache showed up.

The cells (MB, usable block sizes):

| | BBC open | 10 open | 10 closed |
|:--|--:|--:|--:|
| Collectable, live | 74 | 244 | 1 |
| Collectable, dead | 24 | 50 | 293 |
| Pinned, live | 47 | 251 | 238 |
| Pinned, dead | 17 | 37 | 53 |

With 10 open, functions are 233 MB, strings 213, plain objects 75, arrays 19 and errors 14. The 238 MB "pinned,
live" after closing were compiled constants, rooted by the bytecode list 1.4i removed.

**Can 10 sites, all loaded, fit in 300 MB with 1.4i–1.4k? No.** With no holes in the heap at all, they would still use about
1.7 GB of heap plus the mapped files. What 1.4i–1.4k can still take from that is the dead cells (87 MB), what
those own, the collector's tables (48 MB) and 16 bytes a cell (about 22 MB): well over 1 GB stays, all of it in
use. An empty new tab alone is 159 MB, so 300 MB leaves 14 MB a site. The other work it needs, largest first:
1. **Unload background tabs**: now steps 1.4l and 1.4m. Nothing else comes near the target, since all 10 pages
   are fully live today. The active page still counts in full.
2. **Heap holes, 1.0 GB:** BBC News alone leaves them. Find what churns there; keep cells in size-class blocks of
   their own, so short-lived garbage does not scatter between live blocks.
3. **Objects, about 1 GB of cells and what they own:** shared shapes instead of a property map per object,
   which is most of the native memory (`Object::set` alone 297 MB), and smaller functions.
4. **Style, 252 MB:** share computed style between elements that match the same rules; one parse per selector.
5. **Source and bytecode, 192 MB:** compile functions on first call, free the AST and the source copies.

**After closing:** a browser that never opened a page is at 157–159 MB, so the old target of < 100 MB was out of
reach, and the target is now within 100 MB of that, about 260 MB. Of the baseline, about 100 MB is mapped libraries and 50 GL, both measured with software rendering; a real GPU driver is not measured.
After 1.4i, 424 and 451 MB are left. Where the part above a fresh start is (profiled run, the profiler's own
tables taken out; 166 MB at the start, 422 after closing):

| MB | Fresh start | 10 closed | More | What it is |
|:--|--:|--:|--:|:--|
| Heap, in use | 43 | ~100 | ~60 | Image textures 25 (the cache never evicts), the GL driver's text buffers about 30, the rest small |
| Heap, holes | ~0 | ~105 | ~105 | Nearly empty pages, held by one or two small blocks each |
| Other anonymous memory | 15 | 88 | 73 | Other threads' heaps and driver mappings, not split further |
| Mapped files | 108 | 127 | 19 | Libraries first used by a page (video, SVG) |

The holes are mostly the new tab's own objects: it has as many as on a fresh start, but they were put wherever the
ten pages had left room, about 80 MB of pages for 13 MB of data. What would close the gap of 165–190 MB:
1. **Cells and small blocks in blocks of their own** (item 2 above): up to about 80 MB here, and the 1 GB of holes
   that BBC News leaves with 10 sites open. Now step 1.4o.
2. **Drop image textures no open page uses** (in 1.4l): 25 MB.
3. **A glyph atlas** instead of one texture per glyph: fewer driver blocks; not measured.
4. Find out what the 73 MB of other anonymous memory is: 1.4n's breakdown can cover it.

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

#### Step 2.6: Pages in general: the rendering engine against Chrome (Size: L, as the S/M steps below)
The owner's focus (2026-12-14): Zepra loads any kind of page, not only the beta list. The yardstick is
`tools/render-compat` (README there): 90 small cases, each laid out and painted by Zepra and Chrome and
compared box by box and pixel by pixel. 27 matched at the start.
- 2.6a Boxes and sizing: flexbox to the spec, containing blocks for positioned boxes, `min-content`/`max-content`/`fit-content`, `aspect-ratio`, `display: contents`, one style path for every element. 40 of 90.
- 2.6b The CSS language: a real selector engine (escapes, validity, backtracking combinators, `:has()`, `:is()`/`:not()` lists, `:nth-child(of S)`, form states), nesting, `@supports` evaluated, `@scope`, invalid declarations dropped at parse time, `inherit`/`initial`/`unset` for every property. 45 of 90.
- 2.6c Text in any script: HarfBuzz shaping for Indic, Arabic, Hebrew, Thai and the other complex scripts; system fallback fonts found through fontconfig on Linux, the system's script fonts listed on Windows and macOS.
- 2.6c′ Images: animated WebP (news sites serve `.gif` thumbnails as animated WebP). Found on the way: NXRender defined `DecodedImage`, `ImageFormat` and `ImageDecoder` twice with different layouts (fixed); 11 more such same-name class pairs remain in nxrender (`ContainerQueryEvaluator`, `FilterPipeline`, `ProgressBar`, `Web::ScrollState`, `ScrollTimeline`, `Web::Selection`, `Web::SelectionRange`, `Web::TextDecoration`, `Tooltip`, `Web::TransitionManager`, `ViewTimeline`), each a crash waiting for the first code that copies one.
- 2.6d Inline and float flow: line boxes, floats with text around them, margin collapsing, multi-column, `vertical-align`.
- 2.6e Paint: per-corner radii and border sides, group opacity, `clip-path`, `filter`, `mask`, several backgrounds, `border-image`, 3D transforms.
- 2.6f Grid areas, `dense`, subgrid; text gaps (`line-clamp`, `overflow-wrap`, justify, `first-letter`, `<br>`/`<wbr>`).
- Verification command: `tools/render-compat/compare.py` (exits 1 when a case in `baseline.txt` stops matching); the sweep
- Test seams: `webcore_layout_tests`, `css_language_tests`, render-compat cases
- Blocked by: 0.1

#### Step 2.7: The JavaScript engine against the standard (Size: L, as the S/M steps below)
The yardstick is `source/zepraScript/tools/test262/run.sh --check`. On 2026-12-25 it stood at 25,231 passes (53.9 %)
before 2.7a. Counts are the tests that fail today; one fix often reaches several rows. Ordered by what pages use, so
Temporal (4,628) is not in the beta.
- 2.7a Async generators, `for await`, async `yield*`; a generator's parameters are evaluated at the call. **Done** (2026-12-25): 29,056 pass (62.0 %), 3,825 more with 2.7a′, none lost.
- 2.7a′ `/` after a variable named `of` or `let`, or after a property named like a keyword (`o.default / 2`), divides; it was read as a regular expression. **Done** (2026-12-25). YouTube's main script did not parse because of it, so its home page stayed on grey placeholders.
- 2.7b (M) Scripts the standard rejects are rejected: about 1,270 invalid scripts run today, most in class bodies, regular expression literals and redeclarations. `eval` and `new Function` report them too (about 330). **Done** (2026-12-26): 30,889 pass (66.0 %), 1,804 more than before it.
  Modules, scripts, `eval` and the Console are parsed by their own rules, regular expressions have a full syntax check,
  and async and generator functions have their own constructors. Seven thousand real scripts from this machine get the
  verdict Node gives, and none was refused in the 25-site sweep. Zomato's background video plays now, and X's
  start page runs its scripts, which stopped without a message before (5 script files loaded, now 26).
  - **Lost:** 9 tests of `using` and `accessor`, which passed only because two statements on one line were let through.
  - **Left over:** about 200 cases that need a direct `eval` (2.7c); `with`; `f() = 1` in sloppy code.
- 2.7c (M) Bindings: reading `let`, `const` or a parameter before it is set throws; assigning an undeclared name throws in strict code; a direct `eval` sees the local variables; `arguments` follows the parameters. **Partly done** (2026-12-25): `let`, `const` and `class` throw when read or set before their line runs, in closures, loops and `switch` too: 29,085 pass (62.1 %), 29 more, none lost. Parameters and the other three are open.
- 2.7d (M) Typed arrays, `ArrayBuffer` and `DataView` (about 2,180): the shared `%TypedArray%`, `BigInt64Array`, `findLast`, `toSorted`, `with`, `transfer`, resizable buffers.
- 2.7e (M) `Array` and `Object` (about 2,230): `Symbol.species`, spreadable `concat`, frozen and read-only elements, property attributes of functions. **Done** (2026-12-26), with 2.7g: 33,714 pass (72.0 %), 4,629 more, none lost. Together with 2.7b: 35,541 (75.9 %).
  The object model's rules are in one place (`runtime/objects/object_operations.cpp`), used by `Object`, `Reflect` and
  `Proxy`; the `Array` methods work on any object, with gaps, getters and proxies. `array.__proto__ = x` works, which
  Vue 2 relies on.
  - **Left over:** `arguments` linked to the parameters (2.7c), arrays longer than about 4 million empty slots, strict
    code that should throw when a write fails, and `push`/`pop`, about 15 % slower in a tight loop.
- 2.7f (M) `RegExp` (about 1,300): `Symbol.replace` and the other protocol methods, `v` flag, modifiers, `RegExp.escape`, property escapes.
- 2.7g (S) Iterator helpers and `Iterator.from` (671); then `Array.fromAsync`, `Map.getOrInsert`, `Math.sumPrecise`, base64 on `Uint8Array`. **Done** (2026-12-26).
  - **Left over:** `Map` and `Set` iterators do not see changes made while they run; a `WeakMap` entry keyed by a symbol
    stays as long as the map.
- 2.7h (S) `Intl.NumberFormat` with Indian digit grouping (`12,34,567`), which shops and news sites here use.
- Verification command: `run.sh --check`, `ctest`, and the 25-site sweep for 2.7b and 2.7c (they can stop a page that ran before)
- Blocked by: none. 2.7b and 2.7c touch the same compiler files, so one after the other; the rest can run in parallel.

#### Step 2.8: Rendering, the 40 cases left (Size: L, as the S/M steps below)
51 of 91 cases match Chrome. This replaces the open parts of 2.6d-2.6f, in the order real pages meet them.
- 2.8a (M) Grid: `grid-areas`, `grid-auto-content`, `grid-dense`, `card-grid`, `minmax-box`, `sizing-keywords`.
- 2.8b (M) Inline text: `br-wbr`, `vertical-align`, `inline-box`, `overflow-wrap`, `line-clamp`, `justify`, `text-indent`, `pre-tabs`, `inline-flex`.
- 2.8c (M) Boxes: `border-sides`, `border-radius-sides`, `radius-corners`, `bg-multi`, `border-image`, `img-cover`, `colors`.
- 2.8d (M) Layers: `transforms`, `group-opacity`, `clip-path`, `filters`, `mask`.
- 2.8e (M) Page structure: `table`, `sticky-fixed`, `form-controls`, `container-query`, `deep-nesting`. (`direction-rtl` is done, with list markers, text shadows, decoration styles, small capitals and right-to-left lines; the comparison now also counts stray pixels on `text` pages.)
- 2.8f (M) Last: `multicol`, `multicol-width`, `subgrid`, `vertical-writing`, `counters`, `first-letter`, `complex-scripts`.
- Done when: 70 of 91 for the beta (row R8), which 2.8a-2.8c reach if every case in them passes.
- Verification command: `tools/render-compat/compare.py`
- Blocked by: none

#### Step 2.9: Developer tools (Size: L, as the S/M steps below)
Working today: Inspector (edit the page, rules, computed styles, picker), Console, Network, Sources (with
breakpoints), Media and Storage.
- 2.9a (L) Breakpoints: `debugger;` and a click on a line number pause the script; step over, into and out; call stack; local variables. The rest of the browser stays usable while a page is paused.
  As built (2026-12-25, not merged yet): `Debug::Debugger` stops the VM between two instructions; the generator notes
  where statements start and which variables are in scope (`DebugTable`). A pause is a nested event loop inside the
  paused script, as for `alert()` (`UI/browser/script_debugger.hpp`): other tabs go on, the paused page runs nothing
  (`ScriptContext::scriptsHeld`), and closing, reloading or leaving it ends its script first. Pages are debugged only
  while DevTools is open. Without a breakpoint the VM tests one word per instruction, as it did before for three flags.
  Checks: `debugger_tests.cpp`, `devtools_debugger_tests.cpp`, `tools/beta-sweep/debugger-pause.sh`,
  `test/manualtest/devtools_debugger.html`.
  - **Left over:** variables of a frame in the Console, watch expressions, conditional breakpoints, pausing on
    exceptions, and the old files of `source/zepraScript/debugger/` that nothing uses.
- 2.9b (S) Sources: search in a file and in all files, coloured code, pretty-print for minified scripts.
- 2.9c (S) Network: copy as cURL, keep the log across page loads, slow-connection mode, WebSocket messages.
- 2.9d (M) Performance: record what scripts, style, layout and paint cost, and show it as a timeline.
- 2.9e (S) Phone view: a page at a chosen width, height and pixel ratio.
- 2.9f (M) Memory: what a page holds by type, two moments compared (the engine already has `tools/memprof`).
- 2.9g (S) Source maps; event listeners of an element; IndexedDB in Storage.
- 2.9h (XS) Remove `source/devtools/`: an older copy no build uses, with 20 files of build output in git. The owner confirms first.
- Test seams: the `devtools_*_tests`, manual pages in `test/manualtest/`
- Blocked by: none. 2.9a comes first; the others can run in parallel, one chat at a time in `devtools_panel.cpp`.

#### Step 2.10: BBC News takes about 2 GB on some loads (Size: S-M, until the cause is known)
Peak memory was 1.9-2.2 GB in four loads on 2026-12-25 (the same on `main` and with 2.7a), and 425 MB in another.
Seen too as a 2.4 GB peak in one of three 10-site runs, whose cause was not checked.
- Acceptance criteria: the cause is named from a `tools/memprof` profile and fixed; ten loads in a row stay under 600 MB.
- Blocked by: none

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
| JS memory (Step 1.4) | Full tracing GC in the beta (option B); exit criterion 3 unchanged | Owner's choice 2026-12-13. Per-context ownership (A) and idle cuts (C) alone could not reach the memory targets |
| GC design | Non-moving mark-sweep; objects register at construction; one heap per thread; collect only at task boundaries | No allocation site has to change, no pointers move, and the C++ stack holds no JS values when the GC runs |
| GC details (peer review, 2026-12-13) | Register through `operator new`, never by-value objects; trace every cell kind (strings, upvalue cells); allocation-scaled trigger with pause p99 < 50 ms; safepoints inside long tasks (1.4e2); finalize all, then free | One heavy script must not grow without bound; finalizers must not see freed cells |
| GC pauses on big heaps (2026-12-14) | Write barrier and minor collections as step 1.4e1, before 1.4e2; major collections stay stop-the-world in the beta (changed 2026-12-24: they mark in steps, see 1.4k) | 1.4e paused up to 1.5 s with 10 sites open, because every collection traces every pinned cell; owner's session chose to plan the barrier first |
| Minor pauses after 1.4e2 (2026-12-14) | Ship 1.4e2 with the 10-site minor goal not met (p99 134 ms, 4 of 168 over 50 ms); the rest is expected from 1.4f/1.4g (builtin, promise and generator results become collectable, so fewer young pinned cells), plus safepoints in listeners and jobs and idle-time destructors | The remaining long minors trace 1.1–1.4M young pinned cells made in one native burst, or follow a listener or job task with no safepoints |
| Observer callbacks (2026-12-14) | Measure again after 1.4g; add a step for observer delivery if a minor after it is still over 50 ms | After 1.4f the slowest minor (224 ms) follows about 1,200 observer callbacks that `ScriptContext::deliverObservations()` runs from `runAnimationFrames()` each frame, with no task boundary or safepoint between them (118–164 MB); not event listeners or microtask jobs |
| Observer delivery after 1.4g (2026-12-15) | Add step 1.4g1 (observer callbacks as tasks of their own) and do it before 1.4h | After 1.4g the slowest minor is still 268 ms, in the same place (after the tenth tab opens, about 775k young cells, nearly all dead, no task boundary since the observer callbacks began) |
| Minor pauses after 1.4g1 (2026-12-15) | Ship 1.4g1 with the 10-site minor goal missed by 1 ms (p99 51.1 ms); go on to 1.4h; how to make the remaining minors cheaper is open | The two minors over 50 ms (51 and 73 ms) are safepoint collections of 430–570k young cells, 90–95% dead, and all of their time is marking: the young list is walked whole, and 144–3,919 remembered cells are traced |
| Minor p99 goal (2026-12-16) | 51.1 ms after 1.4g1, re-measured after 1.4h and 1.4j; not a blocker for either. Add step 1.4k after 1.4j | After 1.4h it was 48.1 and 52.8 ms in two 10-site runs, and 55.0 and 60.1 in two more on 2026-12-16, so it is at or just over the 50 ms goal depending on the pages; the cost follows the number of young cells, not the live ones |
| Background tab unloading (2026-12-16) | In the beta, as steps 1.4l and 1.4m after 1.4k. "10 sites open < 300 MB" stays, measured with unloading on | Owner's choice. 10 loaded sites need about 1.7 GB of heap even without holes or dead cells, so 1.4i–1.4k cannot reach it. See "Where the memory is" |
| Memory targets after closing and idle (2026-12-16) | After closing all tabs: within 100 MB of a fresh start with a new tab (about 260 MB), instead of < 100 MB. Idle new tab: set from the breakdown in step 1.4n, instead of < 80 MB. Idle growth < 5 % an hour is unchanged | Owner's choice. A fresh start is 157–159 MB today, so neither old number could be met by freeing pages |
| Packing small heap blocks (2026-12-16) | Add as step 1.4o, after 1.4k and before 1.4l | Owner's choice. Nearly empty heap pages are about 105 MB after closing 10 sites and 1.0 GB with them open |
| Parallel chats (2026-12-17) | Networking speed (3.1), web security (cookies, CORS, HSTS, mixed content; new, not in the phases above), regex and Wasm (2.4) and Linux packages (5.1, 5.3) run beside the GC steps, each in its own chat and PRs | Owner's choice: time is short. Files are split between the chats; heavy builds take turns because memory ran out on 2026-12-16 |
| 10-site memory target (2026-12-24) | 10 sites open: < 550 MB for this beta, instead of < 300 MB, still measured with background tab unloading on. 300 MB stays a goal for a later version | Owner's choice. The check ends with BBC News active, and that page alone is about 420 MB (three runs of #177's base and three of #177), so it cannot pass at 300. The latest two runs were 489 and 534 MB; earlier ones reached 570 |
| GC rollout | Expand (tracing, roots, verify mode) → migrate object kinds in batches, pinned until migrated → contract | Each PR is green on its own; a missing root shows up as a verify-mode abort, not as a use-after-free |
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
| 1. Crashes and stability | 1.1 in review (#122: IRCTC and Netflix, one cause); 1.2 done: ASan sweep clean on all 25 sites with #123, #125, #126 (`docs/test-reports/2026-12-13-asan-sweep.md`); 1.3 in review (#124); 1.4 GC: 1.4a in review (#127: registry, tracing, dry run; cell list confirmed, `Environment` is never allocated and the async state is `AsyncExecutionContext`); 1.4b done (#128, landed through #129); 1.4c done (#130); 1.4d done (#131); 1.4e done (#132); 1.4e1 done (#134); 1.4e2 done (#135: safepoints in scripts and timer callbacks, destructors in slices, running frames on the native array are roots (a crash the safepoints exposed); 10-site minors median 13.4 → 5.3 ms, p99 300 → 134 ms (goal not met: pinned-cell bursts from native code, and long tasks with no safepoints, i.e. listeners and jobs); probe 99.4 MB; ASan and check-mode sweeps clean); 1.4f done (#136: builtin results, string and BigInt results, iterator states, and the objects `new` builds are collectable; `typeof` makes no string; the native bursts of young pinned cells are gone: 10-site minor median / p95 / p99 6.2 / 19.2 / 51.5 ms, 2 of 148 over 50 ms, RSS with all 10 open 5.8 → 3.5 GB; the slow minor left follows per-frame observer callbacks with no task boundary); 1.4g done (#141, landed through #146: promises, their resolving and combinator functions, async function states and generators are collectable, and running generator and async bodies are roots; 30 rounds of 10k awaits keep 37.8 MB live throughout; 10-site minor median / p95 6.2 / 18.4 ms, 2 of 150 over 50 ms (69 and 268 ms), RSS with all 10 open 3.5 GB; the 268 ms minor still follows the observer callbacks, so 1.4g1 was added); 1.4g1 done (#142, landed through #146: the observer deliverer runs as a task of its own, so every frame is a task boundary; the 268 ms minor is gone, the observer stretch now collects in minors of 5–18 ms; 10-site minor median / p95 6.5 / 17.9 ms, largest 72.6 ms, 2 of 164 over 50 ms, p99 as the sweep reports it 51.1 ms: the goal is missed by the safepoint minors of about 500k mostly dead young cells, whose time is all marking); 1.4h in review (webCore objects and DOM wrappers are collectable; the idle Wikipedia tab goes from 317 to 319 MB in an hour, +0.6 %, where it grew from 346 to 4192 MB before the collector; 10-site minor p99 48.1 and 52.8 ms in two runs, largest 53.0 ms; RSS with all 10 open 3.5 → 3.0 GB, but 3.1 GB after closing them, since a closed tab frees nothing until 1.4i; verify-mode and check-mode sweeps of the 25 sites with ASan are clean); 1.4i next; 1.4i in review: closed pages are freed, RSS after closing 10 sites about 3,080 → 424 and 451 MB (target about 260, not met); 1.4q in review: functions compile on their first call, about 55 MB less with 9 sites open, script time unchanged; 1.4k goal met by 1.4j/1.4p (minor p99 28–31 ms); 1.4o-a in review: free heap pages go back during the session and an idle browser collects what a quiet page dropped (a page that drops 1 GB: 1,219 → 152 MB); 1.4o-b next |
| 2. Site blockers | on `claude/universal-rendering`: 2.1 (one User-Agent; image requests send an image `Accept` and the page's cookies), 2.2 (`Object(symbol)` is a real wrapper, so core-js keeps the native `Symbol`), 2.6a–2.6c′; second sweep (2026-12-14): no crashes, Reddit and LinkedIn render, Hindi Wikipedia and Bhaskar shape correctly, Bhaskar's and Hindustan Times' images load; Google (captcha), Stack Overflow (Cloudflare check) and DuckDuckGo (duck captcha) still challenge Zepra with the single User-Agent, so their bot checks look at more than the UA; 51 of 91 render-compat cases match Chrome (27 at the start) |
| 3. Speed | no work of its own; in the 2026-12-22 sweep every site that loads paints within 2.5 s (median of 3 runs), only Hindustan Times takes over 10 s to load |
| 4. Product polish | Ctrl+Shift+T, cookies by the standard, release notes and guide rewritten; find in page, zoom, full screen, picture-in-picture and Media Source done. YouTube videos stop after about a minute: its server marks playback as waiting for its integrity check from the first reply and sends no media past 60 s of video. Looked at again on 2026-12-31: decoding, buffering and the User-Agent are not the cause (Chrome with Zepra's User-Agent plays on); real page timing, interface members on their prototypes and hidden internals did not change it. Zepra does not try to get around the check |
| 5. Packaging and release | .deb and AppImage build and pass `test-packages.sh` (Ubuntu 24.04; the .deb also on Debian 13). Exit checks: `docs/test-reports/2026-12-22-release-sweep.md`. **Repeated 2026-12-31** (`docs/test-reports/2026-12-31-release-check.md`): all met except memory (817 and 827 MB open, 350 MB after closing) and, in one of two runs, collection pauses. All met except memory: 10 sites 1.2 GB (target 300 MB), 276 MB after closing (target about 260). The pause goal is missed too (p99 266 ms, goal 50). **Since then (2026-12-24):** the 10-site target is 550 MB, and with unloading on two runs gave 489 and 534 MB; 278 and 305 after closing (still over); pauses p99 22 and 21 ms, met since #176. Left: the 7-day freeze with testers, then the owner pushes the tag |
| Expansion batch (2026-12-27, PR #193, in review) | Written without a local build (the dev machine ran out of memory); checked only by CI, which passes on Linux Release, Linux ASan + UBSan and macOS; Windows not yet. **Web app APIs (0.2.0):** `WebSocket` (pages and workers, with the 1.4m rule that a tab with an open socket is not unloaded), `EventSource`, `navigator.sendBeacon`, `crypto.subtle`, `indexedDB` (on disk per origin), `BroadcastChannel` across tabs, Web Locks, `CompressionStream`, `navigator.clipboard`/`storage`/`permissions`. Their sockets and files go through `zepra::os`. **2.7d, 2.7f, 2.7h:** typed arrays, RegExp and Intl rewritten with unit tests; test262 not run yet, so the pass numbers above are unchanged. **2.8a:** grid named lines, implicit tracks, RTL, abspos children; render-compat not run yet. **Found on real pages:** `var()` substitution glued its value to the next token (Tailwind's `var(--color-white)85%`; ketivee.com drew yellow and black); CSS `fill` never reached inline SVG (YouTube's icons were black); layout time counted toward the 3 s script limit. **Still open:** service workers; `wss` has no test; CSP `connect-src` is not applied to WebSocket or fetch; IndexedDB in workers; `SharedArrayBuffer`; subgrid; CSS rules on shapes inside inline SVG; promise jobs are lost when the script limit stops a run; YouTube reports element positions 56 px too low. |
