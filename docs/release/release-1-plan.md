# ZepraBrowser release PR: parallel implementation plan

Repo: `/me/dev/search/zeprabrowser/.claude/worktrees/browser-perf-security-69d68c`. I spot-checked these anchors in `source/integration/zepra_browser.cpp`:

| Anchor | Line |
| :-- | :-- |
| `httpRequest` | 687 |
| `getDisplayUrl` | 1094 |
| `resolveUrl` | 1285 |
| `relayoutDocument` | 1800 |
| `setFetchHandler` | 2306 |
| `setAlertHandler` | 2362 |
| `mediaFrameStart` | 4518 |
| `layoutPage` | 4802 |
| `render` | 5362 |
| TabSuspender cast | 5377 |
| `parseSmartUrl` | 5946 |
| `saveActiveTabState` | 6077 |
| `openNewTab` | 6092 |
| `onCloseTab` | 6127 |
| `onSelectTab` | 6154 |
| `onNavigate` | 6254 |
| `followLinkAt` | 6475 |
| `handleClick` | 6518 |
| `handleKeyPress` | 6609 |
| `handleNXEvent` | 7116 |

Tests use CTest (`test/CMakeLists.txt`). Line numbers will move as packages land, so anchor every change to a function name, not a line.

## Ground rules for parallel work

- **WP0 lands first as one small scaffolding commit (lead, about half a day).** Every later package then edits disjoint regions:
  1. **`::Tab` struct (zepra_browser.cpp:273).** Add every new field now, in one labelled block:
     - `std::string faviconKey`, `bool muted=false`, `bool pinned=false`
     - `std::string pendingContent, pendingMime`
     - `uint64_t navigationId=0`, `std::shared_ptr<std::atomic<bool>> loadCancel`
     - `double lastActiveMs=0`, `int securityState=0`
     - `std::optional<PendingDialog> pendingDialog` (forward-declared)
  2. **Empty new files, added to `SOURCES` in `CMakeLists.txt` (both NXRender and SDL lists, near line 202 and 294).** Put them in one block marked `# release-1 modules`:
     - `source/integration/favicons.{hpp,cpp}`, `session_store.{hpp,cpp}`, `shortcuts.{hpp,cpp}`, `address_field.{hpp,cpp}`, `find_bar.{hpp,cpp}`
     - `js_dialogs.{hpp,cpp}`, `user_activation.{hpp,cpp}`, `security_policy.{hpp,cpp}`, `http_cache_glue.{hpp,cpp}`, `context_menu_builder.{hpp,cpp}`
     - `UI/browser/tab_strip.hpp`, `UI/browser/pip_manager.{hpp,cpp}`, `UI/browser/app_menu.hpp`
  3. **Interface headers, so packages can call each other before the implementations land.** Each starts as a stub that returns a default:
     - `struct TabRect{int id; float x,w; Rect close;}; std::vector<TabRect> layoutTabStrip(); int tabAt(float x,float y,bool* onClose);` in `tab_strip.hpp` (owned by WP1)
     - `bool UA::hasTransientActivation(int tabId); void UA::notifyActivation(int tabId); bool UA::consume(int tabId);` in `user_activation.hpp` (owned by WP5)
     - `bool Media::tabIsAudible(int tabId);` in `pip_manager.hpp` (owned by WP6)
     - `void reopenClosedTab(); void openBackgroundTab(const std::string&, int afterTabId);` (owned by WP2)
     - `void navigateFromPage(const std::string& absUrl, const std::string& initiator, const NavigationPost*);` (owned by WP7)
     - `void stopLoading();` (owned by WP8)
  4. **Hook calls, each guarded by a comment `// RELEASE-HOOK <WP>`, so later diffs touch only the body of the called function:**
     - in `render()`: `findBarPaint()` after the page paint, `g_pip.paint()` after `paintOverlays`, `jsDialogPaint()` in place of the alert overlay
     - in `handleKeyPress`: `if (Shortcuts::dispatch(...)) return;`
- **Owners for each region of `zepra_browser.cpp`.** Only the owner edits a region. Anyone else needs it to call a function from a new file.

| Region | Owner |
| :-- | :-- |
| `handleKeyPress` (whole function) | WP3 |
| `handleNXEvent` mouse branches (MouseDown/Up/Move/Wheel, about 7160-7320) | WP2 |
| context-menu render block in `render()` (about 5797-5838) | WP2 |
| alert overlay in `render()` (about 5845-5885) | WP5 |
| `handleClick` alert-dismiss lines (6520-6523) | WP5 |
| `setAlertHandler` and the new confirm/prompt wiring (about 2362) | WP5 |
| `setFetchHandler` (2306-2326) | WP7, with the thread-pool swap by WP8 in the same lambda after WP7 merges, or WP8 hands WP7 a function |
| `followLinkAt`, `resolveUrl`, `parseSmartUrl`, `getDisplayUrl` | WP7 |
| `render()` frame scheduling, `layoutPage` gating, TabSuspender block (5370-5381), `httpRequest` | WP8 |
| `onCloseTab`, `openNewTab`, `onSelectTab`, load-completion block (about 5400-5550), startup tab creation (about 7539-7555) | WP1 and WP2 together. WP1 takes favicon and title lines in load completion; WP2 takes closed-tab push, background content and session. Each adds one hook call: WP1 `Favicons::onPageCommitted(tab)`, WP2 `Session::noteTabClosed(tab)` |
| `onNavigate` | WP7 (page-vs-user split) plus one `stopLoading`/cancel-token line by WP8 |
| icon init lists (6955-6975, 7495-7516) | WP1 |
| `mediaFrameStart` | WP6 |

- **Merge order:** WP0, then WP7 and WP8 (the base behaviour changes), then WP1, WP2, WP3, WP5, WP6 in any order, then WP4. WP4 is split out of WP2 below to reduce `mouse_handler.cpp` contention.

---

## WP1: Favicons, UI icons, tab-strip correctness

**Goal:** every tab shows the site's favicon or a loading spinner. Tabs show the full title, cut safely for UTF-8. Hidden tabs can be reached. Drawing and hit-testing share one layout. Icons load at run time.

**Tasks**

1. **Shared tab-strip layout (`UI/browser/tab_strip.hpp`).** Move the geometry loop out of `renderTopBar` (top_navigation.hpp:28-77) and `handleTopBarClick` (190-281) into `layoutTabStrip()` and `tabAt()`.
   - Add `g_tabStripScroll`. It is clamped, and it auto-scrolls to the active tab only when the active tab changes.
   - Show the close button on hover whenever a tab is at least 60px wide, which removes the `totalTabs<=5` rule at 109-114 and 236-241. Below 60px, show it in place of the favicon on hover.
