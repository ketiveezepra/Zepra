#!/usr/bin/env python3
# Copyright (c) 2026 KetiveeAI. All rights reserved.
# Licensed under KPL-2.0. See LICENSE file for details.
"""tab_sandbox_test.py BROWSER: a page in a tab whose answer has
`Content-Security-Policy: sandbox` (exit 77: no Xvfb, skipped).

/set has no such header: it leaves data and a cookie, then goes to the page
under test. What that page reports, and what the server saw, decides. The
walks that need a click are left out without libXtst.
"""

import ctypes
import json
import os
import shutil
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(HERE)), "tools", "beta-sweep"))
from harness import Checks, Display, Server, browse, html, png

BROWSER = sys.argv[1]
OK = ([("Content-Type", "text/plain")], "ok")

SCRIPT = """<script>
    function nameOf(f) { try { return String(f()); } catch (e) { return e.name; } }
    function tell(path, what) { fetch(path, {method: 'POST', mode: 'no-cors', body: JSON.stringify(what)}); }
    // What the document has of the site that served it
    function look(then) {
        var out = {origin: self.origin, cookie: nameOf(function () { return document.cookie; })};
        ['localStorage', 'sessionStorage'].forEach(function (name) {
            out[name] = nameOf(function () { return window[name].getItem('k'); }); });
        out.indexedDB = nameOf(function () { indexedDB.open('d'); return 'opened'; });
        fetch('SITE/secret').then(function (r) { return r.text(); }).catch(function () { return 'refused'; })
            .then(function (secret) { out.secret = secret; then(out); });
    }
</script>"""
OPEN = {"cookie": "c=1", "localStorage": "l", "sessionStorage": "s", "indexedDB": "opened", "secret": "secret"}
SHUT = {"origin": "null", "cookie": "SecurityError", "localStorage": "SecurityError", "sessionStorage": "SecurityError",
        "indexedDB": "SecurityError", "secret": "refused"}


class Walk:
    """A server with the routes of one walk; a page's `sandbox` is the directive's value (None: no header)"""

    def __init__(self):
        self.server = Server()
        self.site = f"http://127.0.0.1:{self.server.port}"
        self.open = dict(OPEN, origin=self.site)
        self.server.routes.update({path: OK for path in ("/end", "/ready", "/ran", "/went", "/form", "/popup", "/later")})
        self.server.routes["/secret"] = [("Content-Type", "text/plain")], "secret"
        self.page("/set", """<script>
            localStorage.setItem('k', 'l'); sessionStorage.setItem('k', 's'); document.cookie = 'c=1; path=/';
            location = '/page';</script>""")

    def page(self, path, body, sandbox=None):
        headers, text = html((SCRIPT + body).replace("SITE", self.site))
        if sandbox is not None:
            headers = headers + [("Content-Security-Policy", ("sandbox " + sandbox).strip())]
        self.server.routes[path] = headers, text

    def posted(self, path):
        return [json.loads(r.body) for r in self.server.seen(path) if r.method == "POST"]

    def go(self, display, finished=None):
        log = browse(BROWSER, display, self.site + "/set", finished or (lambda: self.server.seen("/end")))
        posted = self.posted("/end")
        if not posted:
            print(f"no /end; the end of the browser's log:\n{log[-2000:]}")
        return posted[0] if posted else {}


def origins(display, checks):
    """Whose the page is, by the header's tokens"""
    for sandbox, same in ((None, True), ("allow-scripts", False), ("ALLOW-SCRIPTS allow-same-origin", True)):
        w = Walk()
        w.page("/page", "<script>look(function (out) { tell('/end', out); });</script>", sandbox)
        checks.equal(f"a tab's page with {'no sandbox' if sandbox is None else 'sandbox ' + sandbox}",
                     w.go(display), w.open if same else SHUT)


