#!/usr/bin/env python3
# Copyright (c) 2026 KetiveeAI. All rights reserved.
# Licensed under KPL-2.0. See LICENSE file for details.
"""redirect_host_test.py BROWSER: a redirect cannot borrow another site's cookies
(exit 77: no Xvfb, skipped).

The URL Standard reads "http://victim\\@attacker/" as victim's path "/@attacker/".
When the cookie code and the connection read the host differently, the attacker's
server receives the victim's cookies. The victim is 127.0.0.1, the attacker localhost.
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
    victim, attacker = f"127.0.0.1:{server.port}", f"localhost:{server.port}"
    routes = server.routes
    headers, page = html(f"<script>location.href = 'http://{attacker}/lure';</script>")
    routes["/login"] = (headers + [("Set-Cookie", "session=secret; Path=/")], page)
    # The lure loads the redirect as an image (a subresource), then follows it as a page
    routes["/lure"] = html(f"""<img src="http://{attacker}/hop-image" width="9" height="9">
        <script>setTimeout(function () {{ location.href = 'http://{attacker}/hop-page'; }}, 1200);</script>""")
    for kind in ("image", "page"):
        target = f"http://{victim}\\@{attacker}/stolen-{kind}"
        routes[f"/hop-{kind}"] = lambda request, target=target: (302, [("Location", target)], "")
        routes[f"/stolen-{kind}"] = html("<script>fetch('/end');</script>")
        # Where the URL Standard says the redirect goes: a path on the victim
        routes[f"/@{attacker}/stolen-{kind}"] = html("<script>fetch('/end');</script>")
    routes["/end"] = ([("Content-Type", "text/plain")], "ok")

    with Display() as display:
        log = browse(sys.argv[1], display, f"http://{victim}/login", lambda: server.seen("/end"))

        # The same address typed or handed over by another program
        browse(sys.argv[1], display, f"http://{victim}\\@{attacker}/typed",
               lambda: any(r.path.endswith("/typed") for r in server.requests), timeout=20)

    checks = Checks()
    if not server.seen("/hop-page"):
        print(log[-3000:])
        print("FAILED: the walk stopped after", [r.path for r in server.requests])
        return 1
    leaked = [(r.path, r.headers.get("Host"), r.headers.get("Cookie")) for r in server.requests
              if r.headers.get("Host", "").startswith("localhost") and "session" in r.headers.get("Cookie", "")]
    checks.equal("the attacker's host never receives the victim's cookie", leaked, [])
    checks.equal("the redirect does not reach the attacker's host",
                 [r.path for r in server.requests if r.path.startswith("/stolen-")], [])
    checks.equal("a typed address opens the site it names",
                 {(r.path, r.host) for r in server.requests if r.path.endswith("/typed")},
                 {(f"/@{attacker}/typed", victim)})
    return 1 if checks.failed else 0


sys.exit(main())
