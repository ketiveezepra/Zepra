# The start page (`zepra://start`)

Every new tab opens `zepra://start`. It is an ordinary HTML page that goes through
the same parse → style → layout path as any web page; only the tab strip,
address bar and sidebar around it are native.

## Where its files come from

Each file the page asks for (`index.html`, `style.css`, `theme.css`, images) is
looked up in two directories, and the first one that has it wins:

1. the user's start directory
   - Windows: `%APPDATA%\Zepra\start\`
   - Linux: `$XDG_CONFIG_HOME/zepra/start/`, or `~/.config/zepra/start/`
   - macOS: `~/Library/Application Support/Zepra/start/`
2. this directory, `resources/start/`

Relative URLs in the page resolve against these directories, so `img/logo.svg`
is the user's copy if there is one and this one otherwise, and
`../icons/zepra.svg` reaches the browser's `resources/icons/`. If neither
directory has `index.html`, the browser uses the copy built into
`UI/browser/start_page.h`.

Press F5 on the start page to reload it after editing a file.

## What the browser adds

When it serves the page, the browser fills in what it knows about the user:

- `<!--zepra:sections-->` in `index.html` is replaced by a "Reopen last session"
  link (when there is a session to reopen) and the **Favorites** (bookmarks) and
  **Frequently Visited** (the most visited sites in history) tile grids. A page
  without the marker gets them at the end of `<body>`. The classes are listed at
  the top of `style.css`.
- `<!--zepra:clock-->` is replaced by the clock chosen in **Customize** (digital,
  big, thin, card, analog, date or none). A page without the marker gets it at
  the top of `<body>`. Its classes start with `zc-`.
- The wallpaper and the font chosen in Customize are added as a `<style>` at the
  end of `<head>`, so they win over `style.css` and `theme.css`. With the
  "Plain" wallpaper the page keeps its own background.
- `zepra://wallpaper/<name>` is the chosen picture. Only the start page can load
  it. The built-in ones are in `wallpapers/`, drawn by `tools/make_wallpapers.py`.
- `window.__zepra` holds the same data for scripts, set in `<head>`:
  `{favorites:[{url,title,host}], frequent:[...], canRestore, restoreTabs, afterCrash}`.
- `zepra://favicon/<host>` is the site's icon as the browser keeps it (32x32
  PNG). Only the start page can load these addresses.

## Theming

Put a `theme.css` in your start directory. The built-in `index.html` links
`style.css` and then `theme.css`, so your rules override the built-in ones.
`theme.css` in this directory is empty and only documents this.

Colors are plain values in `style.css`, not CSS custom properties: the style
engine does not resolve `var()` yet (it uses a `var()` fallback value and
ignores the property), so a theme overrides selectors directly:

```css
body { background: linear-gradient(to bottom, #1E1B2E, #0B0A12); color: #EDEAF5; }
.search-pill { background: #2A2640; }
.search-input { background: #2A2640; color: #EDEAF5; }
```

Images can be themed the same way: a user `img/send.svg` replaces the built-in one.

## Replacing the page

Put a full `index.html` in your start directory. It can still link the built-in
`style.css` and `theme.css` and use the built-in images by relative URL.

## What the renderer handles today

Write start pages, themes included, for what the renderer lays out correctly now:

- Gradients: `linear-gradient` with two color stops, drawn top to bottom. The angle
  is ignored, and three or more stops come out as vertical strips.
- Column flex `body` with `justify-content: center` centres vertically.
  `align-items: center` does not centre horizontally: use `margin: 0 auto` on a
  fixed-width box, or a flex row with `justify-content: center`.
- In a flex row, `align-items: center` does not centre items vertically: use padding.
- `<img>` only paints inside a flex container. An SVG without `width`/`height`
  attributes is sized as in other browsers (its `viewBox` ratio fitted into
  300x150), so give such icons a CSS size (see `.pill-icon`).
- `::placeholder` styles and `text-align` inside an `<input>` are not applied.
- Scripts run in a per-page VM, but `Promise.then` callbacks never run (see TODO.md).

## Packs

A Zepra pack (`zepra://extensions`) can bring a wallpaper, a clock and a font for
this page; its format is in `resources/extensions/README.md`. Packs do not write
to the start directory: anything there is a local file the user put there.
The page loads with the same privileges as a local `file://` page, so only
install start pages you trust.
