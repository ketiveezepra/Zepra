# Beta sweep: first full report (2026-12-13)

The first run of `tools/beta-sweep/run.sh` over the 25-site beta list (`plans/pending/zepra-beta.md`), on this
branch's base `492fb33b` (code as on `main` at `2d147ced`), **Debug build**, on a virtual display (Xvfb, 1440×900).
Each site was loaded once with a fresh profile; the frame was captured at 20 s and the browser stopped at 32 s.
Memory figures are from a Debug build and will be lower in Release, but the shape (growth per tab, nothing given
back on close) is the finding.

## Summary

- **2 crashes in 25 loads: IRCTC and Netflix**, both SIGSEGV. Amazon.in, which crashed in the 12-site check,
  loaded without a crash in 6 runs today (it may depend on which page variant Amazon serves).
- **Bot checks:** Google ("unusual traffic"), Stack Overflow (Cloudflare never finishes) and DuckDuckGo (pick the
  ducks) as before. Step 2.1 (User-Agent) is next for these.
- **Not usable yet (from the contact sheet):** Reddit prints `Symbol(lit-noChange)`/`Symbol(lit-nothing)`
  everywhere; MDN's article column is a few words wide; Flipkart shows "Something is not right"; Gmail's sign-in
  page is blank; Outlook's sign-in shows "Nothing Found"; ChatGPT stays on "Loading…"; X's landing page renders
  in part (huge logo, clipped headline).
- **Good or close:** both Wikipedias, GitHub, Bing (header still off), Hacker News, YouTube's shell, Amazon.in,
  BBC News, Hindustan Times, Dainik Bhaskar, LinkedIn, Zomato and the new-tab page.
- **Memory is far over every target:** the new-tab page alone is 159 MB, 10 sites in tabs reach 5.1 GB, and
  closing them all *raises* RSS to 5.7 GB: nothing is given back. BBC News (3.0 GB) and Hindustan Times (2.7 GB)
  are the heaviest single pages.
- **Load times:** every page that loads paints its first content within 3 s apart from Netflix; window `load`
  comes after 10 s on YouTube, Amazon.in, Reddit, Flipkart and Dainik Bhaskar, and never within 32 s on IRCTC,
  Hindustan Times and ChatGPT.

## Sites

