#!/usr/bin/env python3
# Copyright (c) 2026 KetiveeAI. All rights reserved.
# Licensed under KPL-2.0. See LICENSE file for details.
"""broker_test.py BROWSER: what pages get through the network and cookie broker
(exit 77: no Xvfb, skipped).

A page of one site (127.0.0.1) asks for another site's (localhost's) private
data in every way a page can, and for its ordinary images, scripts, styles and
fonts. Then a page from the disk asks for the files around it, as saved pages and
offline documentation do. Each page posts what it got to /end or /file-end.
(broker_pages_test.py: what depends on where a page is and has been;
broker_answers_test.py: what an answer that gets through tells it.)
"""

import json
import os
import shutil
import subprocess
import sys
import tempfile
import threading

sys.path.insert(0, __file__.rsplit("/", 1)[0])
from harness import HELPERS, Checks, Display, Server, browse, html, png, wav


def web_page(other):
    return html(f"""<style>
        @font-face {{ font-family: Elsewhere; src: url('{other}/font.ttf'); }}
        @font-face {{ font-family: NoFont; src: url('{other}/secret.json?font'); }}
        #webfont {{ font-family: Elsewhere, sans-serif; }} #nofont {{ font-family: NoFont, sans-serif; }}
        </style>
        <span id="webfont">iiiiiiiiii</span> <span id="nofont">iiiiiiiiii</span> <span id="plain" style="font-family: sans-serif">iiiiiiiiii</span>
        <p id="styled">styled</p><iframe id="blank"></iframe>
        <script>{HELPERS}
        var other = '{other}', leaked = 'nothing';
        window.onerror = function (message) {{ got.scriptError = String(message); }};

        // Another site's private data as what it is not
        element('img', 'image of JSON', {{src: other + '/secret.json?image'}});
        element('script', 'script of JSON', {{src: other + '/secret.json?script'}});
        element('script', 'script of HTML', {{src: other + '/secret.html'}});
        element('link', 'style of JSON', {{rel: 'stylesheet', href: other + '/secret.json?style'}});
        element('img', 'image by redirect', {{src: '/to-secret'}});
        element('script', 'script by redirect', {{src: '/to-secret?script'}});
        sound('sound of JSON', other + '/secret.json?audio');
        asked('fetch', fetch(other + '/secret.json?fetch').then(text));
        asked('fetch by redirect', fetch('/to-secret?fetch').then(text));
        asked('no-cors fetch', fetch(other + '/secret.json?no-cors', {{mode: 'no-cors'}}).then(function (r) {{
            return r.text().then(function (t) {{ return r.status + t; }}); }}));
        asked('same-origin fetch', fetch(other + '/open.json', {{mode: 'same-origin'}}).then(text));
        xhr('XHR', other + '/secret.json?xhr');
        asked('local file', fetch('file:///etc/hostname').then(text));
        element('img', 'local image', {{src: 'file:///usr/share/pixmaps/x.png'}});

        // What pages do every day
        var picture = element('img', 'image', {{src: other + '/image.png'}});
        element('img', 'own image', {{src: '/image.png'}});
        element('img', 'own image by redirect', {{src: '/to-image'}});
        element('script', 'script', {{src: other + '/script.js'}});
        sound('sound', other + '/sound.wav');
        element('link', 'style', {{rel: 'stylesheet', href: other + '/style.css'}});
        asked('CORS fetch', fetch(other + '/open.json').then(text));
        asked('own fetch', fetch('/own.json').then(text));
        asked('own fetch by redirect', fetch('/to-open').then(text));
        asked('fetch in a blank frame', document.getElementById('blank').contentWindow.fetch('/own.json?frame').then(text));
        function worker(name, url) {{
            waiting++;
            var w = new Worker(url);
            w.onmessage = function (e) {{ settled(name, e.data); w.terminate(); }};
            w.onerror = function () {{ settled(name, 'error'); }};
        }}
        worker('worker', '/worker.js');
        worker('worker by redirect', '/to-worker');

        // Cookies
        got['cookies read'] = document.cookie;
        document.cookie = 'written=1';
        document.cookie = 'hidden=stolen';
        got['cookies after writing'] = document.cookie;
        got['cookies of a blank frame'] = document.getElementById('blank').contentDocument.cookie;
        document.cookie = 'deep=1; path=/deep';
        history.pushState(null, '', '/deep/page');
        got['cookies at another address'] = document.cookie;
        var events = new EventSource('/events');
        waiting++;
        events.onmessage = function (e) {{ settled('events', e.data); events.close(); got['cookies after events'] = document.cookie; }};
        try {{ new WebSocket('ws://' + location.host + '/socket'); }} catch (e) {{}}

        finish('/end', function () {{
            got.leaked = leaked;
            got.ran = window.ran || '';
            got.color = getComputedStyle(document.getElementById('styled')).color;
            var width = function (id) {{ return document.getElementById(id).offsetWidth; }};
            got['font used'] = width('webfont') !== width('plain');
            got['JSON used as a font'] = width('nofont') !== width('plain');
            var canvas = document.createElement('canvas');
            canvas.getContext('2d').drawImage(picture, 0, 0);
            // (refused, or nothing was drawn: the green of the image is not there)
            try {{ got.pixels = canvas.getContext('2d').getImageData(0, 0, 1, 1).data[1] ? 'read' : 'unread'; }}
            catch (e) {{ got.pixels = 'unread'; }}
        }});
        </script>""")


