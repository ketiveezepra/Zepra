#!/usr/bin/env python3
# Copyright (c) 2026 KetiveeAI. All rights reserved.
# Licensed under KPL-2.0. See LICENSE file for details.
"""cookies_test.py BROWSER: cookie rules end to end (exit 77: no Xvfb, skipped).

One walk through five pages: the site (127.0.0.1) sets cookies, another site
(localhost) embeds, fetches, links to and posts to it.
"""

import shutil
import sys

sys.path.insert(0, __file__.rsplit("/", 1)[0])
from harness import Checks, Display, Server, browse, html


def main():
    if not shutil.which("Xvfb"):
        print("Xvfb is not installed: skipped")
        return 77
    server = Server()
    site, other = f"http://127.0.0.1:{server.port}", f"http://localhost:{server.port}"
    routes = server.routes

    headers, page = html(f"""<script>
        var before = document.cookie;
        document.cookie = 'hidden=stolen';
        document.cookie = 'script=1';
        document.cookie = 'gone=1'; document.cookie = 'gone=; expires=Thu, 01 Jan 1970 00:00:00 GMT';
        fetch('/same?before=' + encodeURIComponent(before) + '&after=' + encodeURIComponent(document.cookie))
          .then(function () {{ location.href = '{other}/embed'; }});
        </script>""")
    routes["/start"] = (headers + [("Set-Cookie", c) for c in (
        "hidden=server; HttpOnly", "plain=1", "strict=1; SameSite=Strict", "lax=1; SameSite=Lax",
        "secure=1; Secure", "none=1; SameSite=None", "__Host-a=1; Path=/", "wide=1; Domain=localhost")], page)
    routes["/same"] = ([("Content-Type", "text/plain")], "ok")
    routes["/embed"] = html(f"""<img src="{site}/image.png" width="10" height="10">
        <link rel="stylesheet" href="{site}/style.css"><script src="{site}/script.js"></script>
        <script>
        var next = function () {{ setTimeout(function () {{ location.href = '{site}/linked'; }}, 1500); }};
        fetch('{site}/fetched').then(next, next);
        </script>""")
    routes["/image.png"] = ([("Content-Type", "image/png"), ("Set-Cookie", "planted=1")], b"x")
    routes["/style.css"] = ([("Content-Type", "text/css")], "")
    routes["/script.js"] = ([("Content-Type", "text/javascript")], "")
    routes["/fetched"] = ([("Content-Type", "text/plain"), ("Access-Control-Allow-Origin", "*")], "ok")
    routes["/linked"] = html(f"<script>location.href = '{other}/form';</script>")
    routes["/form"] = html(f"""<form id="f" method="post" action="{site}/posted"><input name="a" value="1"></form>
        <script>document.getElementById('f').submit();</script>""")
    routes["/posted"] = html("<script>fetch('/end');</script>")
    routes["/end"] = ([("Content-Type", "text/plain")], "ok")

    with Display() as display:
        log = browse(sys.argv[1], display, site + "/start", lambda: server.seen("/end"))

    checks = Checks()
    visible = ["lax", "plain", "strict"]
    same = server.seen("/same")
    if not same or not server.seen("/end"):
        print(log[-3000:])
        print("FAILED: the walk stopped after", [r.path for r in server.requests])
        return 1
    names = lambda text: sorted(c.split("=")[0].strip() for c in text.split(";") if c.strip())
    checks.equal("document.cookie shows no HttpOnly, Secure, __Host- or foreign cookie", names(same[0].query["before"]), visible)
    checks.equal("a script sets and deletes its own cookies", names(same[0].query["after"]), sorted(visible + ["script"]))
    checks.equal("same-origin fetch sends all of them", same[0].cookies(), sorted(visible + ["hidden", "script"]))
    checks.equal("a script cannot replace an HttpOnly cookie", "hidden=server" in same[0].headers.get("Cookie", ""), True)
    for path in ("/image.png", "/style.css", "/script.js", "/fetched"):
        seen = server.seen(path)
        checks.equal(f"cross-site {path} is requested", bool(seen), True)
        checks.equal(f"cross-site {path} carries no cookie", [r.cookies() for r in seen if r.cookies()], [])
    checks.equal("a cross-site link carries the Lax cookies, not the Strict one",
                 server.seen("/linked")[0].cookies(), ["hidden", "lax", "plain", "script"])
    checks.equal("a cross-site POST carries none", server.seen("/posted")[0].cookies(), [])
    checks.equal("the site's own page gets them all again (the image planted none)",
                 server.seen("/end")[0].cookies(), sorted(visible + ["hidden", "script"]))
    return 1 if checks.failed else 0


sys.exit(main())
