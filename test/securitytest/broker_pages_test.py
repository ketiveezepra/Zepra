#!/usr/bin/env python3
# Copyright (c) 2026 KetiveeAI. All rights reserved.
# Licensed under KPL-2.0. See LICENSE file for details.
"""broker_pages_test.py BROWSER: what a page gets through the network and cookie
broker by where it is, where it was and what is around it (exit 77: no Xvfb,
skipped).

Six walks: one site's stored answers and another site's page; one page's
modules, credentials, cache and frames that are gone; a page that leaves while
its requests are under way; a frame in a page that has no address; and a secure
page, and one site's frame in two others, for which the browser runs where this
test's certificate and host names count (left out where user namespaces are not
allowed).
"""

import contextlib
import json
import os
import shutil
import ssl
import subprocess
import sys
import tempfile
import threading
import urllib.parse

sys.path.insert(0, __file__.rsplit("/", 1)[0])
from harness import HELPERS, Checks, Display, Server, browse, html, png, wav

BROWSER = sys.argv[1]
TEXT, SCRIPT = ("Content-Type", "text/plain"), ("Content-Type", "text/javascript")
KEEP = ("Cache-Control", "private, max-age=600")


def posted(server, path):
    seen = server.seen(path)
    return json.loads(seen[0].body) if seen else {}


def walk(display, server, url, end="/end", **options):
    log = browse(BROWSER, display, url, lambda: server.seen(end), **options)
    if not server.seen(end):
        print(f"no {end}; the end of the browser's log:\n{log[-3000:]}")
    return posted(server, end)


def stored_answers(display, checks):
    """The site's page fills the cache as alice; then another site's page asks for the same"""
    server = Server()
    site, other = f"http://127.0.0.1:{server.port}", f"http://localhost:{server.port}"
    routes = server.routes

    def user(request):
        return "alice" if "session" in request.cookies() else "nobody"

    def shared(origin):
        return lambda r: (200, [TEXT, KEEP, ("Access-Control-Allow-Origin", origin),
                                ("Access-Control-Allow-Credentials", "true")], user(r))
    routes["/user.js"] = lambda r: (200, [SCRIPT, KEEP], f"window.user = '{user(r)}';")
    routes["/avatar.png"] = lambda r: (200, [("Content-Type", "image/png"), KEEP], png(40, 40) if user(r) == "alice" else png(1, 1))
    routes["/partner"], routes["/for-null"] = shared(other), shared("null")
    headers, page = html("<script>location.href = '/home';</script>")
    routes["/start"] = (headers + [("Set-Cookie", "session=1; SameSite=Lax; HttpOnly")], page)
    ask = "['/partner', '/for-null'].forEach(function (p) { asked(p, fetch(from + p, {credentials: 'include'}).then(text)); });"
    common = f"""<script>{HELPERS}
        function last() {{ got.user = window.user; }}
        element('img', 'avatar', {{src: from + '/avatar.png'}});
        element('script', 'script', {{src: from + '/user.js'}});
        """
    # (another site's frame in the page: neither the stored nor the decoded picture is its)
    size = "function size(told) { var i = document.images[0], t = setInterval(function () {" \
           " if (i.naturalWidth) { clearInterval(t); told('load ' + i.naturalWidth); } }, 50); }"
    routes["/framed"] = html(f"""<img src="{site}/avatar.png"><script>{size}
        size(function (s) {{ parent.postMessage(s, '*'); }});</script>""")
    framed = f"""waiting++;
        window.onmessage = function (e) {{ settled('avatar in a frame', e.data); }};
        {size}
        size(function (s) {{
            got['avatar in the markup'] = s;
            var frame = document.createElement('iframe');
            frame.src = '{other}/framed';
            document.body.appendChild(frame);
        }});"""
    routes["/home"] = html("<img src='/avatar.png'><script>var from = '';</script>" + common + ask + framed +
                           f"finish('/home-end', function () {{ last(); setTimeout(function () {{ location.href = '{other}/other'; }}, 300); }});</script>")
    inner = f"<script>fetch('{site}/for-null', {{credentials: 'include'}}).then(function (r) {{ return r.text(); }})" \
            ".then(function (t) { parent.postMessage(t, '*'); }, function () { parent.postMessage('refused', '*'); });<\\/script>"
    routes["/other"] = html(f"<script>var from = '{site}';</script>" + common + f"""
        asked('/partner', fetch(from + '/partner', {{credentials: 'include'}}).then(text));
        waiting++;
        window.onmessage = function (e) {{ settled('sandboxed frame', e.data); }};
        var frame = document.createElement('iframe');
        frame.setAttribute('sandbox', 'allow-scripts');
        frame.srcdoc = "{inner}";
        document.body.appendChild(frame);
        finish('/end', last);</script>""")
    routes["/home-end"] = routes["/end"] = ([TEXT], "ok")
    got = walk(display, server, site + "/start")
    home = posted(server, "/home-end")
    checks.equal("the site's own page gets the user's answers",
                 [home.get(k) for k in ("avatar", "avatar in the markup", "user", "/partner")], ["load 40", "load 40", "alice", "alice"])
    checks.equal("another site's frame in that page does not get its picture", home.get("avatar in a frame"), "load 1")
    checks.equal("another site's page does not get them from the cache",
                 [got.get(k) for k in ("avatar", "user", "/partner", "sandboxed frame")], ["load 1", "nobody", "nobody", "nobody"])