def file_page(server):
    return html(f"""<link rel="stylesheet" href="style.css"><link rel="stylesheet" href="../static/above.css">
        <link rel="stylesheet" href="saved.css.download"><link rel="stylesheet" href="css2">
        <link rel="stylesheet" href="../rules.tx%74"><link rel="stylesheet" href="linked.css">
        <p id="styled">styled</p><p id="above"></p><p id="download"></p><p id="css2"></p><p id="encoded"></p><p id="linked"></p>
        <script>{HELPERS}
        var secret = 'nothing', leaked = 'nothing';
        window.onerror = function () {{}};
        asked('fetch', fetch('secret.txt').then(text));
        asked('no-cors fetch', fetch('secret.txt', {{mode: 'no-cors'}}).then(text));
        asked('fetch of an address', fetch(location.href.replace('page.html', 'secret.txt')).then(text));
        asked('fetch of itself', fetch(location.href).then(text));
        xhr('XHR', 'secret.txt');
        element('script', 'script of text', {{src: 'secret.txt'}});
        element('script', 'script of JSON', {{src: 'secret.json'}});
        element('img', 'image outside the folder', {{src: '../outside.png'}});
        element('script', 'script outside the folder', {{src: '../outside.js'}});
        element('img', 'text outside the folder', {{src: '../outside.txt'}});
        element('script', 'text outside the folder as a script', {{src: '../outside.txt'}});
        element('img', 'a device', {{src: 'file:///dev/zero'}});
        element('script', 'settings', {{src: 'env'}});
        // A link is what it leads to: a file outside the folder, or a text
        element('script', 'link out of the folder', {{src: 'linked.js'}});
        element('script', 'folder that is a link', {{src: 'folder/outside.js'}});
        element('script', 'link to a text', {{src: 'text.js'}});
        element('script', 'link in the folder', {{src: 'alias.js'}});
        // What a browser saved with the page may have a name that says nothing
        ['js', 'saved_resource', 'load.php', 'widget.aspx'].forEach(function (name, i) {{
            element('script', 'saved ' + name, {{src: 'page_files/' + name}}); }});
        element('script', 'text saved with the page', {{src: 'page_files/notes.txt'}});
        element('script', 'silent name elsewhere', {{src: 'other_files/js'}});
        ['saved.js.download', 'saved.cjs', 'saved.jsonp'].forEach(function (name) {{ element('script', name, {{src: name}}); }});
        element('img', 'image', {{src: 'image.png'}});
        element('script', 'script', {{src: 'script.js'}});
        sound('sound', 'sound.ogg');
        sound('sound of text', 'secret.txt');
        element('img', 'image from the web', {{src: '{server}/image.png'}});
        asked('fetch from the web', fetch('{server}/own.json').then(text));
        got.cookies = document.cookie;
        finish('{server}/file-end', function () {{
            got.secret = secret;
            got.leaked = leaked;
            got.ran = window.ran || '';
            got.savedRan = [window.savedjsdownload, window.savedcjs, window.savedjsonp].join();
            got.silentRan = (window.silent || []).sort();
            got.refusedColors = ['encoded', 'linked'].map(function (id) {{
                return getComputedStyle(document.getElementById(id)).color; }}).join(' ');
            got.colors = ['styled', 'above', 'download', 'css2'].map(function (id) {{
                return getComputedStyle(document.getElementById(id)).color; }}).join(' ');
        }});
        </script>""")[1]