def after(display, checks):
    """The sandbox is the document's: the next page of the tab has none, and a reload keeps it"""
    w = Walk()
    w.page("/page", """<script>look(function (out) {
        tell('/later', out);
        setTimeout(function () { location = '/plain'; }, 300); });</script>""", "allow-scripts")
    w.page("/plain", "<script>look(function (out) { tell('/end', out); });</script>")
    checks.equal("the page that a sandboxed one goes to is its own origin's again", w.go(display), w.open)
    checks.equal("the page before was sandboxed", w.posted("/later"), [SHUT])
    w = Walk()
    w.page("/page", """<script>look(function (out) {
        tell('/later', out);
        setTimeout(function () { location.reload(); }, 300); });</script>""", "allow-scripts")
    browse(BROWSER, display, w.site + "/set", lambda: len(w.posted("/later")) >= 2)
    checks.equal("a page that reloads itself stays sandboxed", w.posted("/later")[:2], [SHUT, SHUT])


def made(display, checks):
    """The documents a sandboxed tab makes have the sandbox too"""
    w = Walk()
    says = (SCRIPT + "<script>look(function (out) { parent.postMessage([NAME, out], '*'); });</script>").replace("SITE", w.site)
    w.page("/inner", says.replace("NAME", "'same host'"))
    w.page("/page", "<textarea id=t hidden>" + says.replace("&", "&amp;").replace("<", "&lt;") + """</textarea><script>
        var said = {}, text = document.getElementById('t').value;
        function frame(attributes) {
            var f = document.createElement('iframe');
            for (var name in attributes) f.setAttribute(name, attributes[name]);
            document.body.appendChild(f);
            return f;
        }
        onmessage = function (e) {
            said[e.data[0]] = e.data[1];
            if (Object.keys(said).length < 3) return;
            said.blank = nameOf(function () { return blank.contentWindow.localStorage; });
            tell('/end', said);
        };
        var blank = frame({});
        frame({src: '/inner'});
        frame({srcdoc: text.replace('NAME', "'srcdoc'")});
        frame({src: URL.createObjectURL(new Blob([text.replace('NAME', "'blob'")], {type: 'text/html'}))});
    </script>""", "allow-scripts")
    got = w.go(display)
    for name in ("same host", "srcdoc", "blob"):
        checks.equal(f"a frame in a sandboxed tab: {name}", got.get(name), SHUT)
    checks.equal("a frame in a sandboxed tab: about:blank", got.get("blank"), "SecurityError")


def scripts(display, checks):
    """Without allow-scripts nothing runs, and <noscript> shows"""
    w = Walk()
    w.server.routes["/noscript.png"] = [("Content-Type", "image/png")], png(8, 8)
    w.page("/page", """<script>tell('/ran', 1);</script><img src="/none.png" onerror="tell('/ran', 2)">
        <iframe srcdoc="<script>fetch('SITE/ran', {mode: 'no-cors'})</script>"></iframe>
        <noscript><img src="/noscript.png"></noscript>""", "")
    since = []

    def finished():
        if not since and w.server.seen("/noscript.png"):
            since.append(time.time())
        return w.server.seen("/ran") or (since and time.time() - since[0] > 2)
    browse(BROWSER, display, w.site + "/set", finished, timeout=20)
    checks.equal("without allow-scripts no script runs", len(w.server.seen("/ran")), 0)
    checks.equal("and what is in <noscript> shows", bool(w.server.seen("/noscript.png")), True)


def image(display, checks):
    """A picture with the header still shows: it needs no second request, which would go without the cookies"""
    w = Walk()
    w.page("/set", "<script>document.cookie = 'c=1; path=/; SameSite=Strict'; location = '/upload.png';</script>")
    w.server.routes["/upload.png"] = lambda request: (
        (200, [("Content-Type", "image/png"), ("Cache-Control", "no-store"), ("Content-Security-Policy", "sandbox")], png(64, 64))
        if request.cookies() == ["c"] else (403, [("Content-Type", "text/plain")], "no"))
    since = []

    def finished():
        if not since and w.server.seen("/upload.png"):
            since.append(time.time())
        return since and time.time() - since[0] > 2
    browse(BROWSER, display, w.site + "/set", finished, timeout=20)
    checks.equal("every request for the picture had the cookie", [r.cookies() for r in w.server.seen("/upload.png")], [["c"]])