def one_page(display, checks):
    server, neighbour = Server(), Server()
    site, other = f"http://127.0.0.1:{server.port}", f"http://localhost:{server.port}"
    port = f"http://127.0.0.1:{neighbour.port}"   # another origin of the same site: the same cookies
    routes = server.routes
    routes["/closed.js"] = ([SCRIPT], "window.leaked = 1; export const v = 'closed';")
    routes["/open.js"] = ([SCRIPT, ("Access-Control-Allow-Origin", "*")], "export const v = 'open';")
    routes["/own.js"] = ([SCRIPT], "import './dependency.js'; window.ownModule = 1; export const v = 'own';")
    routes["/dependency.js"] = ([SCRIPT], "")
    routes["/sound"] = lambda r: (302, [("Location", "/sound.wav?user=alice")], "")
    routes["/sound.wav"] = ([("Content-Type", "audio/wav")], wav())
    routes["/kept"] = ([TEXT, KEEP], "kept")
    routes["/sprite.svg"] = lambda r: (302, [("Location", other + "/other-sprite.svg")], "")
    routes["/other-sprite.svg"] = ([("Content-Type", "image/svg+xml")], '<svg xmlns="http://www.w3.org/2000/svg"><symbol id="a"/></svg>')
    routes["/moved"] = lambda r: (301, [("Location", "/arrived"), ("Cache-Control", "max-age=600")], "")
    routes["/arrived"] = html("<script>fetch('/end?at=' + location.pathname, {method: 'POST', body: '{}'});</script>")
    routes["/keeping"] = html("""<script>
        var name = location.search.slice(1), url = name === 'own' ? '/kept' : '/kept-there';
        function get() { return fetch(url).then(function (r) { return r.text(); }); }
        get().then(get).then(function () { parent.postMessage('frame ' + name, '*'); });</script>""")
    routes["/kept-there"] = ([TEXT, KEEP], "kept")
    for path in ("/omitted", "/sent", "/stale", "/fresh", "/first-end", "/end"):
        routes[path] = ([TEXT], "ok")
    for path in ("/default", "/included"):
        neighbour.routes[path] = ([TEXT], "ok")
    headers, frame = html("frame")
    routes["/frame"] = routes["/frame2"] = (headers, frame)
    headers, page = html(f"""<iframe id="moving" src="/frame"></iframe><iframe id="removed" src="/frame"></iframe>
        <svg width="9" height="9"><use href="/sprite.svg#a"/></svg>
        <script>{HELPERS}
        var other = '{other}';
        asked('module of another site', import(other + '/closed.js').then(function (m) {{ return m.v; }}));
        asked('open module of another site', import(other + '/open.js').then(function (m) {{ return m.v; }}));
        asked('own module', import('/own.js').then(function (m) {{ return m.v; }}));
        element('script', 'module element', {{type: 'module', src: other + '/closed.js?element'}});
        var a = new Audio();
        waiting++;
        a.onloadedmetadata = function () {{ settled('sound', a.currentSrc); }};
        a.onerror = function () {{ settled('sound', 'error'); }};
        a.src = other + '/sound';
        a.load();

        asked('omitted', fetch('/omitted', {{credentials: 'omit'}}).then(text));
        asked('sent', fetch('/sent').then(text));
        asked('default', fetch('{port}/default', {{mode: 'no-cors', credentials: 'same-origin'}}).then(text));
        asked('included', fetch('{port}/included', {{mode: 'no-cors', credentials: 'include'}}).then(text));

        asked('kept', fetch('/kept').then(text).then(function () {{
            history.pushState(null, '', '/pushed');
            return fetch('/kept').then(text);
        }}).then(function () {{
            location.hash = 'part';
            return fetch('/kept').then(text);
        }}).then(function () {{
            // A frame of the site shares them; one of another site has its own
            waiting += 2;
            window.addEventListener('message', function (e) {{ settled(e.data, 'done'); }});
            [location.origin, other].forEach(function (origin) {{
                var frame = document.createElement('iframe');
                frame.src = origin + '/keeping?' + (origin === other ? 'other' : 'own');
                document.body.appendChild(frame);
            }});
        }}));

        // What a page kept of a frame's document that is gone
        asked('gone documents', new Promise(function (done) {{
            window.addEventListener('load', function () {{
                var moving = document.getElementById('moving'), removed = document.getElementById('removed');
                var kept = [moving, removed].map(function (f) {{ return {{document: f.contentDocument, fetch: f.contentWindow.fetch}}; }});
                got['cookies in frames'] = kept.map(function (k) {{ return k.document.cookie; }}).join('|');
                moving.onload = function () {{
                    got['cookies of gone frames'] = kept.map(function (k) {{
                        try {{ return k.document.cookie; }} catch (e) {{ return ''; }} }}).join('|');
                    kept.forEach(function (k, i) {{
                        try {{ k.document.cookie = 'planted' + i + '=1'; }} catch (e) {{}}
                        try {{ k.fetch('/stale?' + i).catch(function () {{}}); }} catch (e) {{}}
                    }});
                    got['cookies after'] = document.cookie;
                    setTimeout(function () {{ done('done'); }}, 500);
                }};
                removed.remove();
                moving.src = '/frame2';
            }});
        }}));
        finish('/first-end', function () {{
            got.leaked = window.leaked || 'nothing';
            // The browser kept this redirect; going there must still end at its target
            fetch('/moved').then(function () {{ setTimeout(function () {{ location.href = '/moved'; }}, 300); }});
        }});
        </script>""")
    routes["/start"] = (headers + [("Set-Cookie", "a=1")], page)
    walk(display, server, site + "/start")
    got = posted(server, "/first-end")
    checks.equal("another site's module is imported only when it allows it",
                 [got.get(k) for k in ("module of another site", "module element", "open module of another site", "own module", "leaked")],
                 ["refused TypeError", "error", "open", "own", "nothing"])
    checks.equal("the page does not learn where another site's redirect went", got.get("sound"), other + "/sound")
    checks.equal("no credentials when the page asks for none", [r.cookies() for r in server.seen("/omitted")], [[]])
    checks.equal("the page's own credentials", [r.cookies() for r in server.seen("/sent")], [["a"]])
    checks.equal("another origin gets credentials only when asked to",
                 [[r.cookies() for r in neighbour.seen(p)] for p in ("/default", "/included")], [[[]], [["a"]]])
    checks.equal("the frames that ask twice are done", [got.get("frame own"), got.get("frame other")], ["done", "done"])
    checks.equal("pushState, a new fragment and the site's frames keep the page's cached answers", len(server.seen("/kept")), 1)
    checks.equal("another site's frame has cached answers too", len(server.seen("/kept-there")), 1)
    checks.equal("a sprite does not follow a redirect to another site", len(server.seen("/other-sprite.svg")), 0)
    checks.equal("frames of the site read its cookies", got.get("cookies in frames"), "a=1|a=1")
    checks.equal("a document that is gone reads and writes none", [got.get("cookies of gone frames"), got.get("cookies after")], ["|", "a=1"])
    checks.equal("a document that is gone asks for nothing", len(server.seen("/stale")), 0)
    checks.equal("a cached redirect leads to its target's address", [r.query.get("at") for r in server.seen("/end")], ["/arrived"])


