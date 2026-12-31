#!/usr/bin/env python3
# Copyright (c) 2026 KetiveeAI. All rights reserved.
# Licensed under KPL-2.0. See LICENSE file for details.
"""frame_documents_test.py BROWSER: the documents of frames come through the
broker, which knows who asks and who is around (exit 77: no Xvfb, skipped).

What the servers saw decides: which addresses a frame went to, with which
cookies, Referer and Origin. 127.0.0.1 and localhost are two sites. The walk
over https needs this test's certificate and host names, and is left out where
user namespaces are not allowed.
"""

import json
import os
import shutil
import sys
import tempfile
import time
import urllib.parse

sys.path.insert(0, __file__.rsplit("/", 1)[0])
from harness import Checks, Display, Server, browse, html, own_names

BROWSER = sys.argv[1]
TEXT = ("Content-Type", "text/plain")
OK = ([TEXT], "ok")

# until(test, then): when it is so, or after 6 s
SCRIPT = """<script>
    function until(test, then) { var n = 0, t = setInterval(function () { var ok = false; try { ok = test(); } catch (e) {}
        if (ok || ++n > 120) { clearInterval(t); then(); } }, 50); }
    var said = [];
    addEventListener('message', function (e) { said.push(e.data); });
    function heard(name) { return said.indexOf(name) >= 0; }
    function end(what) { fetch('/end', {method: 'POST', body: JSON.stringify(what || said)}); }
</script>"""


class Walk:
    """A server with the routes of one walk, and what it saw once the browser was there"""

    def __init__(self, tls=None):
        self.server = Server(tls)
        self.site, self.other = f"http://127.0.0.1:{self.server.port}", f"http://localhost:{self.server.port}"
        self.server.routes.update({"/end": OK, "/hit": OK})

    def page(self, path, body, headers=(), helpers=True):
        base, text = html((SCRIPT if helpers else "") + body.replace("SITE", self.site).replace("OTHER", self.other))
        self.server.routes[path] = (base + list(headers), text)

    def says(self, *paths, headers=()):
        """Pages that tell the page around that they are there"""
        for path in paths:
            self.page(path, f"<script>parent.postMessage('{path}', '*');</script>", headers, helpers=False)

    def redirect(self, path, to, status=302):
        to = to.replace("SITE", self.site).replace("OTHER", self.other)
        self.server.routes[path] = lambda r: (status, [("Location", to), ("Content-Type", "text/html")],
                                              "<script>parent.postMessage('redirect body', '*');</script>")

    def go(self, display, url, **options):
        self.log = browse(BROWSER, display, url, lambda: self.server.seen("/end"), **options)
        posted = self.server.seen("/end")
        if not posted:
            print(f"no /end; the end of the browser's log:\n{self.log[-3000:]}")
            return {}
        return json.loads(posted[0].body)

    def saw(self, *paths):
        """How often each was asked for"""
        return [len(self.server.seen(path)) for path in paths]

    def header(self, path, name):
        return [r.headers.get(name) for r in self.server.seen(path)]

    def cookies(self, path):
        return [" ".join(r.cookies()) for r in self.server.seen(path)]


