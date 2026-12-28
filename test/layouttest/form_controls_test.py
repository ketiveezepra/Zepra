#!/usr/bin/env python3
# Copyright (c) 2026 KetiveeAI. All rights reserved.
# Licensed under KPL-2.0. See LICENSE file for details.
"""form_controls_test.py BROWSER: where form controls stand (exit 77: no Xvfb, skipped).

Fields, selects and text areas are flex and grid items, float, and have
margins and limits like any box. The expected numbers (left edge, width) are
Chrome's.
"""

import shutil
import sys

sys.path.insert(0, __file__.rsplit("/", 2)[0] + "/securitytest")
from harness import Checks, Display, Server, browse, html

PAGE = """<style>*{box-sizing:border-box}body{margin:0}
.r{display:flex;width:600px;gap:8px}.g{display:grid;grid-template-columns:100px 1fr;width:600px}.w{width:600px}.b{width:50px}
input,select,textarea{border:1px solid #888;padding:4px}</style>
<div class=r><input id=grows style="flex:1"><button class=b>x</button></div>
<div class=r><input id=search type=search style="flex:1 1 0%;min-width:0"><button class=b>x</button></div>
<div class=r><textarea id=area style="flex:1"></textarea><button class=b>x</button></div>
<div class=r><select id=select style="flex:1"><option>one</select><button class=b>x</button></div>
<div class=r><input id=pushed style="margin-left:auto;width:200px"></div>
<div class=r style="width:150px"><input id=shrinks style="flex:1;min-width:0"><button class=b>x</button></div>
<div class=g><span>l</span><input id=cell></div>
<div class=g><input id=spans style="grid-column:1 / 3"></div>
<div class=w><input id=least style="width:50%;min-width:400px"></div>
<div class=w><select id=wide style="width:100%"><option>one</select></div>
<div class=w><input id=centred style="display:block;width:100px;margin:0 auto"></div>
<div class=w style="overflow:hidden"><input id=floats style="float:right;width:120px"></div>
<script>onload = function () {
  var q = [].map.call(document.querySelectorAll('[id]'), function (e) {
    var r = e.getBoundingClientRect(); return e.id + '=' + Math.round(r.left) + ',' + Math.round(r.width); });
  fetch('/end?' + q.join('&'));
};</script>"""

EXPECTED = {"grows": "0,542", "search": "0,542", "area": "0,542", "select": "0,542", "pushed": "400,200",
            "shrinks": "0,92", "cell": "100,500", "spans": "0,600", "least": "0,400", "wide": "0,600",
            "centred": "250,100", "floats": "480,120"}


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
