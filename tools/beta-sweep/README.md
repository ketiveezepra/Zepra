# Beta sweep

The yardstick for the 0.1.0 beta (`plans/pending/zepra-beta.md`, Phase 0). It loads every site on the beta
list in a real browser window on a virtual display and reports crashes, uncaught script errors, memory and
load times.

Needs: a build (`ninja -C build_ninja`), `Xvfb`, and Python 3 with Pillow. Linux only.

```bash
tools/beta-sweep/run.sh --runs 1
```

```bash
tools/beta-sweep/run.sh --memory
```

```bash
tools/beta-sweep/run.sh --soak 60
```

- **Sweep** (default): each site in `sites.txt`, `--runs N` times, each with a fresh profile (`HOME` and the XDG
  folders point at a new temporary folder). The frame at 20 s is captured (`ZEPRA_CAPTURE`) and the browser is
  stopped at 32 s. The report gives per site: crashed (a `[FATAL]` line or an unclean exit), the number of
  `Uncaught` lines, peak RSS (`VmHWM`), and first paint and load time from `ZEPRA_TRACE_LOAD`. A contact sheet
  per run shows every captured frame.
- **`--memory`**: starts on the new-tab page, opens the 10 sites marked `mem` in `sites.txt` in new tabs (by
  sending Ctrl+T, the URL and Enter through XTest, see `xkeys.py`), then closes every tab. RSS is recorded at each
  stage and compared with the beta's targets.
- **`--soak N`**: one tab (the first site, or `--soak-url`) idle for N minutes, RSS every minute.

- **`debugger-pause.sh`** (a script of its own): a page paused in DevTools' debugger is stepped, reloaded, left,
  closed and quit while another tab goes on. About a minute; needs no network.

Every mode writes `report.md` into its output folder (`--out DIR`, default a new folder under `/tmp`) and exits
1 if the browser crashed or did not start. Other options: `--bin PATH`, `--sites FILE`, `--only NAME` (sites whose name contains
NAME), `--wait SECONDS`, `--capture-ms MS`.

The script starts its own Xvfb on the first free display from `:81` and stops it when done. Dated reports are
kept in `docs/test-reports/`.
