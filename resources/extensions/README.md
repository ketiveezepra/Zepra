# Zepra packs

A pack is a folder with a `pack.zepra` file. It can change how Zepra looks (a
theme) and what web pages load and show (rules). Packs are Zepra's own format:
Chrome extensions do not work, and a pack never runs code.

## Try one

1. Open **Extensions** (`zepra://extensions`) from the sidebar or the menu.
2. Press **Load unpacked** and choose the folder, or type its path.
3. After you change a file, press **Reload** on the pack, then reload open pages.

`sample/` in this directory is a complete pack to copy. A pack stays in its own
folder: **Remove** takes it off the list and deletes nothing.

## pack.zepra

A text file (UTF-8). A line that starts with `;` is a comment. A section holds
the lines under it until the next one. If a line is wrong, the pack is not
loaded and the page says which line.

### [pack]

| Key | |
| :-- | :-- |
| `format` | `1` |
| `id` | needed: 2 to 40 small letters, digits and dashes; no two packs share one |
| `name` | needed |
| `version`, `author`, `description` | shown on the page |

### [theme]

Every key is optional. **Use theme** applies them; the user can still change
each one in Customize.

| Key | |
| :-- | :-- |
| `accent` | one color, `#RRGGBB`; darkened if white text could not be read on it |
| `backdrop` | three colors, top left to bottom right; lightened if dark text could not be read |
| `wallpaper` | a `.jpg` or `.png` in the pack, for the start screen |
| `text` | `light` or `dark`: the start screen's text on that wallpaper |
| `clock` | `digital`, `big`, `thin`, `card`, `analog`, `date`, `none` |
| `font` | `system`, `round`, `serif`, `mono`, `narrow` |
| `layout` | `classic`, `compact`, `side-tabs`, `focus` |

### [block] and [allow]

One address a line. `[block example.com]` holds only on that site's pages.

- `ads.example.com` is that host and everything under it.
- A line with `*` or a path is matched against the whole address without
  `https://`: `*/banner/*`, `cdn.example.com/ads.js`. `*` is any text.
- `[allow]` lines are exceptions, and always win.

Rules stop what a page loads (scripts, pictures, frames, requests), never the
page the user opens. A pack has at most 50,000 rules, 1,000 of them with `*` or
a path.

### [hide site]

CSS selectors of parts to hide, one a line. `[hide example.com]` covers the site
and its subdomains, `[hide *]` every site. A selector that begins with `[` needs
an `=` in it (`[data-ad="1"]`); write `*[hidden-ad]` otherwise.

### [style site]

`file = name.css` adds a style sheet of the pack to the site.

## What a pack may not do

- No scripts, and no access to pages, cookies, history or passwords.
- Its CSS may not load anything: `url()`, `@import` and backslashes are refused,
  so a style cannot send out what is on a page.
- Its files must be inside its folder; paths with `..` and links that lead out
  are refused.
- Only the buttons on `zepra://extensions` load, change or remove packs. A web
  page cannot.
- NeolyxOS Rescue loads no packs.