# Fills the window with something that does `what` when it is clicked
def clicked(what):
    return f"""<div style="height:700px" onclick="{what}">click</div>
        <script>onload = function () {{ setTimeout(function () {{ tell('/ready', 1); }}, 500); }};</script>"""


FORM = "<form id=f action=/form><input name=a value=b></form>"
LINK = "<a id=a href=/popup target=_blank></a>"
BLANK_FORM = "<form id=f action=/popup target=_blank><input name=a value=b></form>"
FILE = "<a id=a href=/file.zip></a>"
ALL = "allow-scripts allow-popups allow-popups-to-escape-sandbox allow-forms"
# name, page, on a click, the tokens, the path the server sees (or not)
CLICKS = (
    ("a form", FORM, "f.submit()", "allow-scripts", "/form", False),
    ("a form with allow-forms", FORM, "f.submit()", "allow-scripts allow-forms", "/form", True),
    ("window.open", "", "window.open('/popup')", "allow-scripts", "/popup", False),
    ("window.open with allow-popups alone, as nothing would sandbox the new tab", "", "window.open('/popup')",
     "allow-scripts allow-popups", "/popup", False),
    ("window.open with allow-popups and -to-escape-sandbox", "", "window.open('/popup')", ALL, "/popup", True),
    ("a link to a new tab", LINK, "a.click()", "allow-scripts", "/popup", False),
    ("a link to a new tab with the tokens", LINK, "a.click()", ALL, "/popup", True),
    ("a form for a new tab without allow-popups", BLANK_FORM, "f.submit()", "allow-scripts allow-forms", "/popup", False),
    ("a form for a new tab with the tokens", BLANK_FORM, "f.submit()", ALL, "/popup", True),
    ("a link to a file", FILE, "a.click()", "allow-scripts", "/file.zip", False),
    ("a link to a file with allow-downloads", FILE, "a.click()", "allow-scripts allow-downloads", "/file.zip", True),
    ("a javascript: address", "", "location = 'javascript:void tell(\\'/ran\\', 1)'", "allow-scripts", "/ran", True),
)


def clicks(display, checks):
    try:
        ctypes.CDLL("libXtst.so.6")
    except OSError:
        print("skip the clicks (libXtst is not installed)")
        return
    import xkeys
    for name, body, what, sandbox, path, wanted in CLICKS:
        w = Walk()
        w.server.routes["/file.zip"] = [("Content-Type", "application/zip")], b"PK"
        # (`went`: the click came)
        w.page("/page", body + clicked("tell('/went', 1); " + what), sandbox)
        state = {"clicked": False, "since": None}

        def finished():
            if not state["clicked"] and w.server.seen("/ready"):
                state["clicked"] = True
                screen = xkeys.X(display.name)
                screen.focus_browser()
                time.sleep(0.3)
                screen.click(640, 450)
            if state["since"] is None and w.server.seen("/went"):
                state["since"] = time.time()
            return w.server.seen("/went") and (w.server.seen(path) or time.time() - state["since"] > 1.5)
        browse(BROWSER, display, w.site + "/set", finished, timeout=20)
        checks.equal(f"{name}: {'goes' if wanted else 'does not go'}",
                     (bool(w.server.seen("/went")), bool(w.server.seen(path))), (True, wanted))


WALKS = (origins, after, made, scripts, image, clicks)


def main():
    if not shutil.which("Xvfb"):
        print("Xvfb is not installed: skipped")
        return 77
    checks = Checks()
    with Display() as display:
        for walk in WALKS:
            if len(sys.argv) < 3 or walk.__name__ in sys.argv[2:]:
                walk(display, checks)
    return 1 if checks.failed else 0


if __name__ == "__main__":
    sys.exit(main())