2. **Overflow chevron.** When tabs overflow, draw a chevron at the right end that opens `UI/browser/dropdown.cpp` with every tab's favicon and title. Selecting an item calls `onSelectTab`. WP2 forwards wheel events over the strip to `TabStrip::onWheel(dy)`.
3. **`source/integration/favicons.{hpp,cpp}`.**
   - `Favicons::onPageCommitted(Tab&, const DOMDocument*)` finds `<link rel~=icon|shortcut icon|apple-touch-icon>` and picks the size nearest 32px. If there is none, it uses `origin/favicon.ico`.
   - Fetch through `fetchPool()` and `httpRequest`, which also gives the cache from WP8.
   - Decode PNG, JPEG and GIF with `stb_image`, SVG through the existing `svgImage`, and ICO by parsing ICONDIR, choosing the best entry, and decoding an embedded PNG with stb or a BMP/DIB by hand (32bpp plus mask). `data:` URLs go through `decodeDataUrl`.
   - Cache host to texture key in memory, and store a 32px PNG at `<profileDir>/favicons/<host>.png`.
   - API: `Favicons::textureFor(host)` and `Favicons::drawFor(host, x, y, size)`, which falls back to a letter circle.
4. **Draw the favicon.** At top_navigation.hpp:131, replace `globe.svg` with `Favicons::drawFor`. Draw a rotating arc instead when `tab.isLoading`, and a 2px progress line under the active pill. Update `siteIcon()` (browser_panels.hpp:354-363) and `renderBookmarksBar` (938-942) to look up the cache first.
5. **Titles.**
   - In load completion (zepra_browser.cpp about 5424, 5519, 5544), store the full title with no `substr(0,25)`.
   - Truncate only when drawing, with `fitText` (browser_panels.hpp:180) made UTF-8 safe: step back to a codepoint boundary.
   - The unfocused active pill shows the host (without `www.`) plus the lock icon (lock state from WP7's `tab.securityState`), not `tab.url` (top_navigation.hpp:104).
   - Show a full title and URL tooltip after 600ms of hover.
   - Add a `document.title` setter hook: a `ScriptContext::setTitleChangedHandler`, wired next to the other handlers. WP5 owns that wiring block and adds one line.
6. **Icons at run time.** Delete both hardcoded icon lists. `svg()` (about 4546) loads lazily on a miss from `resourceDir()/icons`, with a negative cache and one warning per name. `resourceDir()` resolves `/proc/self/exe` (or `_NSGetExecutablePath`), then the install prefix, then the `RESOURCE_PATH` fallback.
7. **Icon CI check.** Add `tools/check_icons.sh`, which greps `svg("x.svg")` literals and asserts each file exists in `resources/icons`. Add the missing `speaker.svg`, `speaker-muted.svg` and `chevron-down.svg` that WP6 and WP1 need.

**Files owned:** `UI/browser/tab_strip.hpp`, `UI/browser/top_navigation.hpp`, `source/integration/favicons.*`, the `siteIcon` and `renderBookmarksBar` sections of `UI/browser/browser_panels.hpp`, `resources/icons/*`, `tools/check_icons.sh`.

**Shared hooks in zepra_browser.cpp:** one call in load completion (`Favicons::onPageCommitted`), the title-store lines, the body of `svg()`, and deleting the icon lists.

**Verify**
- Unit test `test/favicon_test.cpp`: ICO parsing of fixtures with an embedded PNG and a 32bpp BMP, plus UTF-8-safe `fitText` on CJK and emoji strings.
- Manual: open github.com, wikipedia.org and a site with only `/favicon.ico`. Open 20 tabs, then use the chevron, the wheel and close-on-hover. Run with the binary copied to another directory and check that the icons still render.

---

## WP2: Context menus, mouse buttons, tab menu, app menu

**Goal:** right-click shows the right menu for links, images, video, selections, inputs, tabs, the address bar and the page. Menu actions work. The menu stays on screen and works from the keyboard. Middle-click and the back/forward mouse buttons work.

**Tasks**

1. **`source/integration/context_menu_builder.{hpp,cpp}`.**
   - `struct ContextInfo { std::string linkUrl, linkText, imageUrl, mediaSrc; DOMElement* mediaEl; bool editable, hasSelection, clipboardHasText, canBack, canFwd; std::string selection; }`.
   - `ContextInfo hitTest(x, y)` walks `findBoxAt` and its parents and `domElement`. Link URLs are resolved with WP7's `resolveUrl`.
   - `buildMenu(const ContextInfo&)` builds a combined Safari-style menu.
2. **Generalise `ContextMenuItem`** (`source/webCore/browser/mouse_handler.h`) to carry `std::function<void()> run`, keeping the enum for legacy uses.
   - Clear the stale `currentLinkUrl_`, `currentImageUrl_` and related fields on every show.
   - Remove the stubs: View Source (drop it this release), dead Paste/Cut/SelectAll (wire them to `pasteIntoFocused`/`selectAllInFocus` from WP3's `address_field`/`shortcuts` module), Copy Image (rename it "Copy Image Address"), and the `zepra://preview` items.
3. **Menu items.**

   | Menu | Items |
   | :-- | :-- |
   | Link | Open Link, Open Link in New Tab (background, via WP2's `openBackgroundTab`), Download Linked File (`startDownload`), Copy Link Address, Copy Link Text, Bookmark Link |
   | Image | Open Image in New Tab, Save Image (`startDownload`), Copy Image Address |
   | Selection | Copy, "Search with <engine name> for '…'" (`openNewTab(getSearchUrl(q))`, label from `UD::searchEngineById(g_settings.searchEngine).name`, truncated by measured width) |
   | Input | Cut/Copy/Paste/Select All, enabled from `ContextInfo`. Focus the control on right-press |
   | Page | Back/Forward (enabled from `canGoBack`/`canGoForward`)/Reload |
   | Video | built by WP6's `Media::appendVideoMenuItems(menu, el)` |
4. **Fix the `onNavigate` callback** (zepra_browser.cpp about 7463): `direction<0 → goBack(), >0 → goForward()`.
5. **Right-press branch in `handleNXEvent` (owned):**
   - If `y < TOPBAR_HEIGHT`: `tabAt()` gives the tab menu (New Tab, Reload, Duplicate, Mute/Unmute via WP6's `Media::setTabMuted`, Close Tab, Close Other Tabs, Close Tabs to the Right, Reopen Closed Tab via WP2's `reopenClosedTab`). The address pill gives the address menu (Cut/Copy/Paste/Paste and Go/Select All, through WP3's `AddressField`). A bookmarks-bar chip gives Open/Open in New Tab/Delete.
   - Otherwise: dispatch a page `mousedown` with button=2, then a cancelable `contextmenu` event through `g_scriptContext` (with a `dom_bridge` helper if needed). Show the browser menu only if it was not cancelled. Shift+right-click always shows the native menu. A right-click while the menu is open reopens it at the new point.
6. **`ContextMenu::place(px, py, viewW, viewH)`.** Measure width as the widest label plus the shortcut column, clamped to 220-360px. Flip at the right and bottom edges and keep an 8px margin.
7. **Single renderer.** Delete the duplicate `ZepraBrowser::renderContextMenu` (mouse_handler.cpp:389-440), or make it the only one. Draw with rrect radius 8, a two-layer shadow, `g_theme` colours, 26px rows and an accent hover pill. Hide the menu on wheel, resize, `onSelectTab` and `onNavigate`.
8. **Keyboard navigation.** Expose `bool ContextMenu::handleKey(KeyCode)` (Up/Down skip separators and disabled items, Enter/Space run, Esc/Tab close, letters jump). WP3 calls it first in `handleKeyPress`. Add Menu-key and Shift+F10 entries to WP3's table, calling `ContextMenuBuilder::openAtFocus()`.
9. **Middle and extra buttons.** Middle on the strip closes the tab under the cursor. Middle on a link calls `openBackgroundTab`. X1/X2 call `goBack`/`goForward`. Pass `event.mouse.modifiers` into `followLinkAt` (a signature change WP7 accepts): Ctrl/Cmd+click opens a background tab, Ctrl+Shift+click a foreground tab.
10. **Wheel and drag-select.** Forward the wheel to `TabStrip::onWheel` when `y < TOPBAR_HEIGHT`. Fix drag-select-then-Ctrl+C: add `TextSelection::dragging`, treat non-empty `selectedText` as the selection, and have `renderSelection` draw while it is non-empty.
11. **App menu (`UI/browser/app_menu.hpp`).** Add `menu.svg` to `renderToolbarRight` (browser_panels.hpp:974-986) and change `kToolbarRightWidth` to `4*34+12`.
    - Items: New Tab | Zoom − / 100% / + (calls WP8's `setZoom`) | Find… (WP3's `FindBar::open`) | History, Downloads, Bookmarks (`togglePanel`) | Extensions (placeholder panel "Coming soon: marketplace") | Settings, About.
    - Omit New Window and Private Window for this release.

**Files owned:** `source/webCore/browser/mouse_handler.{h,cpp}`, `source/integration/context_menu_builder.*`, `UI/browser/app_menu.hpp`, `renderToolbarRight` in `browser_panels.hpp`.

**Shared hooks in zepra_browser.cpp:** the `handleNXEvent` MouseDown/Up/Move/Wheel branches, the menu callback wiring (about 7460-7482), and the context-menu render block in `render()`.

**Verify**
- Unit test `test/context_menu_test.cpp` for `place()` clamping and for `buildMenu` item sets per `ContextInfo`.
- Manual: right-click a link, an image, a selection, an input and a tab at all four window edges. Run Back/Forward from the menu. Check that a page calling `preventDefault` on `contextmenu` suppresses the menu, and that Shift+right-click still shows it.

---

## WP3: Keyboard shortcut table, address field, find bar

**Goal:** one table drives every shortcut. Shift variants work. macOS uses Cmd. The address field behaves like Safari's. Ctrl+F works.

**Tasks**

1. **`source/integration/shortcuts.{hpp,cpp}`.**
   - `struct Shortcut{ id, KeyCode, mods(primary/shift/alt), reserved, allowRepeat, std::function<void()> run, label }`.
   - `primary` is `meta` on macOS and `ctrl` elsewhere.
   - `Shortcuts::dispatch(key, mods, repeat, phase)`: phase `PrePage` runs reserved entries, phase `PostPage` runs the rest only if the page did not cancel the key.
   - Match exact modifiers, so Ctrl+T never swallows Ctrl+Shift+T.
   - Remove the unused duplicates: `source/webCore/browser/shortcut_manager.hpp`, the `source/platform/input/shortcut_manager.cpp` copy, and the `browser_components.h` registration. Keep the platform header for its data types only if it compiles cleanly; otherwise do not touch it.
2. **Bindings, registered in one `registerReleaseShortcuts()` called at startup.**

   | Action | Keys |
   | :-- | :-- |
   | New tab, close tab, reopen closed tab (WP2) | primary+T, primary+W, primary+Shift+T |
   | Select tab 1-8, select last tab | primary+1..8, primary+9 |
   | Next/previous tab | Ctrl+Tab/Ctrl+Shift+Tab, Ctrl+PgDn/PgUp, Cmd+Shift+]/[ |
   | Focus address bar | primary+L, F6, Alt+D, primary+K/E |
   | Reload, hard reload (WP8 `reload(bool bypass)`) | primary+R/F5, primary+Shift+R, Ctrl/Shift+F5 |
   | Back/forward | Alt+←/→ (non-mac), Cmd+[ ] (mac) |
   | Zoom (WP8 `setZoom` steps), with Ctrl+wheel forwarded by WP2 | primary+=/−/0 |
   | Find, next/previous match | primary+F, primary+G/Shift+G, F3 |
   | Bookmarks, history, downloads | primary+D, primary+H (mac: Cmd+Y), primary+J |
   | DevTools | F12, primary+Shift+I / Cmd+Opt+I |
   | Settings (mac) | Cmd+, |
   | Mute tab (WP6) | primary+Shift+M |
   | Stop loading if loading, otherwise close dialogs | Esc (WP8 `stopLoading`) |
   | Fullscreen | F11 and Ctrl+Cmd+F (only if the WP8 stretch lands; otherwise omit rather than show a TODO) |

   - Reserved, so pages cannot cancel them: tab new/close/switch/reopen, primary+L, F11, primary+Q.
   - Shortcuts that never repeat: tab open/close/reopen, bookmark, DevTools, fullscreen.
3. **Rewrite `handleKeyPress` (owned) in this order:**
   1. `g_selectPopup`
   2. `ContextMenu::handleKey` (WP2)
   3. `JsDialogs::handleKey` (WP5)
   4. `FindBar::handleKey`
   5. `Shortcuts::dispatch(PrePage)`
   6. page keydown dispatch
   7. focused field (address, panel, DevTools)
   8. `Shortcuts::dispatch(PostPage)`
   9. scrolling

   Delete the old if/else chain and the duplicate Ctrl+L/T/W blocks. Insert text only for unmodified or Shift-only keys, so Ctrl+= no longer types `=`.
4. **`source/integration/address_field.{hpp,cpp}`.** `AddressField{text, caret, anchor}` with insert, erase, word moves, selectAll, Home/End, Shift-selection, Ctrl+Backspace, Delete, and an undo stack, plus `copy/cut/paste/pasteAndGo`.
   - Select all on focus (Ctrl+L, click, F6). Typing replaces the selection.
   - The first Esc reverts to `g_displayUrl` and selects all; the second blurs.
   - Expose `pasteIntoFocused(text)` and `selectAllInFocus()` for WP2.
   - `renderTopBar` draws the caret and selection through `AddressField::paint(...)`. This is a one-call hook in top_navigation.hpp coordinated with WP1: WP1 leaves `// RELEASE-HOOK WP3 address paint` in place.
5. **Autocomplete dropdown** under the pill. Rows come from `g_history.search(prefix)`, then `g_bookmarks`, then a "Search <engine> for …" row, with inline completion of the best host match. Up/Down/Enter select.
6. **Clipboard keys by focus owner.** Route Ctrl+C/X/V/A to the address field, panel field, DevTools field or page text control first, and fall back to the page selection.
7. **`source/integration/find_bar.{hpp,cpp}`.** A bar under the navbar with a field, an "n of m" count, prev/next and close.
   - Matches come from a case-insensitive UTF-8 walk over the text boxes in `g_layoutRoot` (reuse the `getAllText` walk).
   - `findBarPaint()` draws highlight rects after the page paint. Scroll `tab.scrollY` to bring the current match into view.
   - Clear on `onNavigate` and `onSelectTab` through a `FindBar::reset()` called from WP0's hook.
8. **Keyboard scrolling.** Arrows ±40px. Space/PgDn 0.875×`pageViewportHeight()`, Shift+Space reversed. Plain Home/End go to the top and bottom. Skip these when a text control has focus or the page cancelled the key.
9. **Help panel.** Generate it (browser_panels.hpp:631-643) from the table, with ⌘/⌥ glyphs on macOS.
10. **macOS modifiers.** In `macos_cocoa.mm` `mapModifiers` (114-120), stop setting `ctrl` from `meta`, so `page_keys.cpp` `domKeyFor` sends correct `ctrlKey`/`metaKey`.

**Files owned:** `source/integration/shortcuts.*`, `address_field.*`, `find_bar.*`, `source/integration/page_keys.cpp`, `source/nxrender-cpp/platform/macos_cocoa.mm` (modifiers only), the Help section of `browser_panels.hpp`, and the removed duplicate shortcut files.

**Shared hooks in zepra_browser.cpp:** the whole of `handleKeyPress`, `registerReleaseShortcuts()` at startup, and `findBarPaint()` in `render()`.

**Verify**
- Unit tests `test/shortcuts_test.cpp`: exact-modifier matching, Shift precedence, reserved/repeat rules, mac `primary`.
- Unit tests `test/address_field_test.cpp`: select-all-on-focus replacement, word moves, UTF-8 backspace, Esc revert.
- Manual: Ctrl+L then type a URL, Ctrl+Shift+T, Ctrl+1..9, Ctrl+F on a long article, and a page that cancels all keydown events while Ctrl+T still works.

---

## WP4: New tab page, closed-tab history, background tabs, session restore

**Goal:** the start page is useful and fits narrow windows. Ctrl+Shift+T restores tabs. Links open in the background without a second fetch. Tabs survive a quit or crash.

**Tasks**

1. **Closed tabs.** Add `struct ClosedTab{url,title,backStack,forwardStack,scrollY,index}` and `std::deque` capped at 25 in `session_store.cpp`.
   - In `onCloseTab`, before the erase, call `Session::noteTabClosed(tab, index)`. Skip blank start tabs.
   - `reopenClosedTab()` pops an entry, calls `openNewTab(url)` at the saved index, and restores the stacks and scroll.
2. **Background tabs.** Add a `bool activate=true` parameter to `openNewTab` and implement `openBackgroundTab(url, afterTabId)`: insert after the opener with `pendingLoad=true` and `title=host`.
3. **Keep background loads.** In the result loop (about 5420-5425), store `result.content` and the MIME type in `tab.pendingContent`/`pendingMime` instead of dropping them. In `onSelectTab` (about 6170-6187), if `pendingContent` is set, commit it with the same path the active-tab branch uses (`parseWithWebCore`), not `onNavigate`.
4. **History entries.** Make them `{url,title,scrollY}`: save scroll in `noteNavigation` and restore it after commit. `goBack`/`goForward` (browser_panels.hpp:217-240) take the entry.
5. **Session file.** `SessionStore` in `session_store.cpp` uses the atomic tmp+rename helper from `user_data.cpp:90-100`.
   - Write `<profile>/session.txt` with, for each tab: url, title, pinned, scrollY, and stacks capped at 50. Also write the active index and window geometry. Debounce writes to 2s after open/close/navigation, and write at shutdown.
   - Startup (about 7539-7555, removing the duplicate at 6985-6988): if `g_settings.restoreSession` (default on, a new `user_data.hpp` field) or a crash marker exists, rebuild `g_tabs` with background tabs left pending.
   - Crash marker: create `<profile>/running` at start and delete it on clean exit.
6. **Crash safety.**
   - Wrap the body of `handleNXEvent` in try/catch. WP2 owns the branches inside, but this one-line wrap at the top is assigned to WP4 and goes in first.
   - Copy the URL into a `static char g_crashUrl[2048]` on navigation, and remove the dangling `g_crash_url = g_currentUrl.c_str()` (about 5367).
   - Remove `NXRender::shutdown()` from the signal handler (about 7347). Use `SA_RESETHAND` and re-raise.
7. **Data-driven start page.** In `start_page.h` `loadStartPageHTML`, inject `<script>window.__zepra={favorites:[…],frequent:[…],canRestore:bool}</script>`, built from `g_bookmarks.all()` and the top 8 hosts in `g_history` by visit count. JSON-escape every string.
   - In `resources/start/index.html`/`style.css`: Favorites and Frequently Visited tile grids with `zepra://favicon/<host>` images (WP1 serves that through `Favicons::pngBytes(host)`; WP4 adds the scheme branch inside the zepra:// handler).
   - Remove the dead pill icons, or make Send submit the search.
   - Use `max-width:920px; width:calc(100% - 32px)` and the placeholder "Search or enter website".
   - Show a "Reopen last session" link when `canRestore`.
   - Fix the fallback logo path (start_page.h:31-86).
8. **Remove unused globals.** Delete `g_pinnedPages`, `g_shortcuts` and `g_recentPages` (4988-4990).

**Files owned:** `source/integration/session_store.*`, `UI/browser/start_page.h`, `resources/start/*`, the `user_data.hpp` setting field, `goBack`/`goForward` in `browser_panels.hpp`.

**Shared hooks in zepra_browser.cpp:** `onCloseTab` (one call), the `openNewTab` signature, the background branch of the result loop, the pending branch of `onSelectTab`, startup tab creation, the crash handler, and the `handleNXEvent` try wrapper.

**Verify**
- Unit test `test/session_store_test.cpp`: round-trip with stacks, the 25-entry cap, and a corrupt-file fallback.
- Manual: open 5 tabs and `kill -9`, then relaunch and check the restore. Ctrl+Shift+T restores order and Back history. Open a link in the background, switch to it, and check that the network panel shows a single fetch. Check the start page at 400px width.

---

## WP5: JS dialogs, user activation, popup blocking, download gating

**Goal:** `alert`/`confirm`/`prompt` block the script, are scoped to their tab, name their origin and cannot be spoofed. `window.open` works when the user clicked and is blocked otherwise. Drive-by downloads need a gesture.

**Tasks**

1. **`source/integration/user_activation.{hpp,cpp}`.** Keep a per-tab timestamp. `notifyActivation(tabId)` is called from the trusted mousedown, keydown and pointerup dispatch. WP2 and WP3 each add one call in their own regions, and WP0 leaves a hook. `hasTransientActivation` is true for 1s; `consume()` uses it up. Expose `navigator.userActivation` (`isActive`, `hasBeenActive`).
2. **`source/integration/js_dialogs.{hpp,cpp}`.** Add `struct PendingDialog{kind, message, origin, input, result, done, suppressCheckbox}`.
   - `runModal(tabId, ...)` runs a nested loop: `NXRender::processEvents()` plus `render()` until `done`, without page tasks for that tab.
   - Wire `setAlertHandler`, `setConfirmHandler` and `setPromptHandler` (script_context.hpp:453,458) in the commit-path block (about 2362), capturing `pageTabId` and the origin.
   - Dialogs from background tabs are stored in `tab.pendingDialog` and shown with a badge. The script stays blocked until the user selects the tab, or the call returns the cancel result immediately (false or null). Use the immediate return for this release; it is simpler and safe.
3. **Painting (`jsDialogPaint()`, replacing the overlay at about 5845-5885).**
   - The backdrop covers only the content rect, so the tab strip stays usable.
   - The heading reads "<origin> says".
   - Wrap by measured width and on `\n`, using UTF-8-safe splitting. Cap the height at 60% of the viewport and scroll inside.
   - Prompt shows a text field (reuse `AddressField`).
   - OK and Cancel buttons. Enter means OK, Esc means Cancel, Tab moves focus. Only button clicks dismiss the dialog.
   - After 3 dialogs within 10s, show "Prevent this page from creating more dialogs" and set a per-ScriptContext flag.
   - Remove the click-anywhere dismissal in `handleClick` (6520-6523).
   - Block page mouse and wheel input while a dialog is open: `JsDialogs::blocksInput(x,y)`, queried by WP2's handlers.
   - Clear dialogs on navigation, tab close and tab switch.
4. **`window.open(url,target,features)`** in `setupWindowGlobals` (script_context.cpp, near `window.opener` about 1708).
   - With activation: queue `PendingScriptNavigation{newTab:true, openerTabId}`, opened as a foreground tab per the spec.
   - Without activation: return null and call `PopupBlocker::note(tabId, url)`, which shows a "Pop-up blocked" badge in the address pill (WP1 draws it through `PopupBlocker::badgeFor(tabId)`). Clicking the badge gives "Open" or "Always allow for <site>", stored in `storage::SiteSettings`.
   - Return a minimal WindowProxy stub: `closed`, `close()`, `focus()`, `location` setter, and `postMessage` as a no-op for this release.
5. **Gate script-triggered new tabs.** Apply the same gate to `target=_blank` form submits from script and to script `anchor.click()` (the `g_pendingSubmission` handling about 5592).
   - Rate limit: at most 1 script new tab per activation and 200 script navigations per 10s.
6. **Downloads (`downloads.cpp` and the `result.download` branch, about 5403-5416).**
   - Script, meta-refresh and redirect downloads without activation get an "Allow / Cancel" bar.
   - Executable and script types (.exe .msi .dmg .pkg .deb .rpm .appimage .sh .bat .jar .desktop .command) stay as `.part` until the user clicks Keep.
   - `openExternally` (browser_panels.hpp:115-138) confirms before opening those types.
   - On macOS, set the `com.apple.quarantine` xattr.
7. **Permission stubs that fail closed** (script_context.cpp, near `navigator` 858-863):
   - `Notification.permission='denied'`, and `requestPermission` resolves `'denied'`
   - `navigator.permissions.query` resolves `{state:'denied'}`
   - `geolocation.getCurrentPosition` calls the error callback with `PERMISSION_DENIED`
8. **beforeunload, if time allows (stretch).** On user-initiated navigation or tab close, if the page registered `beforeunload` and has had activation, fire it. If it is cancelled, show a fixed-text "Leave / Stay" dialog. Hook into WP7's `onNavigate` split and `onCloseTab` through `JsDialogs::confirmUnload(tabId)`.

**Files owned:** `source/integration/js_dialogs.*`, `user_activation.*`, a popup-blocker section in `js_dialogs.cpp`, `source/webCore/scripting/script_context.{cpp,hpp}` (dialog, window.open, navigator stubs), `source/integration/downloads.cpp`, `openExternally`.

**Shared hooks in zepra_browser.cpp:** the handler-wiring block around 2362, the alert overlay region in `render()`, the alert lines in `handleClick`, and the `result.download` branch.

**Verify**
- Unit tests `test/js_dialog_test.cpp`: with the handler injected, `confirm` returns the false/true chosen by a test driver, a background-tab dialog returns the cancel value immediately, and the rate limiter works.
- Unit test `test/user_activation_test.cpp`.
- Manual: `if(confirm('Delete?'))` honours Cancel. `setTimeout(()=>window.open('x'),2000)` is blocked, and a click that calls `window.open` opens. `location='/a.exe'` from a timer asks first.

---

## WP6: Multiple PiP, background playback, tab audio indicator and mute, autoplay

**Goal:** PiP survives tab switches. Several PiP windows can be open, dragged and resized. Background audio advances playlists and loops. Tabs show a speaker icon and can be muted. Autoplay with sound is blocked.

**Tasks**

1. **`UI/browser/pip_manager.{hpp,cpp}`.** `std::vector<PipWindow{tabId, DOMElement*, MediaRegistry*, rect, z}>`.
   - `open(tabId, el)`, `close(...)`, `paint(painter)`, which loops over all entries and calls `MediaPlayer::update()` for background registries found through `g_tabs[i].scriptContext->media()`.
   - `mouse(event) → bool consumed`: drag the surface, resize from a 12px corner with the aspect ratio kept, snap to the nearest corner on release, stack new windows upward from the bottom-right, and handle close and play/pause buttons.
   - `onTabClosed(id)` and `onTabNavigated(id)`, called from WP0's hooks.
2. **Strip PiP from `Controls`.** Remove `pip_` from `Controls` (media_controls.hpp:121) and stop `reset()` (media_controls.cpp:120-141) from clearing PiP state. `togglePip` delegates to `g_pip`. Change `paintOverlays` (534-570) so it no longer draws PiP. Make `togglePip` and `toggleFullscreen` public.
3. **PiP API in media_bindings.cpp (565-567).**
   - Add a native `requestPip`, backed by `MediaRegistry::setPipHandler(std::function<bool(DOMElement*)>)`. It needs activation (WP5's `UA::hasTransientActivation`) and no `disablepictureinpicture`.
   - Resolve with `PictureInPictureWindow{width,height}`.
   - Add `document.pictureInPictureEnabled`, `pictureInPictureElement` and `exitPictureInPicture()`, and dispatch `enter/leavepictureinpicture`.
   - The native button respects `disablepictureinpicture`. On narrow bars (media_controls.cpp:394-397, 683), drop the speed pill before PiP.
4. **Background tick.** Add `ScriptContext::backgroundTick()` (media `pump()` plus timers throttled to 1Hz).
   - `Media::tickBackground()` is called once per frame from `mediaFrameStart` (owned) for every non-active tab with a playing element.
   - Add `ScriptContext::setVisible(bool)`, with live `document.hidden`/`visibilityState` (dom_bindings.cpp:2174-2175) plus a `visibilitychange` event. WP4 calls it in `saveActiveTabState`/`onSelectTab` through one line each, and WP8 calls it on minimise.
5. **Audio state and tab mute.**
   - `Media::tabIsAudible(tabId)` returns true for any element that is not paused or muted and has volume above 0. Cache it per 500ms.
   - `Media::setTabMuted(tabId,bool)` calls a new `MediaRegistry::setAllMuted(bool)`, implemented as a per-element tab gain: `MediaPlayer::setTabGain(float)` multiplied into the `nxaudio_stream_set_gain` value (player.cpp:161), so page-visible `muted` and `volume` do not change.
   - WP1 draws `speaker.svg`/`speaker-muted.svg` in the tab when `Media::tabIsAudible || tab.muted` (hook point `Media::drawTabAudioIcon(tab, x, y)`). A click on it is handled in WP1's `handleTopBarClick` through `Media::setTabMuted`.
6. **Video context-menu items** (`Media::appendVideoMenuItems` for WP2): Play/Pause, Mute, Loop (checked), Show Controls, Enter Picture in Picture, Enter Full Screen (native player fullscreen through `Controls::toggleFullscreen`), Copy Video Address. Use `ContextMenuItem::run` lambdas.
7. **Autoplay policy** in `MediaRegistry::syncMarkup` (media_bindings.cpp:177) and the `play()` binding (521-531):
   - Allow when the element is muted or at volume 0, when the document has had activation, or when the site setting is `autoplay=allow`. The default is `block-audio`, stored in `user_data` settings.
   - Otherwise keep the element paused, and reject `play()` with `NotAllowedError` through `settle()`.
   - Guard `media_element.cpp:322-326` behind `autoplayAllowed_`, set by the registry.

**Files owned:** `UI/browser/pip_manager.*`, `UI/browser/media_controls.{hpp,cpp}`, `source/webCore/scripting/media_bindings.{hpp,cpp}`, `source/media/nxmedia/src/{player,media_element}.cpp` and `include/nxmedia/player.h`, the `visibilityState` lines in `dom_bindings.cpp`, `ScriptContext::backgroundTick`/`setVisible` (coordinate with WP5 in `script_context.cpp`: separate functions, no shared lines).

**Shared hooks in zepra_browser.cpp:** the body of `mediaFrameStart`, `g_pip.paint` after `paintOverlays` (WP0 hook), and `g_pip.mouse` called first in WP2's mouse branch (WP0 hook).

**Verify**
- Unit tests in `test/` with a headless `MediaRegistry`: background `pump()` fires `ended`, and `loop` restarts. `setTabGain(0)` leaves `muted()` false. Autoplay rejection without activation.
- Manual: two videos in PiP, then switch tabs and check both keep playing, drag, resize and snap. Check that `<audio loop>` in a background tab loops and the speaker icon appears and mutes.

---

## WP7: Security hardening

**Goal:** close the critical holes. Web pages must not read `file://` or cross-origin authenticated data, must not navigate to local or internal schemes, and must not plant cookies on other domains. TLS must be verified everywhere, links must resolve correctly, and the lock icon must be honest.

**Tasks**

1. **`source/integration/security_policy.{hpp,cpp}`.**
   - `Origin originOf(url)`, reusing `storageOriginOf` from web_storage.cpp:128. `file://` URLs are opaque, per path.
   - `bool isPrivilegedScheme(url)` covers `file`, `zepra`, `view-source` and `about` except `about:blank`.
   - `bool pageMayLoad(initiator, target, kind)` and `isForbiddenRequestHeader(name)`.
2. **`setFetchHandler` lambda (2306-2326).**
   - Capture the page URL at creation.
   - Refuse privileged schemes unless the initiator has the same scheme, returning a network error.
   - Send `Origin` on cross-origin and non-GET requests.
   - On cross-origin requests, send cookies only when `credentials=='include'`, by adding `HttpRequestOptions::useCookies` and `initiatorOrigin`.
   - Check `Access-Control-Allow-Origin` and `-Credentials` on the response, and return status 0 on failure.
   - Remove `Set-Cookie`/`Set-Cookie2` from the headers exposed to script, and limit cross-origin headers to the safelist plus `Expose-Headers`.
   - Preflight: send OPTIONS for non-simple requests. It is medium effort; if it slips, block non-simple cross-origin requests outright.
3. **Request headers and subresource schemes.** In `fetch_bindings.cpp` `setRequestHeader` (645-648) and the fetch `Headers` path, drop forbidden headers. Apply the same scheme gate in `httpGetBinary` (983) and `lazy_image_loader.cpp:492`.
4. **Cookies (`NXNet/networking/cookie_manager.cpp`).**
   - Reject a `Domain` that does not domain-match the request host or is a public suffix. Use a small embedded list of common TLDs, ccTLD second-level domains and single-label hosts.
   - Reject Secure cookies set over http, and enforce the `__Host-`/`__Secure-` prefixes.
   - `getCookiesForUrl(url, isSecure, siteForCookies, isTopLevelNav, method)`: no SameSite means Lax, and Strict cookies are skipped cross-site.
   - Persist cookies through `FileCookieStore(profileDir()+"/cookies.txt")`, written with mode 0600 and with HttpOnly and SameSite kept. Load at startup, save every 30s and at exit.
5. **Origin and Referer.** Send `Origin` on form POSTs. Send `Referer` per strict-origin-when-cross-origin. Add `initiatorUrl` to `NavigationPost`/`HttpRequestOptions` and set the headers in `httpRequest` (WP8 owns `httpRequest`; WP7 provides `SecurityPolicy::applyInitiatorHeaders(req, opts)` and WP8 adds the one call).
6. **Page versus user navigation.**
   - Split `onNavigate` into the user path, which keeps `parseSmartUrl`, and `navigateFromPage(absUrl, initiator, post)`.
   - Use `navigateFromPage` for `g_pendingScriptNavigation`, `g_pendingSubmission` (about 5592-5604), `followLinkAt`, and page-initiated `openNewTab`.
   - `navigateFromPage` never calls `parseSmartUrl` and refuses privileged schemes from web origins.
   - `javascript:` hrefs run in `g_scriptContext` and never navigate.
   - Top-level `data:` from a page is refused.
   - `mailto:` and `tel:` go to `openExternally` after a confirmation.
7. **Link resolution.**
   - Fix `resolveUrl` (1285): detect a scheme only from a leading `[A-Za-z][A-Za-z0-9+.-]*:` before any `/?#`, handle `//host`, and honour `<base href>`.
   - `followLinkAt` uses `resolveUrl(documentBase, href)`.
   - A same-document `#frag` scrolls to the element instead of navigating.
   - Apply the same fix to the link URL in `ContextInfo`. WP2 calls `resolveUrl`.
   - Remove the `NEOLYXOS` probe paths and the relative-path filesystem probing from `parseSmartUrl` (6000-6031).
   - Accept `host:port/path`, `localhost` and IPv4 input.
8. **Mixed content and HSTS.**
   - On an https page, block http Script, Stylesheet, Fetch/XHR, Worker and Frame loads. Upgrade images and media to https.
   - Set `tab.securityState` to Secure, Mixed, Insecure or CertError. WP1 draws the lock from that state, not from the URL prefix (5266-5268).
   - Add a simple HSTS store in NXNet that parses the header on https responses, rewrites http to https in `HttpClient::send`, and persists to the profile.
9. **Certificate errors.**
   - In `SSLSocket::connect` (ssl_context.cpp:500-509), call `SSL_get_verify_result` before returning and map it to `CertVerifyResult`.
   - Carry it through `HttpResponse::certError`, `errorKind` (dns/connect/timeout/tls/offline) and `PageLoadResult`.
   - Replace the plain-text error branch (5680-5684) with generated HTML error pages through `parseWithWebCore`, with Try Again and Go Back buttons. Use the red "This connection is not private" page for certificate errors, and allow no proceed exception for HSTS hosts.
   - The error page code goes in `security_policy.cpp` as `buildErrorPageHtml(kind, url, detail)`. It replaces the unused `UI/browser/error_pages.h`.
10. **Turn TLS verification back on, and remove insecure code.**
    - Set `verify_ssl = true` in `source/platform/src/auth/zepra_auth.cpp:125` and `source/platform/auth/zepra_auth.cpp:76`.
    - Delete `createClient` (549-558).
    - Remove `NXNet/networking/resource_loader.cpp` from `networking/CMakeLists.txt:21` (or set VERIFYPEER/HOST to verify).
    - Put the `ZEPRA_LOCAL_OVERRIDES` block (724-743) behind `#ifndef NDEBUG`.
    - Add `tools/ci_security_grep.sh` that fails on `verify_ssl = false` or `VERIFYPEER, 0`.
11. **Address bar display.** `getDisplayUrl` (1094) parses the URL, strips the userinfo, and warns on URLs that contain userinfo. Show non-ASCII hosts in their `xn--` form unless the label uses a single script (use `NXNet/nxhttp/punycode.cpp`), and punycode-encode them before DNS in `HttpRequest::setUrl`.
12. **Profile permissions and build hardening.**
    - `profileDir()` is created with 0700. The atomic writers in `user_data.cpp:90-100` and `web_storage.cpp:198-213` create files with 0600.
    - Add CMake flags: `-D_FORTIFY_SOURCE=3 -fstack-protector-strong -fPIE -pie -Wl,-z,relro,-z,now` for Release builds on Linux. This is a small edit at the end of `CMakeLists.txt`, outside WP0's sources block.
13. **Script time budget.** Lower `ScriptRunGuard` `maxExecutionTime` to 3s (script_context.cpp:70-75), and cap sync XHR at 5s (fetch_bindings.cpp:666-669).

**Files owned:** `source/integration/security_policy.*`, `source/webCore/scripting/fetch_bindings.cpp`, `source/webCore/scripting/web_storage.cpp`, `source/webCore/browser/lazy_image_loader.cpp` (scheme gate lines only; WP8 owns the rest, so WP7 merges first), `source/NXNet/networking/{cookie_manager,ssl_context,http_client,http_request}.cpp`, `source/NXNet/networking/CMakeLists.txt`, both `zepra_auth.cpp` files, `source/integration/user_data.cpp` (permissions only), `tools/ci_security_grep.sh`.

**Shared hooks in zepra_browser.cpp:** `setFetchHandler`, `resolveUrl`, `followLinkAt`, `parseSmartUrl`, `getDisplayUrl`, splitting `onNavigate` into two functions, the pending-navigation and submission block, the error branch in `render()`, `createClient`, and the overrides block.

**Verify**
- Extend `test/` `NxHttpSecurityTest` with a cookie Domain/PSL/SameSite matrix and Secure-over-http rejection.
- New `test/security_policy_test.cpp`: `resolveUrl` cases (`about.html`, `../x`, `?q`, `#f`, `//cdn/x`, `/out?u=https://x`, `javascript:`, `mailto:`), the scheme gate, forbidden headers, and `getDisplayUrl` userinfo stripping.
- Manual: from an https page, `fetch('file:///etc/passwd')` rejects. `location='file:///etc'` is ignored. Check that `expired.badssl.com`, `self-signed.badssl.com` and `wrong.host.badssl.com` show the certificate page, and that `mixed-script.badssl.com` blocks the script and shows Mixed.

---

## WP8: Performance and loading feedback

**Goal:** idle CPU near zero, no full relayout on every frame, compressed and cached transfers, bounded memory, cancellable loads, a working zoom, and no memory corruption from TabSuspender.

**Tasks**

1. **TabSuspender (critical, do first).** Delete the `reinterpret_cast` block (5370-5381) right away.
   - Then give TabSuspender an id-based API (tab_suspender.{h,cpp}): `checkAllTabs(const std::vector<TabInfo{id,active,audible,lastActiveMs,downloading}>&)` plus an `onTransition(id, state)` callback.
   - In zepra_browser.cpp, DEEP_SLEEP drops `scriptContext`, `layoutRoot`, `cssEngine`, `document` and `pageContent`, and sets `pendingLoad=true` with `pendingUrl=url`.
   - Never suspend audible tabs (`Media::tabIsAudible`), tabs with PiP windows, or tabs with active downloads.
   - Time with `steadyMs()`, not frame counts. Set `tab.lastActiveMs` in `onSelectTab` (a one-line hook agreed with WP4).
2. **Gate layout.** Lay out only when `g_layoutPending` is set (5646, 5696). Set it on:
   - resize (`setResizeCallback`)
   - zoom
   - sidebar or DevTools width change
   - `pumpPageFonts`
   - `LazyImageLoader::applyImage` size arrival
   - `rebuildLayoutTreeOnce`
   - a viewport origin or width change detected from `pageFrame()`
3. **Idle and occlusion.** Add `NXRender::requestFrame()` and `windowVisible()` (nxrender.cpp:336-348, linux_x11.cpp).
   - When no frame was requested and nothing is animating (CSS animations, rAF, media playing, loading spinner, smooth scroll), block in `poll()` on the X connection fd with a timeout set to the next script timer deadline (expose `ScriptContext::nextTimerDeadline()`).
   - Wake on input, `g_asyncLoadComplete`, LazyImageLoader completion and fetch completion. Each calls `NXRender::wake()`, which writes an eventfd.
   - When the window is hidden, skip painting but run the 4Hz media and background tick.
   - On Wayland, macOS and Windows, keep the current 60Hz loop as the fallback for this release.
4. **Compression.** Default `Accept-Encoding: gzip, deflate, br` (http_client.cpp:383-385). Keep `identity` for Range and media requests. Confirm that `decodeContentEncoding` runs on the fetchPool subresource path (873-890).
5. **HTTP cache (`source/integration/http_cache_glue.{hpp,cpp}`).** Wrap `NXNet/networking/http_cache` in `httpRequest`: a 64MB memory LRU and a 256MB disk cache under the profile.
   - Honour `max-age`, `no-store`, `private` and `Expires`.
   - Revalidate with `If-None-Match`/`If-Modified-Since`, and treat 304 as a hit.
   - Bypass the cache when `cacheDisabled()` is set or on a hard reload.
   - Add `reload(bool bypassCache)`, which reloads the current entry in place without pushing history and keeps scrollY on a normal reload.
6. **Images.**
   - LazyImageLoader fetches through `httpRequest` and `fetchPool().post(host, viewport?High:Low)` (lazy_image_loader.cpp:505-520), so it gets the cache, cookies and the DevTools network panel.
   - Decoder workers: `clamp(hardware_concurrency()/2, 2, 4)` (`start(2)` at 7579).
   - Turn `textureCache_` (lazy_image_loader.cpp:320) into a 256MB LRU with refcounts and `destroyTexture` on eviction. Evict a tab's entries when the tab closes.
   - Downscale at decode time when the image is more than twice the box size.
7. **Bounded fetch and navigation threads.** Send fetch and XHR through `fetchPool()` at Normal priority and navigations at High, replacing the detached threads at 2306-2326 and 6341-6415.
   - Use the cancel token from WP0 (`tab.loadCancel`, `navigationId`). Flip it in `onCloseTab`, in `onNavigate`, on `ScriptContext` destruction and on `AbortController.abort`.
   - Drop stale results in the `render()` result loop.
   - WP7 owns the setFetchHandler lambda: WP8 replaces only the `std::thread(...).detach()` line with `fetchPool().post(...)` after WP7 merges.
8. **Loading feedback.**
   - `stopLoading()` cancels the token and clears `isLoading`. The toolbar reload/stop button (browser_panels.hpp:966-967) calls it while loading. WP3 binds Esc to it.
   - Keep painting the old layout during a load instead of the white "Loading…" screen (5679-5681).
   - Expose `loadProgress(tabId)` from `g_pageLoads` for WP1's progress line.
9. **Zoom.** `setZoom(tabId, level)` uses the steps 50/67/75/80/90/100/110/125/150/175/200/250/300, read from `tab.zoomLevel`.
   - Lay out at viewport width ÷ zoom, scale the paint transform around the content origin, and divide hit-test coordinates in `findElementAt`, `findBoxAt` and `g_linkHitBoxes`. Use one helper, `pageToCss(x,y)`, that WP2 and WP3 also call.
   - Remember zoom per host in `user_data` settings.
   - Show a "110%" pill for 1.5s, and keep it visible while zoom is not 100%. Clicking it resets zoom. WP1 draws it from `zoomPillText(tabId)`.
10. **Small per-frame savings.**
    - Remove the 4 decorative inner gradient shadows (5609-5617).
    - Reuse static scratch vectors.
    - Rebuild link hit boxes only when painting actually ran.
    - Add a `ZEPRA_LOG` level env var with `std::ios::sync_with_stdio(false)`, and put the per-request `[Browser] GET` logging behind it.
11. **Bounded rebuilds.**
    - Do at most one `relayoutDocument` per frame: remove the double `rebuildLayoutTree` (1543-1545).
    - Stop `cancelTab` image loads on rebuild. Re-point image loads by `DOMElement*`.
    - Extend `applyPaintOnlyChanges` (1744) to color and background-color changes.
    - Drop `g_tabContentCache` and stop keeping `Tab::pageContent` after parsing, as long as nothing else reads it. View-source is deferred.
12. **Stretch: F11 fullscreen.** Add `NXRender::setFullscreen` for X11 (`_NET_WM_STATE_FULLSCREEN`) and macOS (`toggleFullScreen:`), hide the topbar, and exit on Esc/F11. Leave Windows and Wayland as no-ops.

**Files owned:** `source/nxrender-cpp/nxrender.cpp`, `source/nxrender-cpp/platform/linux_x11.cpp` (wait and wake; coordinate any fullscreen stretch in the same file), `source/webCore/browser/tab_suspender.{h,cpp}`, `source/webCore/browser/lazy_image_loader.{h,cpp}` (except WP7's scheme-gate line), `source/integration/http_cache_glue.*`, `source/integration/fetch_pool.cpp`, `source/NXNet/networking/http_cache.cpp`, the `Accept-Encoding` line in `http_client.cpp` (WP7 also edits that file; different functions, WP7 merges first).

**Shared hooks in zepra_browser.cpp:** frame scheduling, the layout gates and the TabSuspender block in `render()`, the `httpRequest` body, the navigation thread in `onNavigate`, `relayoutDocument`/`rebuildLayoutTree`, the zoom lines currently in `handleKeyPress` (which move into WP3's table and call WP8's `setZoom`), and the image loader `start()`.

**Verify**
- Measure idle CPU before and after on a static page with `pidstat -p <pid> 1`. The target is under 2% (from about 100% of a core).
- Count layout calls with `ZEPRA_LOG=perf`: zero per frame when idle.
- `test/http_cache_test.cpp`: freshness, 304 revalidation, no-store.
- LRU eviction test for the texture cache.
- Manual: open github.com and go Back, and check the network panel shows cache hits. Leave 15 tabs open for 5 minutes and check stable memory, no crash, and that suspended tabs reload on click. Ctrl+= visibly zooms.

---

## Integration checklist (lead, before opening the PR)

1. `cmake --build build -j` on Linux with zero new warnings in the changed files. Run `ctest --test-dir build` (all existing tests plus the new ones listed above), `tools/check_icons.sh` and `tools/ci_security_grep.sh`.
2. Ten-minute smoke script:
   - Launch, then restore the session.
   - Type a URL with Ctrl+L.
   - Open a link in the background, middle-click a tab.
   - Right-click a link, open it in a new tab.
   - Ctrl+F, zoom.
   - A confirm dialog, a blocked popup.
   - YouTube-like `<video>` into PiP, switch tabs.
   - Mute a tab.
   - Close a tab, then Ctrl+Shift+T.
   - Visit a badssl page.
   - Leave the browser idle, check CPU.
   - `kill -9` and relaunch.
3. CI runs on the repo's existing workflows (fewfound/scalemind runners do not apply to this repo; check which runner `ketiveezepra/zeprabrowser` uses before relying on CI).

## Deferred: too large or risky for this release

- MSE/SourceBuffer, native HLS, progressive Range-based media playback. For now, show a "format not supported" message in the player.
- HTTP/2 via ALPN. TLS session resumption is a possible small win if time remains.
- A real process sandbox (`sandbox_manager.cpp` is a stub). Landlock and macOS App Sandbox, and moving image decoding into a helper process. Release notes must not claim sandboxing.
- PiP in separate always-on-top OS windows, and MPRIS / MPNowPlaying / media keys and the Media Session API.
- A permission prompt UI and real Notification, geolocation and camera support. This release ships only the fail-closed stubs.
- HTTP Basic/Digest 401/407 prompt.
- `<dialog>.showModal()`/top layer, and the element Fullscreen API for non-video elements. The native video fullscreen is reachable from the context menu.
- Tab drag-reorder, pinned tabs, multiple windows, private windows, tab overview.
- Incremental style invalidation and per-box dirty layout (beyond the gating in WP8).
- Glyph atlas text batching, stencil/SDF rounded clips, GPU backdrop blur, YUV upload.
- XInput2 smooth and horizontal touchpad scrolling, and animated smooth scroll.
- Copying image bytes to the clipboard, view-source:, Print/Save Page As (hide their labels until implemented).
- SRI checking, the full CORS preflight cache, and a public suffix list beyond the embedded minimal one.
- Settings expansion (privacy and content sections), bookmark folders and import, history grouping by date.
- Extension marketplace: this release has only the placeholder "Extensions" entry in the app menu.