def who_asks(display, checks):
    """One frame each that is asked for by the page, by itself, and by documents without an origin"""
    w = Walk()
    landed = ["/own", "/landed", "/own-site-sent", "/sandbox-sent", "/data-sent", "/other-sent", "/parent-sent", "/inside-other"]
    w.says(*landed)
    w.page("/start", "<script>location.href = '/page?secret';</script>",
           [("Set-Cookie", c) for c in ("plain=1", "lax=1; SameSite=Lax", "strict=1; SameSite=Strict; HttpOnly")])
    w.redirect("/away", "OTHER/back")
    w.redirect("/back", "SITE/landed")
    for name in ("own-site", "sandbox", "other"):
        w.page(f"/{name}", f"<script>location.href = 'SITE/{name}-sent';</script>", helpers=False)
    w.page("/first", "<script>parent.postMessage('first', '*');</script>", helpers=False)
    w.page("/around", "<iframe src='SITE/inside-other'></iframe><script>onmessage = function (e) { parent.postMessage(e.data, '*'); };</script>",
           helpers=False)
    data = "data:text/html," + urllib.parse.quote(f"<script>location.href = '{w.site}/data-sent';</script>")
    w.page("/page", f"""<iframe src="/own#part"></iframe><iframe src="/away"></iframe><iframe src="/own-site"></iframe>
        <iframe sandbox="allow-scripts" src="/sandbox"></iframe><iframe src="{data}"></iframe><iframe src="OTHER/other"></iframe>
        <iframe id=sent src="OTHER/first"></iframe><iframe src="OTHER/around"></iframe><script>
        until(function () {{ return heard('first'); }}, function () {{ document.getElementById('sent').src = 'SITE/parent-sent'; }});
        until(function () {{ return {json.dumps(landed)}.every(heard); }}, function () {{ end(); }});</script>""")
    got = w.go(display, w.site + "/start")
    checks.equal("every frame shows its document", sorted(set(got) & set(landed)), sorted(landed))
    everything, none = ["lax plain strict"], [""]
    page = w.site + "/page?secret"
    # path, who asked, its cookies, its Referer
    for path, who, cookies, referer in (
            ("/own", "the page for its frame", everything, page),
            ("/landed", "the page, by way of another site", everything, None),
            ("/own-site-sent", "a frame of the site for itself", everything, w.site + "/own-site"),
            ("/sandbox-sent", "a sandboxed frame", none, None),
            ("/data-sent", "a data: frame", none, None),
            ("/other-sent", "another site's frame", none, w.other + "/"),
            ("/parent-sent", "the page for another site's frame", everything, page),
            ("/inside-other", "another site's page around", none, w.other + "/")):
        checks.equal(f"asked by {who}: cookies and Referer", [w.cookies(path), w.header(path, "Referer")], [cookies, [referer]])
    checks.equal("another site that a redirect leads to gets none, and is not told who asked",
                 [w.cookies("/back"), w.header("/back", "Referer")], [none, [None]])


def gone(display, checks):
    """Four frames are sent from one address to the next; then the page goes. The threads they had load the next page."""
    w = Walk()

    def on(r):
        time.sleep(0.8)
        return 302, [("Location", f"/on?n={int(r.query['n']) + 4}")], ""
    w.server.routes["/on"] = on
    w.page("/page", "".join(f"<iframe src='/on?n={i}'></iframe>" for i in range(4)) +
           "<script>setTimeout(function () { location.href = '/next'; }, 1200);</script>")
    w.page("/next", "<script>setTimeout(function () { end(); }, 1500);</script>")
    w.go(display, w.site + "/page")
    checks.equal("the next page came", len(w.server.seen("/next")), 1)
    hops = len(w.server.seen("/on"))
    checks.equal(f"no redirect was followed for a page that was gone ({hops} requests)", 4 < hops <= 14, True)


def redirect_policy(display, checks):
    """Referrer-Policy of a redirect"""
    w = Walk()
    w.says("/hidden", "/told")
    w.server.routes["/hide"] = lambda r: (302, [("Location", "/hidden"), ("Referrer-Policy", "no-referrer")], "")
    w.redirect("/plain", "/told")
    w.page("/page", "<iframe src='/hide'></iframe><iframe src='/plain'></iframe><script>"
           "until(function () { return said.length === 2; }, function () { end(); });</script>")
    got = w.go(display, w.site + "/page")
    checks.equal("both frames show their document", sorted(got), ["/hidden", "/told"])
    checks.equal("a redirect may keep the Referer back", [w.header("/hidden", "Referer"), w.header("/told", "Referer")],
                 [[None], [w.site + "/page"]])


