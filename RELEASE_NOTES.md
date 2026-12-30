# Zepra Browser 0.1.0-beta

The first version of Zepra: a web browser for Linux with its own engine. It is not built
on Chromium, Firefox or WebKit.

**Build:** Linux, x86-64. Windows and macOS packages come later.
**License:** KetiveeAI Public License (KPL-2.0), see [LICENSE.md](LICENSE.md)

> **Before you start.** Zepra is new. It does not isolate sites from each other in separate
> processes, and nobody outside the project has audited it. Keep another browser for
> banking, health, work accounts and anything else you could not afford to lose.

## Install

Works on Ubuntu 24.04, Debian 13 and newer systems.

**Ubuntu and Debian**

```bash
sudo apt install ./zepra-browser_0.1.0-beta_amd64.deb
```

**Other distributions**

```bash
chmod +x ZepraBrowser-0.1.0-beta-x86_64.AppImage
```

```bash
./ZepraBrowser-0.1.0-beta-x86_64.AppImage
```

`SHA256SUMS`, next to the downloads, lets you check them with `sha256sum -c SHA256SUMS`.

## What works

- **Pages:** HTML, CSS (flexbox, grid, custom properties, media queries, web fonts), SVG,
  2D canvas, shadow DOM and custom elements, and text in Indian and other scripts.
- **JavaScript:** Zepra's own engine, with modules, classes, async functions, generators,
  proxies and web workers. It passes 88 % of test262, the language standard's own tests.
- **Web apps:** WebSocket, IndexedDB, Web Crypto, iframes, and WebGL 1 and 2.
- **Media:** audio and video, also streamed by the page (Media Source). MP3, FLAC, Vorbis and WAV need nothing extra.
  H.264, HEVC, AV1, VP8, VP9, AAC and Opus need FFmpeg, which the `.deb` recommends.
- **Picture-in-picture:** point at a video and choose the pop-out button, press Ctrl+Shift+], or use the page's own button. The video moves to a
  small window that stays above other apps. Drag it anywhere, resize it at its edges; it plays on when you change tabs.
- **Reading:** find in page (Ctrl+F, then F3 for the next match), zoom (Ctrl and +, - or 0, remembered for each site)
  and full screen (F11).
- **Browsing:** tabs, history, bookmarks, downloads, a choice of search engines, site
  information and developer tools. Ctrl+Shift+T reopens the last closed tab.
- **Safety:** HTTPS certificates are checked, and cookies follow the current rules
  (`SameSite`, `HttpOnly`, `Secure`).
- **Recovery:** after a crash, Zepra offers to reopen your tabs.
- **Sign-ins:** cookies that a site sets to last are kept when you close Zepra.
- **Memory:** tabs you have not used for a while are unloaded and load again when you
  return. A tab with text you typed is kept.

## Tested

Checked on 30 December 2026 with 24 popular sites and the new tab page, each loaded three times:

- No crash in the 75 loads.
- 19 of the 25 open and can be read or show their sign-in form, among them Wikipedia (English), GitHub, Reddit,
  LinkedIn, BBC News, Hindustan Times, Dainik Bhaskar, Flipkart, Zomato, MDN, Bing, X and ChatGPT's start page.
- One new tab uses about 160 MB of memory. Ten sites open at once use about 1 GB when the tabs in the
  background are unloaded, and about 2.2 GB while all ten are loaded.

The full report is in [docs/test-reports](docs/test-reports/2026-12-30-release-check.md).

## Known limits

**Sites that refuse Zepra.** Google Search, Stack Overflow and DuckDuckGo have checks that turn
away browsers they do not know. Amazon and Wikipedia sometimes do the same, and IRCTC did not
answer. Bing is the default search engine for this reason.

**YouTube.** When we last checked, on 22 December, videos played for about a minute, then stopped
with "Something went wrong": YouTube's servers sent Zepra no more video after that.

**Signing in.** Signing in to Google, Microsoft and X accounts has not been tested. Saved
cookies are not encrypted; only your own Linux user can read the file.

**Not in this version**

- WebAssembly, WebGPU, service workers, Web Audio, WebRTC
- Notifications, location, camera and microphone
- HTTP/2 and HTTP/3
- Chrome extensions, sync, a password manager, private windows
- Protected video (Netflix playback, for example)

**Memory.** Zepra uses more memory than we want, and does not give all of it back when you close
a heavy page.

**Speed.** Scripts run without a just-in-time compiler, so heavy pages are slower than in other
browsers. While they load, the window can stop responding for a second or so; on Flipkart for
almost three.

## Report a problem

Choose **Report a problem** in Zepra. It opens a GitHub issue with your version and system
filled in, and the last crash if there was one. Nothing is sent until you submit it.

You can also write one at
[github.com/ketiveezepra/Zepra/issues](https://github.com/ketiveezepra/Zepra/issues). Say
which site, what you did and what you expected.
