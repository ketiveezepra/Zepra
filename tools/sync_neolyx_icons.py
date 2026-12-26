#!/usr/bin/env python3
"""Copies the browser's icons from the NeolyxOS icon library.

    tools/sync_neolyx_icons.py <iconlib>            copy what changed
    tools/sync_neolyx_icons.py <iconlib> --check    only report; exit 1 on a difference

resources/icons/neolyx-icons.list says which file comes from which icon. The
copies are committed, so building Zepra does not need the library.
"""
import pathlib
import re
import sys
import xml.etree.ElementTree as ET

ICONS = pathlib.Path(__file__).resolve().parent.parent / "resources" / "icons"
STAR = "neolyx-star"


def read_list():
    for number, line in enumerate((ICONS / "neolyx-icons.list").read_text().splitlines(), 1):
        fields = line.split("#")[0].split()
        if not fields:
            continue
        if len(fields) != 2 or not all(re.fullmatch(r"[a-z0-9-]+(\.svg)?", f) for f in fields):
            sys.exit(f"neolyx-icons.list:{number}: expected '<file>.svg <iconlib name>'")
        yield fields[0], fields[1]


def filled_star(svg):
    """iconlib has no filled star: its star's outer outline, without the hole"""
    outline = re.search(r'\sd="(M[^Z]*Z)', svg)
    if not outline:
        sys.exit(f"{STAR}: no outline found")
    return ('<svg width="24" height="24" viewBox="0 0 24 24" fill="none" xmlns="http://www.w3.org/2000/svg">\n'
            f'<path d="{outline.group(1)}" fill="white"/>\n</svg>\n')


def main():
    args = [a for a in sys.argv[1:] if a != "--check"]
    check = "--check" in sys.argv[1:]
    if len(args) != 1:
        sys.exit(__doc__)
    library = pathlib.Path(args[0])
    wanted = {}
    for file, name in read_list():
        source = library / f"{name}.svg"
        if not source.is_file():
            sys.exit(f"{source} is missing")
        wanted[file] = source.read_text()
        ET.fromstring(wanted[file])   # stop here on a broken SVG
        if name == STAR:
            wanted["ui-star-filled.svg"] = filled_star(wanted[file])
    changed = [f for f, svg in wanted.items() if not (ICONS / f).is_file() or (ICONS / f).read_text() != svg]
    for file in changed:
        print(("differs: " if check else "updated: ") + file)
        if not check:
            (ICONS / file).write_text(wanted[file])
    print(f"{len(wanted)} icons, {len(changed)} {'different' if check else 'updated'}")
    return 1 if check and changed else 0


if __name__ == "__main__":
    sys.exit(main())