def forms(display, checks):
    w = Walk()
    w.says("/done", "/kept", "/boxed", "/direct")
    w.redirect("/see-other", "/done", 303)
    w.redirect("/found", "OTHER/done")
    w.redirect("/keep", "OTHER/keep-on", 307)
    w.redirect("/keep-on", "SITE/kept", 308)
    targets = ("/direct", "/see-other", "/found", "/keep")
    w.page("/boxer", "<form id=f method=post action='SITE/boxed'><input name=a value=1></form><script>document.getElementById('f').submit();</script>",
           helpers=False)
    w.page("/page", "".join(f"<iframe name=f{i}></iframe><form id=f{i} method=post target=f{i} action='{t}'><input name=a value='{i} &'></form>"
                            for i, t in enumerate(targets)) + """<iframe sandbox="allow-scripts allow-forms" src="/boxer"></iframe><script>
        onload = function () {
            for (var i = 0; i < 4; i++) document.getElementById('f' + i).submit();
            until(function () { return ['/direct', '/kept', '/boxed'].every(heard) && said.length >= 5; }, function () { end(); }); };</script>""")
    got = w.go(display, w.site + "/page")
    checks.equal("the forms arrive in their frames", sorted(got), ["/boxed", "/direct", "/done", "/done", "/kept"])

    def sent(path):
        return [(r.method, r.body.decode(), r.headers.get("Content-Type"), r.headers.get("Origin")) for r in w.server.seen(path)]
    form = "application/x-www-form-urlencoded"
    checks.equal("a form's POST names the page's origin", sent("/direct"), [("POST", "a=0+%26", form, w.site)])
    checks.equal("302 and 303 make it a GET without a body", sent("/done"), [("GET", "", None, None)] * 2)
    checks.equal("307 keeps it for another site", sent("/keep-on"), [("POST", "a=3+%26", form, w.site)])
    checks.equal("308 too, but the next site is not told who asked", sent("/kept"), [("POST", "a=3+%26", form, "null")])
    checks.equal("a sandboxed frame's form is nobody's", sent("/boxed"), [("POST", "a=1", form, "null")])


def policies(display, checks):
    """frame-src of the page around, by header and <meta>, and what a site says of who may show it"""
    w = Walk()
    w.says("/mine", "/foreign", "/arrived", "/after-self")
    w.redirect("/leaves", "OTHER/arrived")
    w.redirect("/stays", "/mine")
    w.page("/self-leaves", "<script>location.href = 'OTHER/after-self';</script>", helpers=False)
    for i, to in enumerate(("data:text/html,<script>parent.postMessage('data', '*')</script>", "file:///etc/passwd", "zepra://start",
                            "javascript:parent.postMessage('script', '*')")):
        w.redirect(f"/odd{i}", to)
    csp = [("Content-Security-Policy", "frame-src SITE".replace("SITE", w.site))]
    frames = """<iframe src="/mine"></iframe><iframe src="OTHER/foreign"></iframe><iframe src="/leaves"></iframe><iframe src="/stays"></iframe>
        <iframe src="/self-leaves"></iframe>""" + "".join(f'<iframe src="/odd{i}"></iframe>' for i in range(4))
    after = "<script>onload = function () { setTimeout(function () { %s }, 700); };</script>"
    w.page("/page", frames + after % "location.href = '/meta';", csp)
    base, text = html(SCRIPT + frames.replace("OTHER", w.other) + after % "end();")
    w.server.routes["/meta"] = base, text.replace("<head>", f'<head><meta http-equiv="Content-Security-Policy" content="frame-src {w.site}">')
    got = w.go(display, w.site + "/page")
    checks.equal("frame-src lets in what it names, also by a redirect", got, ["/mine", "/mine"])
    checks.equal("each address on the way was asked for, in both pages", w.saw("/mine", "/leaves", "/stays", "/self-leaves", "/odd0"), [4, 2, 2, 2, 2])
    checks.equal("nothing it does not name is even asked for", w.saw("/foreign", "/arrived", "/after-self"), [0, 0, 0])
    checks.equal("the console says why", f"Refused to load {w.other}/arrived in a frame. The page's Content Security Policy" in w.log, True)

    w = Walk()
    denied = [("X-Frame-Options", "DENY")]
    same = [("Content-Security-Policy", "frame-ancestors 'self'")]
    w.says("/deny", headers=denied + [("Set-Cookie", "kept=1")])
    w.says("/same", headers=same)
    w.says("/same-inside", headers=same)
    w.redirect("/to-deny", "/deny")
    w.page("/between", "<iframe src='SITE/same-inside'></iframe><script>onmessage = function (e) { parent.postMessage(e.data, '*'); };</script>", helpers=False)
    w.page("/page", """<iframe id=d src="/deny"></iframe><iframe src="/to-deny"></iframe><iframe src="/same"></iframe>
        <iframe src="OTHER/same"></iframe><iframe src="OTHER/between"></iframe><iframe sandbox="allow-scripts" src="/nest"></iframe><script>
        onload = function () { setTimeout(function () { end([said, document.getElementById('d').contentDocument === null]); }, 700); };</script>""")
    w.page("/nest", "<iframe src='/same-inside'></iframe><script>onmessage = function (e) { parent.postMessage(e.data, '*'); };</script>", helpers=False)
    got = w.go(display, w.site + "/page")
    checks.equal("a site decides who shows it, every page around counts", got, [["/same"], True])
    checks.equal("(it was asked)", w.saw("/deny", "/same", "/same-inside"), [2, 2, 2])