def leaving(display, checks):
    """The page goes to another site while a preflight and a redirect are answered: what it sent still arrives as its own"""
    server = Server()
    site, other = f"http://127.0.0.1:{server.port}", f"http://localhost:{server.port}"
    routes = server.routes
    asked = {"/beacon": threading.Event(), "/pixel": threading.Event()}
    gone, arrived = threading.Event(), {"/beacon": threading.Event(), "/counted": threading.Event()}

    def beacon(request):
        if request.method == "OPTIONS":
            asked["/beacon"].set()
            gone.wait(20)
        else:
            arrived["/beacon"].set()
        return 200, [TEXT, ("Access-Control-Allow-Origin", site), ("Access-Control-Allow-Credentials", "true"),
                     ("Access-Control-Allow-Headers", "content-type")], "ok"

    def pixel(request):
        asked["/pixel"].set()
        gone.wait(20)
        return 302, [("Location", "/counted")], ""

    def counted(request):
        arrived["/counted"].set()
        return 200, [("Content-Type", "image/png")], png(1, 1)

    def under_way(request):
        for event in asked.values():
            event.wait(10)
        return 200, [TEXT], "ok"

    def left(request):   # sent by the next page
        gone.set()
        for event in arrived.values():
            event.wait(5)
        return 200, [TEXT], "ok"
    routes.update({"/beacon": beacon, "/pixel": pixel, "/counted": counted, "/under-way": under_way, "/left": left,
                   "/end": ([TEXT], "ok")})
    headers, page = html(f"""<script>
        fetch('{other}/beacon', {{method: 'POST', keepalive: true, headers: {{'Content-Type': 'application/json'}}, body: '{{}}'}});
        new Image().src = '/pixel';
        fetch('/under-way').then(function () {{ location.href = '{other}/next'; }});
        </script>""")
    routes["/start"] = (headers + [("Set-Cookie", "a=1; SameSite=Lax")], page)
    routes["/next"] = html("<script>fetch('/left').then(function () { fetch('/end', {method: 'POST', body: '{}'}); });</script>")
    walk(display, server, site + "/start")
    checks.equal("a beacon is sent after its preflight, though the page is gone",
                 [r.method for r in server.seen("/beacon")], ["OPTIONS", "POST"])
    checks.equal("a click pixel follows its redirect, with the page's cookies, though it is gone", [r.cookies() for r in server.seen("/counted")], [["a"]])