| # | Site | Crashed | Uncaught | Peak RSS (MB) | First paint (s) | Load (s) | Notes |
| --: | :-- | :-- | --: | --: | --: | --: | :-- |
| 1 | [Wikipedia (en)](https://en.wikipedia.org/wiki/Web_browser) | no | 0 | 338 | 1.0 | 4.0 |  |
| 2 | [Wikipedia (hi)](https://hi.wikipedia.org/wiki/%E0%A4%B5%E0%A5%87%E0%A4%AC_%E0%A4%AC%E0%A5%8D%E0%A4%B0%E0%A4%BE%E0%A4%89%E0%A4%9C%E0%A4%BC%E0%A4%B0) | no | 0 | 377 | 1.1 | 3.1 |  |
| 3 | [GitHub](https://github.com/ketiveezepra/Zepra) | no | 0 | 887 | 1.4 | 8.4 |  |
| 4 | [Bing](https://www.bing.com/search?q=web+browser) | no | 1 | 285 | 1.2 | 1.9 |  |
| 5 | [Hacker News](https://news.ycombinator.com/) | no | 0 | 245 | 1.5 | 1.8 |  |
| 6 | [YouTube](https://www.youtube.com/) | no | 0 | 1706 | 2.7 | 14.5 |  |
| 7 | [Google search](https://www.google.com/search?q=web+browser) | no | 0 | 237 | 0.8 | 0.0 |  |
| 8 | [Stack Overflow](https://stackoverflow.com/questions) | no | 0 | 230 | 0.3 | 1.2 |  |
| 9 | [MDN](https://developer.mozilla.org/en-US/docs/Web/HTML) | no | 0 | 331 | 0.4 | 3.1 |  |
| 10 | [Amazon.in](https://www.amazon.in/) | no | 1 | 741 | 1.8 | 13.1 |  |
| 11 | [Reddit](https://www.reddit.com/r/programming/) | no | 0 | 993 | 1.5 | 13.4 |  |
| 12 | [DuckDuckGo](https://html.duckduckgo.com/html/?q=web+browser) | no | 0 | 315 | 0.9 | 0.9 |  |
| 13 | [BBC News](https://www.bbc.com/news) | no | 0 | 2961 | 1.2 | 4.8 |  |
| 14 | [Flipkart](https://www.flipkart.com/) | no | 1 | 932 | 1.6 | 19.9 |  |
| 15 | [IRCTC](https://www.irctc.co.in/nget/train-search) | **yes (1/1)** | 4 | 551 | 0.5 | – | SIGSEGV; no frame |
| 16 | [Hindustan Times](https://www.hindustantimes.com/) | no | 4 | 2729 | 1.3 | – |  |
| 17 | [Dainik Bhaskar](https://www.bhaskar.com/) | no | 0 | 1850 | 1.7 | 11.5 |  |
| 18 | [Gmail sign-in](https://accounts.google.com/ServiceLogin?service=mail) | no | 0 | 187 | 2.1 | 2.2 |  |
| 19 | [X](https://x.com/) | no | 0 | 525 | 0.7 | 4.0 |  |
| 20 | [LinkedIn](https://www.linkedin.com/) | no | 0 | 235 | 0.6 | 2.4 |  |
| 21 | [Outlook sign-in](https://login.live.com/) | no | 0 | 177 | 0.6 | 1.1 |  |
| 22 | [ChatGPT](https://chatgpt.com/) | no | 0 | 510 | 0.6 | – |  |
| 23 | [Netflix](https://www.netflix.com/in/) | **yes (1/1)** | 0 | 391 | 6.1 | – | SIGSEGV; no frame |
| 24 | [Zomato](https://www.zomato.com/) | no | 0 | 428 | 0.4 | 1.1 |  |
| 25 | [New tab](zepra://start) | no | 0 | 161 | – | – |  |

Uncaught: `Uncaught` lines in the log. Peak RSS: `VmHWM`. First paint and window load: from the last navigation's
`ZEPRA_TRACE_LOAD` marks; – when the mark never came within 32 s. Google's "load" is the `/sorry` page.

![Contact sheet: each site's frame at 20 s](2026-12-13-beta-sweep-sheet.png)

## Memory (`run.sh --memory`)

The new-tab page, then the 10 sites marked `mem` in `sites.txt` opened one by one in new tabs (15 s each), then
every tab closed (closing the last opens a fresh new-tab page).

| Stage | Site | RSS (MB) |
| :-- | :-- | --: |
| 1 idle new tab | New tab | 159 |
| tab 1 open | Wikipedia (en) | 342 |
| tab 2 open | Wikipedia (hi) | 507 |
| tab 3 open | GitHub | 841 |
| tab 4 open | Bing | 985 |
| tab 5 open | Hacker News | 1066 |
| tab 6 open | YouTube | 1738 |
| tab 7 open | Stack Overflow | 1713 |
| tab 8 open | MDN | 1840 |
| tab 9 open | Reddit | 2584 |
| tab 10 open | BBC News | 3784 |
| all 10 sites open | - | 5093 |
| tabs closed (+30 s) | New tab | 5700 |

| Target | MB | Goal | Result |
| :-- | --: | --: | :-- |
| One idle tab (new-tab page) | 159 | < 80 | **not met** |
| 10 sites open | 5093 | < 300 | **not met** |
| After closing them | 5700 | < 100 | **not met** |


## Idle soak

`run.sh --soak 60` on English Wikipedia: added to this report when the hour is up.

## What this changes in the plan

- Step 1.1 becomes the IRCTC and Netflix crashes (Amazon.in kept on watch: it is in every sweep).
- Phase 2 gains Flipkart, Gmail sign-in, Outlook sign-in, ChatGPT and X (Step 2.5).
- Memory needs its own work before exit criterion 3 can be met: tabs keep everything after they close.