def history_and_reload(display, checks):
    """A document that is loaded again is asked for as whoever asked first, though that page is gone"""
    w = Walk()
    w.page("/start", "<script>location.href = '/page';</script>", [("Set-Cookie", "strict=1; SameSite=Strict")])
    fresh = [("Cache-Control", "no-store")]
    w.says("/one", "/three", headers=fresh)
    w.page("/page", """<iframe id=f src="/one"></iframe><script>
        var f = document.getElementById('f'), steps = [
            function () { f.contentWindow.location.reload(); },                                     // /one
            function () { var a = f.contentDocument.createElement('a'); a.href = '/three'; f.contentDocument.body.appendChild(a); a.click(); },
            function () { history.back(); },                                                         // /one
            function () { history.forward(); },                                                      // /three, asked for by the /one before
            function () { setTimeout(end, 300); }], n = 0;
        onload = function () { setTimeout(function next() {
            var before = said.length;
            steps[n++]();
            if (n < steps.length) until(function () { return said.length > before; }, function () { setTimeout(next, 200); });
        }, 200); };</script>""")
    got = w.go(display, w.site + "/start")
    checks.equal("reload, a link, back and forward in a frame", got, ["/one", "/one", "/three", "/one", "/three"])
    checks.equal("each with the cookies of the site", w.cookies("/one") + w.cookies("/three"), ["strict"] * 5)
    checks.equal("the first document is the page's again", w.header("/one", "Referer")[::2], [w.site + "/page"] * 2)
    checks.equal("the second is still the first one's", w.header("/three", "Referer"), [w.site + "/one"] * 2)


def downloads(display, checks):
    w = Walk()
    file = [("Content-Type", "application/octet-stream"), ("Content-Disposition", 'attachment; filename="report.bin"')]
    w.server.routes["/file"] = w.server.routes["/boxed-file"] = file, "bytes"
    w.server.routes["/denied-file"] = file + [("X-Frame-Options", "DENY")], "bytes"
    w.redirect("/to-file", "/file")
    w.says("/shown")
    w.page("/page", """<iframe id=f src="/shown"></iframe><iframe src="/denied-file"></iframe>
        <iframe sandbox="allow-scripts" src="/boxed-file"></iframe><script>
        onload = function () {
            document.getElementById('f').src = '/to-file';
            setTimeout(function () { end([said, document.getElementById('f').contentWindow.location.pathname]); }, 1200); };</script>""")
    got = w.go(display, w.site + "/page")
    checks.equal("a download leaves the frame as it is", got, [["/shown"], "/shown"])
    checks.equal("they were all asked for", w.saw("/file", "/denied-file", "/boxed-file"), [1, 1, 1])
    checks.equal("the user is asked about the one that may be saved, and no other",
                 [f"Asking before {w.site}/{name}" in w.log for name in ("file", "denied-file", "boxed-file")], [True, False, False])


