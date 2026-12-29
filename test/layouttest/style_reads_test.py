#!/usr/bin/env python3
# Copyright (c) 2026 KetiveeAI. All rights reserved.
# Licensed under KPL-2.0. See LICENSE file for details.
"""style_reads_test.py BROWSER: a script that reads a style makes it the one
that transitions and animations start from (exit 77: no Xvfb, skipped).

CSS Transitions 1 section 3: getComputedStyle(e).opacity between two changes
is what pages use to fade an element in, and reading animationName to start an
animation again.
"""

import shutil
import sys

sys.path.insert(0, __file__.rsplit("/", 2)[0] + "/securitytest")
from harness import Checks, Display, Server, browse, html

PAGE = """<style>@keyframes shake{from{left:0}to{left:9px}}.shake{animation:shake 5s}
#fade,#wide,#none{transition:opacity .2s,width .2s}#fade{opacity:0}#wide{width:20px}</style>
<div id=none>c</div><div id=again class=shake>d</div>
<script>
var log = {}, starts = 0;
['transitionrun', 'transitionend'].forEach(function (type) {
  document.addEventListener(type, function (e) { var k = e.target.id + e.propertyName + type.slice(10); log[k] = (log[k] || 0) + 1; });
});
document.addEventListener('animationstart', function () { starts++; });
function id(x) { return document.getElementById(x); }
onload = function () { setTimeout(function () {
  function add(x) { var e = document.createElement('div'); e.id = x; document.body.appendChild(e); return e; }
  // New elements have no style to start from but the one that is read here
  var fade = add('fade'), wide = add('wide'), none = id('none'), again = id('again');
  getComputedStyle(fade).opacity; fade.style.opacity = 1;
  var first = +getComputedStyle(fade).opacity < 0.5;
  getComputedStyle(wide).color; wide.style.width = '80px';
  none.style.opacity = 0.5; none.style.opacity = '';   // not read between: nothing changed
  again.classList.remove('shake'); getComputedStyle(again).animationName; again.classList.add('shake');
  setTimeout(function () {
    fetch('/end?first=' + first + '&faderun=' + log.fadeopacityrun + '&fadeend=' + log.fadeopacityend +
          '&widerun=' + log.widewidthrun + '&wideend=' + log.widewidthend + '&none=' + log.noneopacityrun + '&starts=' + starts);
  }, 1500);
}, 300); };</script>"""

EXPECTED = {"first": "true", "faderun": "1", "fadeend": "1", "widerun": "1", "wideend": "1", "none": "undefined",
            "starts": "2"}


def main():
    if not shutil.which("Xvfb"):
        print("Xvfb is not installed: skipped")
        return 77
    server = Server()
    server.routes["/"] = html(PAGE)
    server.routes["/end"] = ([("Content-Type", "text/plain")], "ok")
    with Display() as display:
        log = browse(sys.argv[1], display, f"http://127.0.0.1:{server.port}/", lambda: server.seen("/end"))
    seen = server.seen("/end")
    if not seen:
        print(log[-3000:])
        print("FAILED: the page did not report")
        return 1
    checks = Checks()
    for name, want in EXPECTED.items():
        checks.equal(name, seen[0].query.get(name), want)
    return 1 if checks.failed else 0


if __name__ == "__main__":
    sys.exit(main())
