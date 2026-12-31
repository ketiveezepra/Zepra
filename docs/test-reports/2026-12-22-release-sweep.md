# Release sweep (2026-12-22)

The exit checks of `plans/pending/zepra-beta.md` for 0.1.0-beta, on a **Release build** and a virtual display
(1440×900, software graphics). The three runs, the times and the peaks below are from the build of `3658d496`.
The build with every change was then checked again: one more pass over the 25 sites, memory, crash recovery, tab
unloading and the test suites.

## Exit criteria

| # | Criterion | Result |
| --: | :-- | :-- |
| 1 | No crash, 25 sites, 3 runs | **Met**: 75 loads, no crash; 25 more on the last build, no crash |
| 2 | Sites usable | 19 of 25 open and can be read. 5 turn Zepra away; X is blank. Signing in was not tried anywhere |
| 3 | 10 sites open under 300 MB | **Not met**: 1,157 to 1,218 MB (3,265 MB when the plan last measured it) |
| 3 | After closing them, about 260 MB | **Not met**: 276 MB on the last build, 313 to 328 MB on earlier ones that day. About 100 MB is library files |
| 4 | Idle for an hour, under 5 % growth | **Met**: -2.1 % (245 to 240 MB) on the build of `6e8f1cf7`; between 235 and 259 MB all hour. Repeated on `2c186889`: no growth, never above 260 MB, 177 MB at the end (why it fell was not checked) |
| 5 | Crash recovery | **Met**: all checks of `crash-recovery.sh` |
| 6 | Packages install and start on a clean system | **Met**: the .deb on Ubuntu 24.04 and Debian 13, the AppImage on Ubuntu 24.04 |

One idle new tab uses 145 MB.

## Sites

Times are the median of the three runs. "Load" is the window's `load` event; "-" means it did not come.

| Site | Crashes | Peak memory (MB) | First paint (s) | Load (s) | What the page shows |
| :-- | :-- | --: | --: | --: | :-- |
| New tab | 0 of 3 | 146 | - | - | Good |
| Wikipedia (en) | 0 of 3 | 258 | 0.9 | 2.5 | Good |
| Wikipedia (hi) | 0 of 3 | 297 | 1.3 | 2.5 | Good |
| GitHub | 0 of 3 | 429 | 0.8 | 2.1 | Good |
| Bing | 0 of 3 | 235 | 2.3 | 2.5 | Good; its results are off topic here, and the same with curl and a Firefox User-Agent |
| Hacker News | 0 of 3 | 185 | 1.6 | 1.8 | Good |
| YouTube | 0 of 3 | 494 | 1.7 | 4.5 | Good; videos do not play (no Media Source) |
| Google search | 0 of 3 | 190 | 1.2 | 0.0 | "Unusual traffic" page |
| Stack Overflow | 0 of 3 | 184 | 0.3 | 0.7 | Cloudflare check never finishes |
| DuckDuckGo | 0 of 3 | 277 | 0.6 | 0.6 | Bot check (pick the ducks) |
| MDN | 0 of 3 | 239 | 0.4 | 0.7 | Good |
| Amazon.in | 0 of 3 | 1202 | 0.7 | 0.4 | Bot check ("Continue shopping") |
| Reddit | 0 of 3 | 404 | 1.4 | 4.6 | Good; an empty red banner at the top |
| BBC News | 0 of 3 | 441 | 0.4 | 2.9 | Good; blank ad space at the top |
| LinkedIn | 0 of 3 | 701 | 1.5 | 2.6 | Good; large gaps between sections |
| Hindustan Times | 0 of 3 | 511 | 0.5 | 13.3 | Good |
| Dainik Bhaskar | 0 of 3 | 506 | 0.8 | 3.3 | Good |
| IRCTC | 0 of 3 | 136 | - | - | Refuses the connection (curl too) |
| Flipkart | 0 of 3 | 672 | 0.8 | 8.3 | Good; the top menu overlaps |
| Zomato | 0 of 3 | 447 | 0.3 | 0.3 | Good |
| Gmail sign-in | 0 of 3 | 305 | 2.2 | 6.2 | Form shown; signing in not tried |
| Outlook sign-in | 0 of 3 | 512 | 0.5 | 4.1 | Form shown; signing in not tried |
| Netflix | 0 of 3 | 501 | 2.4 | 8.4 | Landing page good; playback needs DRM |
| ChatGPT | 0 of 3 | 220 | 0.4 | 0.7 | Start page shown; chatting not tried |
| X | 0 of 3 | 156 | 0.8 | 1.5 | **Blank page** |

## Engine

- test262: 24,782 of 46,832 pass (52.9 %), up from 24,416. No crash.
- The project's own tests: 1,171 of 1,171 pass; 2 more need the internet and are off by default.

## Found and fixed during this sweep

- Closures made in a `for (let ...)` loop all saw the last value.
- `yield*` acted as `yield`; `return()` on a generator skipped `finally`; `for...of` never closed its iterator.
- A proxy on an object's prototype chain was ignored, and `push`, `sort` and the like did nothing on a proxied array.
- The browser crashed while closing when the display went away, as it does when the user logs out.
- The package check, which the release workflow runs too, called an `xdotool` command Ubuntu 24.04 does not have, so
  the release would have stopped before publishing.
- The crash recovery check could fail by itself when its virtual display reset between two connections.
- The package build stopped: `libjson-c-dev` was missing from `installer/linux/build-deps.txt`.

With the first three, YouTube's search and video pages render.

## Still open

- Memory, above.
- Pauses while memory is cleaned up: with ten sites open the longest was 266 ms (goal: 99 % under 50 ms). The frequent
  small ones stay under 36 ms; the full ones do not.
- YouTube: a video plays for about a minute, then the player gives up. See below.
- Cookies are not saved to disk, so closing Zepra signs the user out.
- `Object.freeze` does not protect an array's elements.
- X: blank page, a script error (unterminated template literal).

## Added after this sweep

Find in page, page zoom, full screen, picture-in-picture and Media Source streaming were added on the same day, after
the figures above were taken.

- Find in page, zoom and full screen: checked in the browser, full screen with and without a window manager (Openbox).
- Picture-in-picture: the window stays above other windows, moves, resizes and keeps its shape. A local stream with only
  6 s buffered played on for 35 s with its tab in the background, without a stall. Checked on X11 with Openbox; not on a
  GNOME or Wayland desktop.
- YouTube: one public video (Big Buck Bunny) was played, popped out and in the page. Both times about 60 s of video
  arrived. After that each reply of YouTube's media server was about 130 bytes with no media in it, and the player stopped
  when its buffer ran out. YouTube's integrity script had run by then, so the likely reason is that the server does not
  recognise the browser. Zepra does not try to get around that check.
  Checked again on 2026-12-31: still so. The server's replies say "check pending" from the first one and "check required"
  after 60 s of video. Chrome sending Zepra's User-Agent plays on, so it is not the name that is refused.
- All 25 sites, loaded once more with these features: no crash. Two sites answered differently from the runs above: Bing
  showed a challenge page ("One last step") for the search, and Amazon.in opened. The many automated loads from one
  address that day may have caused the first.
- AddressSanitizer and UBSan: the media, page binding, worker and network suites and the native recursion tests pass
  with no memory error. UBSan names one signed shift in the bundled stb_vorbis decoder.