def file_page(display, checks):
    """A page from the disk: its frames may be files and sites, a site's in it no file"""
    w = Walk()
    folder = tempfile.mkdtemp(prefix="zepra-frames-")
    try:
        def write(name, body):
            path = os.path.join(folder, name)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "w") as out:
                out.write(html(body.replace("SITE", w.site))[1])
            return "file://" + path
        told = "<script>new Image().src = 'SITE/%s';</script>"
        write("inner.html", told % "file-ran")
        write("sub/index.html", told % "folder-ran")
        secret = write("secret.html", told % "secret-ran")
        w.page("/web", f"<iframe src='{secret}'></iframe><script>fetch('/web-ran');</script>", helpers=False)
        w.redirect("/to-secret", secret)
        page = write("page file.html", """<iframe src="inner.html"></iframe><iframe src="sub/"></iframe><iframe src="SITE/web"></iframe>
            <iframe src="SITE/to-secret"></iframe><iframe src="data:text/html,<img src='SITE/data-ran'>"></iframe>
            <script>onload = function () { setTimeout(function () { fetch('SITE/end', {method: 'POST', mode: 'no-cors', body: '1'}); }, 700); };</script>""")
        w.go(display, page.replace(" ", "%20"))
    finally:
        shutil.rmtree(folder, ignore_errors=True)
    checks.equal("a local page shows files, a folder's index, a site and data:", w.saw("/file-ran", "/folder-ran", "/web-ran", "/data-ran"), [1, 1, 1, 1])
    checks.equal("a site in it gets to no file, by a redirect either", [w.saw("/to-secret"), w.saw("/secret-ran")], [[1], [0]])
    checks.equal("no site learns of a local page", w.header("/web", "Referer"), [None])


def secure(display, checks):
    """https://a.test, whose frames go to http://b.test"""
    with own_names() as names:
        if not names:
            print("skip a secure page (no openssl, or no user namespaces here)")
            return
        inside, tls = names
        w, plain = Walk(tls), Walk()
        a, b = f"https://a.test:{w.server.port}", f"http://b.test:{plain.server.port}"
        plain.says("/direct", "/redirected", "/nested", "/linked", "/linked-plain")
        w.says("/fine")
        w.redirect("/down", b + "/redirected")
        w.page("/nest", f"<iframe src='{b}/nested'></iframe>", helpers=False)
        w.page("/link", f"<script>location.href = '{b}/linked';</script>", helpers=False)
        w.page("/secure", f"""<iframe src="{b}/direct"></iframe><iframe src="/down"></iframe><iframe src="/nest"></iframe><iframe src="/link"></iframe>
            <iframe src="/fine"></iframe><script>onload = function () {{ setTimeout(function () {{ location.href = '{b}/plain'; }}, 700); }};</script>""")
        plain.page("/plain", f"""<iframe src="{b}/direct?here"></iframe><iframe src="{a}/down?here"></iframe>
            <script>onload = function () {{ setTimeout(function () {{ end(); }}, 700); }};</script>""")
        got = plain.go(display, a + "/secure", inside=inside)
        checks.equal("an insecure page shows insecure frames, by way of https too", sorted(got), ["/direct", "/redirected"])
        checks.equal("a secure one does not ask for them", [[r.query for r in plain.server.seen(p)] for p in ("/direct", "/redirected", "/nested", "/linked")],
                     [[{"here": ""}], [{}], [], []])
        checks.equal("(its own frames did load)", w.saw("/fine", "/down", "/nest", "/link"), [1, 2, 1, 1])


WALKS = (who_asks, gone, redirect_policy, forms, policies, history_and_reload, downloads, file_page, secure)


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
