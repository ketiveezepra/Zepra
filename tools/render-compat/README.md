# render-compat: Zepra's rendering next to Chrome's

`compare.py` loads each page in `cases/` in Zepra and in Chrome, on the same virtual display, and
compares them case by case. It checks layout (each marked element's box) and paint (the case's
pixels). The work on making Zepra load any page is measured with it: a fix counts when its cases
match Chrome.

```sh
tools/render-compat/compare.py                     # every case; report in a new temp folder
tools/render-compat/compare.py --only paint        # one page of cases (cases/paint.html)
tools/render-compat/compare.py --case grid-areas   # cases whose name contains this
tools/render-compat/compare.py --out DIR           # report.md and the failure images go in DIR
tools/render-compat/compare.py --update-baseline   # after a full run: record what matches now
tools/render-compat/compare.py --offscreen         # Zepra's window with Zepra without one
```

It needs a built `build_ninja/bin/zepra_browser` (or `--bin PATH`), `google-chrome` or
`chromium` (or `--chrome PATH`), `Xvfb` and Python's Pillow. `--offscreen` needs no Chrome, but
Mesa's EGL (Ubuntu: `libegl1`, `libegl-mesa0`, `libgl1-mesa-dri`).

## What it compares

- **Geometry.** `harness.js` lays the page's cases out on a 4-column board of 340 × 180 px cells
  and reports the box of every element marked `data-m`, relative to its case. Zepra must match
  Chrome within 1 px, or 3 px on `text` pages, where glyph metrics differ slightly.
- **Pixels.** Each case's cell is cropped from both frames. A pixel counts as different when a
  channel is more than 48 off. A case passes when under 1.2 % of its pixels differ (6 % on `text`
  pages, because the two rasterise glyphs differently).
- **Stray pixels** (`text` pages). 6 % of a case is 3,672 pixels, so a missing bullet or underline
  would pass. Both crops are also blurred by 1.5 px, which evens out the antialiasing, and a pixel is
  stray when nothing within 2 px of it in the other frame has its colour (48 a channel). A case
  passes with at most 34 of them: one missing 5 px bullet leaves 37, and the worst good case, which
  has an Arabic fallback font of its own, 31. They are red in the failing case's picture.

For every failing case, `NAME.png` shows Zepra | Chrome | the differing pixels, and `report.md`
lists what was off: `#2 [x, y, w, h] want [x, y, w, h]` names the second marked element.

## The window and offscreen painting

`--offscreen` loads each page in Zepra twice, in its window under Xvfb and with no window or display
(`ZEPRA_OFFSCREEN`, a test hook: see `source/nxrender-cpp/platform/linux_offscreen_platform.h`), and
compares the two. It shows that a page painted offscreen looks like one in the window.

- **The tolerance is zero.** Both sides draw with the same software renderer (Mesa's llvmpipe) and the
  same kind of OpenGL context, so not even rounding differs: all cases were equal to the last pixel
  when this mode was made. The whole frame counts, the browser's own interface included, and the reported
  geometry too.
- It has no baseline: any difference makes it exit with status 1. `PAGE-window.png`,
  `PAGE-offscreen.png` and `PAGE-difference.png` then show the frames.
- It says nothing about a window drawn by a graphics card, which rounds in its own way.

## The baseline

`baseline.txt` lists the cases that match Chrome. A run exits with status 1 when one of them stops
matching. Run `--update-baseline` after a full run that made more cases pass, and commit the
change with the fix.

## Adding a case

Add a `<div class="case" data-case="name">` to the page for its area (`css-parsing`, `flex-grid`,
`layout`, `tables`, `paint`, `effects`, `webgl`, `large`, `patterns`, `text`). Mark each element whose box matters with `data-m`. Add
`data-cs="prop,prop"` to also report computed values. Keep each case inside its 340 × 180 px cell
and use fonts both browsers have (`base.css` sets the defaults). A case that only checks paint
needs no `data-m`. The cases of
`large.html` lie 20,000 px down a long page. What a case draws must be finished at the load event and
never change after it, or `--offscreen` compares two different moments.