def small_page(server):
    return html(f"""<link rel="stylesheet" href="style.css"><p id="styled">styled</p><script>{HELPERS}
        var leaked = 'nothing';
        element('script', 'script', {{src: 'script.js'}});
        element('script', 'link out of the folder', {{src: 'linked.js'}});
        element('img', 'image', {{src: 'image.png'}});
        finish('{server}/through-end', function () {{
            got.leaked = leaked;
            got.color = getComputedStyle(document.getElementById('styled')).color;
        }});
        </script>""")[1]


def main():
    if not shutil.which("Xvfb"):
        print("Xvfb is not installed: skipped")
        return 77
    font = subprocess.run(["fc-match", "-f", "%{file}", "monospace"], capture_output=True, text=True).stdout
    with open(font, "rb") as file:
        font = file.read()

    with open(os.path.dirname(os.path.abspath(__file__)) + "/../../resources/whatsnew/cat-nap.ogg", "rb") as file:
        ogg = file.read()

    server = Server()
    site, other = f"http://127.0.0.1:{server.port}", f"http://localhost:{server.port}"
    routes = server.routes
    javascript, cors = [("Content-Type", "text/javascript")], [("Access-Control-Allow-Origin", "*")]
    data = [("Content-Type", "application/json")]
    headers, page = web_page(other)
    routes["/start"] = (headers + [("Set-Cookie", "plain=1; Path=/"), ("Set-Cookie", "hidden=server; HttpOnly; Path=/"),
                                   ("Set-Cookie", "strict=1; SameSite=Strict; Path=/")], page)
    routes["/secret.json"] = (data, "leaked = 'secret'")   # (it would even run)
    routes["/secret.html"] = ([("Content-Type", "text/html")], "leaked = 'secret'")
    routes["/open.json"] = (data + cors, "open")
    routes["/own.json"] = (data, "own")
    routes["/image.png"] = ([("Content-Type", "image/png")], png(7, 5))
    routes["/script.js"] = (javascript, "window.ran = 'yes'")
    routes["/style.css"] = ([("Content-Type", "text/css")], "#styled { color: rgb(1, 2, 3) }")
    routes["/font.ttf"] = ([("Content-Type", "font/ttf")], font)
    routes["/sound.wav"] = ([("Content-Type", "audio/wav")], wav())
    routes["/worker.js"] = (javascript + cors, "postMessage('works')")
    for name, target in (("secret", "/secret.json?redirected"), ("image", "/image.png?redirected"),
                         ("open", "/open.json?redirected"), ("worker", "/worker.js?redirected")):
        routes["/to-" + name] = lambda request, target=target: (302, [("Location", other + target)], "")
    # The answer to /events sets a cookie, so it waits until the page's WebSocket has asked with those it had
    socket_asked = threading.Event()

    def events(request):
        socket_asked.wait(20)
        return 200, [("Content-Type", "text/event-stream"), ("Set-Cookie", "stream=1; Path=/")], "data: event\n\n"

    def socket(request):
        socket_asked.set()
        return 404, [("Content-Type", "text/plain")], "no WebSocket here"
    routes["/events"], routes["/socket"] = events, socket
    routes["/end"] = routes["/file-end"] = routes["/through-end"] = ([("Content-Type", "text/plain")], "ok")

    folder = tempfile.mkdtemp(prefix="zepra-broker-")
    try:
        os.mkdir(folder + "/saved")
        os.mkdir(folder + "/static")
        os.mkdir(folder + "/saved/page_files")
        os.mkdir(folder + "/saved/other_files")
        for link, target in (("saved/linked.js", "../outside.js"), ("saved/folder", ".."), ("saved/text.js", "secret.txt"),
                             ("saved/alias.js", "script.js"), ("saved/linked.css", "../rules.txt"), ("through", "saved")):
            os.symlink(target, f"{folder}/{link}")
        silent = "(window.silent = window.silent || []).push(document.currentScript.src.split('/').pop());"
        for name, body in (("saved/page.html", file_page(site)), ("saved/secret.txt", "secret = 'read'"),
                           ("saved/secret.json", "leaked = 'secret'"), ("saved/image.png", png(7, 5)), ("saved/sound.ogg", ogg),
                           ("saved/script.js", "window.ran = 'yes'"), ("saved/style.css", "#styled { color: rgb(1, 2, 3) }"),
                           ("saved/saved.js.download", "savedjsdownload = 1"), ("saved/saved.cjs", "savedcjs = 2"),
                           ("saved/saved.jsonp", "savedjsonp = 3"), ("saved/env", "leaked = 'settings'"),
                           ("saved/saved.css.download", "#download { color: rgb(1, 2, 5) }"),
                           ("saved/css2", "#css2 { color: rgb(1, 2, 6) }"),
                           ("rules.txt", "#encoded, #linked { color: rgb(1, 2, 7) }"),
                           ("saved/page_files/js", silent), ("saved/page_files/saved_resource", silent),
                           ("saved/page_files/load.php", silent), ("saved/page_files/widget.aspx", silent),
                           ("saved/page_files/notes.txt", "leaked = 'notes'"), ("saved/other_files/js", "leaked = 'other files'"),
                           ("saved/small.html", small_page(site)),
                           ("static/above.css", "#above { color: rgb(1, 2, 4) }"),
                           ("outside.png", png(7, 5)), ("outside.js", "leaked = 'outside'"), ("outside.txt", "leaked = 'text'")):
            with open(f"{folder}/{name}", "wb") as file:
                file.write(body.encode() if isinstance(body, str) else body)
        with Display() as display:
            log = browse(sys.argv[1], display, site + "/start", lambda: server.seen("/end"))
            log += browse(sys.argv[1], display, f"file://{folder}/saved/page.html", lambda: server.seen("/file-end"))
            # The page's own folder may be reached through a link
            log += browse(sys.argv[1], display, f"file://{folder}/through/small.html", lambda: server.seen("/through-end"))
    finally:
        shutil.rmtree(folder, ignore_errors=True)
    if not all(server.seen(end) for end in ("/end", "/file-end", "/through-end")):
        print(log[-5000:])
        print("FAILED: a page did not finish")
        return 1

    checks = Checks()
    got = json.loads(server.seen("/end")[0].body)
    for name in ("image of JSON", "script of JSON", "script of HTML", "style of JSON", "image by redirect",
                 "script by redirect", "sound of JSON", "local image", "worker by redirect"):
        checks.equal(f"another site's data: {name}", got.get(name), "error")
    for name in ("fetch", "fetch by redirect", "same-origin fetch", "local file"):
        checks.equal(f"another site's data: {name}", got.get(name), "refused TypeError")
    checks.equal("a no-cors fetch says nothing", got.get("no-cors fetch"), "0")
    checks.equal("XHR says nothing", got.get("XHR"), "error 0")
    checks.equal("none of it ran", got.get("leaked"), "nothing")
    checks.equal("nor told by an error message", got.get("scriptError"), None)
    checks.equal("nor became a font", got.get("JSON used as a font"), False)
    checks.equal("the pixels of its image stay unread", got.get("pixels"), "unread")

    checks.equal("an ordinary cross-site image", got.get("image"), "load 7")
    checks.equal("an own image", got.get("own image"), "load 7")
    checks.equal("an image that redirects to another site", got.get("own image by redirect"), "load 7")
    checks.equal("an ordinary cross-site script", (got.get("script"), got.get("ran")), ("load", "yes"))
    checks.equal("an ordinary cross-site style sheet", (got.get("style"), got.get("color")), ("load", "rgb(1, 2, 3)"))
    checks.equal("an ordinary cross-site font", got.get("font used"), True)
    checks.equal("ordinary cross-site sound", got.get("sound"), "load")
    checks.equal("a fetch that CORS allows", got.get("CORS fetch"), "open")
    checks.equal("a fetch of its own", got.get("own fetch"), "own")
    checks.equal("a redirect that CORS allows", got.get("own fetch by redirect"), "open")
    checks.equal("a fetch of the blank frame in the page", got.get("fetch in a blank frame"), "own")
    checks.equal("a worker", got.get("worker"), "works")

    def names(cookies):
        return sorted(c.split("=", 1)[0].strip() for c in (cookies or "").split(";"))

    checks.equal("document.cookie hides HttpOnly", names(got.get("cookies read")), ["plain", "strict"])
    checks.equal("document.cookie writes", names(got.get("cookies after writing")), ["plain", "strict", "written"])
    checks.equal("a blank frame has the page's cookies", names(got.get("cookies of a blank frame")),
                 ["plain", "strict", "written"])
    checks.equal("cookies follow the page's address", names(got.get("cookies at another address")),
                 ["deep", "plain", "strict", "written"])
    everything = ["hidden", "plain", "strict", "written"]
    for path, what in (("/events", "an EventSource"), ("/socket", "a WebSocket")):
        checks.equal(f"{what} sends the page's cookies", [r.cookies() for r in server.seen(path)], [everything])
    checks.equal("an EventSource stores cookies", (got.get("events"), "stream" in names(got.get("cookies after events"))),
                 ("event", True))
    own = [r for r in server.requests if r.host.startswith("127.") and r.path == "/own.json" and r.cookies()]
    checks.equal("own requests carry them, HttpOnly and all", {tuple(r.cookies()) for r in own} and
                 all({"hidden", "plain", "strict"} <= set(r.cookies()) for r in own), True)
    checks.equal("the hidden one is still the server's",
                 {c for r in own for c in r.headers["Cookie"].split("; ") if c.startswith("hidden")}, {"hidden=server"})
    checks.equal("nothing was left waiting", got.get("unsettled"), 0)

    got = json.loads(server.seen("/file-end")[0].body)
    for name in ("fetch", "no-cors fetch", "fetch of an address", "fetch of itself", "fetch from the web"):
        checks.equal(f"a local page: {name}", got.get(name), "refused TypeError")
    checks.equal("a local page: XHR", got.get("XHR"), "error 0")
    for name in ("script of text", "script of JSON", "sound of text", "script outside the folder", "text outside the folder",
                 "text outside the folder as a script", "a device", "settings", "link out of the folder", "folder that is a link",
                 "link to a text", "text saved with the page", "silent name elsewhere"):
        checks.equal(f"a local page: {name}", got.get(name), "error")
    checks.equal("a local page ran none of them", (got.get("secret"), got.get("leaked")), ("nothing", "nothing"))
    checks.equal("a local page shows the image next to it", got.get("image"), "load 7")
    checks.equal("a local page shows an image from a folder above", got.get("image outside the folder"), "load 7")
    checks.equal("a saved page runs its scripts, whatever the browser that saved it called them",
                 ([got.get(name) for name in ("saved.js.download", "saved.cjs", "saved.jsonp")], got.get("savedRan")),
                 (["load"] * 3, "1,2,3"))
    checks.equal("scripts saved with the page under names that say nothing run",
                 [got.get("saved " + name) for name in ("js", "saved_resource", "load.php", "widget.aspx")] + [got.get("silentRan")],
                 ["load"] * 4 + [["js", "load.php", "saved_resource", "widget.aspx"]])
    checks.equal("a link to a script in the folder is one", got.get("link in the folder"), "load")
    checks.equal("a text is no style sheet, by an encoded name or through a link", "rgb(1, 2, 7)" in got.get("refusedColors"), False)
    checks.equal("a local page runs the script next to it", (got.get("script"), got.get("ran")), ("load", "yes"))
    checks.equal("a local page plays the sound next to it", got.get("sound"), "load")
    checks.equal("a local page has the styles next to it, in a folder above, and with a name that says nothing",
                 got.get("colors"), "rgb(1, 2, 3) rgb(1, 2, 4) rgb(1, 2, 5) rgb(1, 2, 6)")
    checks.equal("a local page shows an image from the web", got.get("image from the web"), "load 7")
    checks.equal("a local page has no cookies", got.get("cookies"), "")
    checks.equal("a local page: nothing was left waiting", got.get("unsettled"), 0)

    got = json.loads(server.seen("/through-end")[0].body)
    checks.equal("a page in a folder that is a link has the files next to it", [got.get(k) for k in ("script", "image", "color")],
                 ["load", "load 7", "rgb(1, 2, 3)"])
    checks.equal("and none outside the folder", [got.get("link out of the folder"), got.get("leaked")], ["error", "nothing"])
    if checks.failed:
        print("\n".join(line for line in log.splitlines() if "[Security]" in line or "[JS" in line)[-4000:])
    return 1 if checks.failed else 0


sys.exit(main())