@contextlib.contextmanager
def own_names():
    """(the command to run the browser with, a TLS context) for a browser that trusts https://a.test and finds a.test, b.test
    and c.test here; None where that cannot be"""
    folder = tempfile.mkdtemp(prefix="zepra-tls-")
    try:
        made = shutil.which("openssl") and subprocess.run(
            ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2", "-subj", "/CN=a.test",
             "-addext", "subjectAltName=DNS:a.test", "-keyout", folder + "/key.pem", "-out", folder + "/cert.pem"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0
        with open(folder + "/hosts", "w") as hosts:
            hosts.write("127.0.0.1 localhost a.test b.test c.test\n")
        # Mounts that only the browser started here sees
        roots = "/etc/ssl/certs/ca-certificates.crt"
        inside = ["unshare", "--map-root-user", "--mount", "sh", "-c",
                  f'mount --bind "$0/cert.pem" {roots} && mount --bind "$0/hosts" /etc/hosts && exec "$@"', folder]
        if not made or subprocess.run(inside + ["true"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode:
            yield None
            return
        tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        tls.load_cert_chain(folder + "/cert.pem", folder + "/key.pem")
        yield inside, tls
    finally:
        shutil.rmtree(folder, ignore_errors=True)


def pictures(display, checks):
    """b.test's frame in a.test, then in c.test: each has pictures of its own, stored and decoded"""
    with own_names() as names:
        if not names:
            print("skip pictures in two sites (no openssl, or no user namespaces here)")
            return
        server, lock, widths = Server(), threading.Lock(), iter(range(3, 100))
        a, b, c = (f"http://{name}.test:{server.port}" for name in "abc")

        def picture(request):
            with lock:
                width = next(widths)
            return 200, [("Content-Type", "image/png"), KEEP], png(width, width)
        server.routes["/picture.png"] = picture
        server.routes["/frame"] = html("""<img src="/picture.png"><script>
            var i = document.images[0], t = setInterval(function () {
                if (i.naturalWidth) { clearInterval(t); parent.postMessage(i.naturalWidth, '*'); } }, 50);</script>""")

        def page(path, after):
            return html(f"""<script>
                var seen = [];
                function add() {{ var f = document.createElement('iframe'); f.src = '{b}/frame?' + seen.length; document.body.appendChild(f); }}
                window.onmessage = function (e) {{
                    seen.push(e.data);
                    if (seen.length < 2) return add();
                    fetch('{path}', {{method: 'POST', body: JSON.stringify(seen)}}).then(function () {{ {after} }});
                }};
                add();</script>""")
        server.routes["/start"], server.routes["/other"] = page("/first", f"location.href = '{c}/other';"), page("/end", "")
        server.routes["/first"] = server.routes["/end"] = ([TEXT], "ok")
        second = walk(display, server, a + "/start", inside=names[0])
        checks.equal("two frames of a site in one page share a picture", posted(server, "/first"), [3, 3])
        checks.equal("in another site's page they have another", second, [4, 4])


def frame_in_data(display, checks):
    """A tab that shows a data: page: what is in it is not inside a secure page"""
    with own_names() as names:
        if not names:
            print("skip a frame in a data: page (no openssl, or no user namespaces here)")
            return
        server = Server()
        server.routes["/script.js"] = ([SCRIPT], "window.ran = 1;")
        server.routes["/image.png"] = ([("Content-Type", "image/png")], png(5, 5))
        server.routes["/text"] = server.routes["/end"] = ([TEXT], "ok")
        server.routes["/frame"] = html(f"""<script>{HELPERS}
            element('script', 'script', {{src: '/script.js'}});
            element('img', 'image', {{src: '/image.png'}});
            asked('fetch', fetch('/text').then(text));
            // (a frame that may not even post still follows a link)
            finish('/end', function () {{ location.href = '/end?' + encodeURIComponent(JSON.stringify(got)); }});</script>""")
        # (not 127.0.0.1: that one is as good as secure)
        page = "data:text/html," + urllib.parse.quote(f"<iframe src='http://b.test:{server.port}/frame'></iframe>")
        browse(BROWSER, display, page, lambda: server.seen("/end"), inside=names[0], timeout=25)
        end = (server.seen("/end") or [None])[0]
        got = json.loads(end.body or next(iter(end.query))) if end else {}
        checks.equal("a plain frame in a data: page has its files", [got.get(k) for k in ("script", "image", "fetch")], ["load", "load 5", "ok"])


def secure_page(display, checks):
    """https://a.test and http://b.test"""
    with own_names() as names:
        if not names:
            print("skip a secure page (no openssl, or no user namespaces here)")
            return
        inside, tls = names
        server, plain = Server(tls), Server()
        http = f"http://b.test:{plain.port}"
        for name in ("page", "data"):
            plain.routes[f"/{name}.js"] = ([SCRIPT, ("Access-Control-Allow-Origin", "*")], "window.ran = 1;")
            plain.routes[f"/{name}-events"] = ([("Content-Type", "text/event-stream"), ("Access-Control-Allow-Origin", "*")], "data: x\n\n")
        plain.routes["/top"] = html("<script>fetch('/top-end');</script>")
        plain.routes["/top-end"] = ([TEXT], "ok")
        plain.routes["/nested"] = plain.routes["/moved-nested"] = html("nested")
        server.routes["/to-nested"] = lambda r: (302, [("Location", http + "/moved-nested")], "")
        # (what is in a frame there that may load)
        server.routes["/secure-nested"] = html("<script>fetch('/secure-ran');</script>")
        server.routes["/secure-ran"] = ([TEXT], "ok")
        nested = "".join(f"<iframe src='{url}'></iframe>" for url in (
            http + "/nested", f"https://a.test:{server.port}/to-nested", f"https://a.test:{server.port}/secure-nested"))

        def tries(name):
            return f"""var s = document.createElement('script'); s.src = '{http}/{name}.js'; document.documentElement.appendChild(s);
                fetch('{http}/{name}.js?fetch').catch(function () {{}});
                try {{ new EventSource('{http}/{name}-events'); }} catch (e) {{}}
                try {{ new WebSocket('ws://b.test:{plain.port}/{name}-socket'); }} catch (e) {{}}"""
        data = "data:text/html," + nested + "<script>" + tries("data") + "setTimeout(function () { parent.postMessage('done', '*'); }, 800);</script>"
        server.routes["/start"] = html(f"""<script>{tries("page")}
            window.onmessage = function () {{ fetch('/end', {{method: 'POST', body: '{{}}'}}).then(function () {{ location.href = '{http}/top'; }}); }};
            var frame = document.createElement('iframe');
            frame.src = {json.dumps(data).replace("</", "<" + chr(92) + "/")};
            document.body.appendChild(frame);</script>""")
        server.routes["/end"] = ([TEXT], "ok")
        log = browse(BROWSER, display, f"https://a.test:{server.port}/start", lambda: plain.seen("/top-end"), inside=inside)
        if not plain.seen("/top-end"):
            print(log[-3000:])
        checks.equal("the secure page and its frame ran", len(server.seen("/end")), 1)
        checks.equal("the plain server is there (a page may be opened from it)", len(plain.seen("/top-end")), 1)
        checks.equal("a data: frame inside a secure page shows secure frames", len(server.seen("/secure-ran")), 1)
        checks.equal("and no others, by a redirect either", [len(server.seen("/to-nested")), len(plain.seen("/nested")), len(plain.seen("/moved-nested"))],
                     [1, 0, 0])
        for name, who in (("page", "a secure page"), ("data", "a data: frame inside a secure page")):
            checks.equal(f"{who} asks for nothing without TLS",
                         sorted({r.path for r in plain.requests if r.path.startswith("/" + name)}), [])


def main():
    if not shutil.which("Xvfb"):
        print("Xvfb is not installed: skipped")
        return 77
    checks = Checks()
    with Display() as display:
        for part in (stored_answers, one_page, leaving, frame_in_data, pictures, secure_page):
            part(display, checks)
    return 1 if checks.failed else 0


if __name__ == "__main__":
    sys.exit(main())
