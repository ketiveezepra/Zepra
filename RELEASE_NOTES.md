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
  proxies, web workers and WebAssembly.
- **Media:** audio and video, also streamed by the page (Media Source). H.264, HEVC, AAC and AV1 need FFmpeg, which
  the `.deb` recommends.
- **Picture-in-picture:** point at a video and choose the pop-out button, or press Ctrl+Shift+]. The video moves to a
  small window that stays above other apps. Drag it anywhere, resize it at its edges; it plays on when you change tabs.
- **Reading:** find in page (Ctrl+F, then F3 for the next match), zoom (Ctrl and +, - or 0, remembered for each site)
  and full screen (F11).
- **Browsing:** tabs, history, bookmarks, downloads, a choice of search engines, site
  information and developer tools. Ctrl+Shift+T reopens the last closed tab.
- **Safety:** HTTPS certificates are checked, and cookies follow the current rules
  (`SameSite`, `HttpOnly`, `Secure`).
- **Recovery:** after a crash, Zepra offers to reopen your tabs.
- **Memory:** tabs you have not used for a while are unloaded and load again when you
  return. A tab with text you typed is kept.

## Tested

Checked on 22 December 2026 with 25 popular sites, each loaded three times:

- No crash in the 75 loads.
- 19 of the 25 open and can be read, among them Wikipedia (English and Hindi), GitHub, Reddit, LinkedIn,
  BBC News, Hindustan Times, Dainik Bhaskar, Flipkart, Zomato, MDN, Bing and ChatGPT's start page.
- After the browser is killed, the next start offers the open tabs again.
- One new tab uses about 145 MB of memory. Ten sites open at once use about 1.2 GB.

The full report is in [docs/test-reports](docs/test-reports/2026-12-22-release-sweep.md).

## Known limits

**Sites that refuse Zepra.** Google Search, Amazon, Stack Overflow, DuckDuckGo and IRCTC
have checks that turn away browsers they do not know. Bing is the default search engine for
this reason.

**Sites that do not work yet.** X (Twitter) stays blank. YouTube videos play for about
a minute, then stop with "Something went wrong": YouTube's servers send Zepra no more video after that.

**Sign-ins end when you close Zepra.** Cookies are kept in memory only. Signing in to
Google and Microsoft accounts has not been tested.

**Not in this version**

- WebSocket, IndexedDB, service workers, Web Crypto (`crypto.subtle`), Web Audio, WebRTC
- Notifications, location, camera and microphone
- HTTP/2 and HTTP/3
- Extensions, sync, a password manager, private windows
- Protected video (Netflix playback, for example)
- Picture-in-picture started by a page's own button (`requestPictureInPicture`)

**Smaller things**

- An invalid regular expression matches nothing instead of raising an error.
- A script can still change an array it has frozen with `Object.freeze`.

## Report a problem

Choose **Report a problem** in Zepra. It opens a GitHub issue with your version and system
filled in, and the last crash if there was one. Nothing is sent until you submit it.

You can also write one at
[github.com/ketiveezepra/Zepra/issues](https://github.com/ketiveezepra/Zepra/issues). Say
which site, what you did and what you expected.
