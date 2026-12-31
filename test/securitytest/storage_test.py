#!/usr/bin/env python3
# Copyright (c) 2026 KetiveeAI. All rights reserved.
# Licensed under KPL-2.0. See LICENSE file for details.
"""storage_test.py BROWSER: whose localStorage, sessionStorage and databases a
page gets (exit 77: no Xvfb, skipped).

What the pages report decides. 127.0.0.1 and localhost are two origins. The
walk with two tabs works the browser with the mouse and keyboard, and is left
out without libXtst.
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
from harness import Checks, Display, Server, browse, html

BROWSER = sys.argv[1]
OK = ([("Content-Type", "text/plain")], "ok")

SCRIPT = """<script>
    function nameOf(f) { try { return String(f()); } catch (e) { return e.name; } }
    function tell(path, what) { fetch(path, {method: 'POST', body: JSON.stringify(what)}); }
    // Puts `value` in the database `name`, or reads what is there; then(what it has, or the error's name)
    function database(name, value, then) {
        var request;
        try { request = indexedDB.open(name, 1); } catch (e) { then(e.name); return; }
        request.onupgradeneeded = function () { request.result.createObjectStore('s'); };
        request.onerror = function () { then(request.error.name); };
        request.onsuccess = function () {
            var db = request.result, t = db.transaction('s', value ? 'readwrite' : 'readonly'), s = t.objectStore('s'), got;
            if (value) s.put(value, 'k'); else got = s.get('k');
            t.oncomplete = function () { var had = value || String(got.result); db.close(); then(had); };
        };
    }
    // What the document has under the names the page around it uses
    function look(then) {
        var out = {local: nameOf(function () { return localStorage.getItem('k'); }),
                   session: nameOf(function () { return sessionStorage.getItem('k'); })};
        database('d', null, function (had) { out.database = had; then(out); });
    }
    var heard = [];
    addEventListener('storage', function (e) {
        heard.push([e.key, e.newValue, e.url.replace(/^.*\\//, '/'), e.storageArea === localStorage ? 'local' : 'session', e.isTrusted].join(' ')); });
</script>"""


class Walk:
    """A server with the routes of one walk"""

    def __init__(self):
        self.server = Server()
        self.site, self.other = f"http://127.0.0.1:{self.server.port}", f"http://localhost:{self.server.port}"
        self.server.routes.update({path: OK for path in ("/end", "/ready", "/heard", "/second-saw")})

    def page(self, path, body):
        self.server.routes[path] = html(SCRIPT + body.replace("SITE", self.site).replace("OTHER", self.other))

    def posted(self, path):
        return [json.loads(r.body) for r in self.server.seen(path) if r.method == "POST"]

    def go(self, display, finished=None):
        log = browse(BROWSER, display, self.site + "/page", finished or (lambda: self.server.seen("/end")))
        posted = self.posted("/end")
        if not posted:
            print(f"no /end; the end of the browser's log:\n{log[-3000:]}")
            return {}
        return posted[0]


def frames(display, checks):
    """One page's frames: its origin's, another's, sandboxed ones, and an error page"""
    w = Walk()
    # Each tells what it has, and when asked what it heard
    says = """<script>look(function (out) {
        var asked = 0;
        onmessage = function () { parent.postMessage([NAME, out, heard, ++asked], '*'); };
        onmessage();
    });</script>"""
    # What a document made from a Blob by a page with `CSP: sandbox` gets of the site that served the page
    blob = """<script>
        new BroadcastChannel('c').onmessage = function (e) { heard.push('channel ' + e.data); };
        fetch('SITE/secret').then(function (r) { return r.text(); }).catch(function () { return 'refused'; }).then(function (secret) {
            look(function (out) {
                out.secret = secret;
                var asked = 0;
                onmessage = function () { parent.postMessage(['upload', out, heard, ++asked], '*'); };
                onmessage();
            });
        });</script>"""

    def no_answer(request):
        raise SystemExit   # (the connection closes without an answer)
    w.server.routes["/broken"] = no_answer
    for name in ("same", "other", "boxed", "own-box"):
        w.page("/" + name, says.replace("NAME", f"'{name}'"))
    w.server.routes["/secret"] = [("Content-Type", "text/plain")], "secret"
    w.page("/upload", "<textarea id=blob hidden>" + (SCRIPT + blob).replace("&", "&amp;").replace("<", "&lt;") + """</textarea><script>
        location = URL.createObjectURL(new Blob([document.getElementById('blob').value], {type: 'text/html'}));</script>""")
    headers, body = w.server.routes["/upload"]
    w.server.routes["/upload"] = headers + [("Content-Security-Policy", "sandbox allow-scripts")], body
    # A frame of the other origin (which has no 'k') around one that this page makes blank
    w.page("/nest", "<iframe src='/empty'></iframe>")
    w.page("/empty", "")
    inline = (SCRIPT + says).replace("&", "&amp;").replace("<", "&lt;")
    w.page("/page", "<textarea id=inline hidden>" + inline + """</textarea><script>
        localStorage.setItem('k', 'l'); sessionStorage.setItem('k', 's');
        var said = {}, broken = null, nest = null, channel = new BroadcastChannel('c');
        onmessage = function (e) { said[e.data[0]] = e.data.slice(1); };
        function frame(attributes) {
            var f = document.createElement('iframe');
            for (var name in attributes) f.setAttribute(name, attributes[name]);
            document.body.appendChild(f);
            return f;
        }
        database('d', 'in the database', function () {
            frame({src: '/same'}); frame({src: 'OTHER/other'}); frame({src: '/boxed', sandbox: 'allow-scripts'});
            frame({src: '/own-box', sandbox: 'allow-scripts allow-same-origin'});
            frame({srcdoc: document.getElementById('inline').value.replace('NAME', "'srcdoc'")});
            frame({srcdoc: document.getElementById('inline').value.replace('NAME', "'boxed srcdoc'"), sandbox: 'allow-scripts'});
            frame({src: '/upload'});
            broken = frame({src: '/broken'});
            nest = frame({src: 'OTHER/nest'});
            nest.onload = function () { nest.contentWindow.frames[0].location = 'about:blank'; };
            // (300 looks of 50 ms at most)
            function wait(done, then) {
                var n = 0, timer = setInterval(function () { if (done() || ++n >= 300) { clearInterval(timer); then(); } }, 50); }
            function answered(times) {
                var names = Object.keys(said);
                return names.length === 7 && names.every(function (name) { return said[name][2] >= times; }); }
            function inBlank(name) { return nameOf(function () { return nest.contentWindow.frames[0][name].getItem('k'); }); }
            wait(function () { return answered(1) && inBlank('localStorage') === 'l'; }, function () {
                localStorage.setItem('later', 1);
                channel.postMessage('later');
                // Time to hear what they should not; what they should hear comes before the question
                setTimeout(function () {
                    for (var i = 0; i < frames.length; i++) frames[i].postMessage(0, '*');
                    wait(function () { return answered(2); }, end);
                }, 500);
            });
            function end() {
                said.broken = ['localStorage', 'sessionStorage', 'indexedDB'].map(function (name) {
                    return nameOf(function () { return broken.contentWindow[name]; }); });
                said.own = heard;
                said.blank = [inBlank('localStorage'), inBlank('sessionStorage')];
                tell('/end', said);
            }
        });</script>""")
    got = w.go(display)
    has = {"local": "l", "session": "s", "database": "in the database"}
    refused = {name: "SecurityError" for name in has}

    def looked(name):
        return (got.get(name) or [None])[0]

    def events(name):
        return [e for e in (got.get(name) or [None, []])[1] if e.startswith("later")]
    checks.equal("a frame of the origin has the page's data", looked("same"), has)
    checks.equal("so has one whose sandbox keeps the origin", looked("own-box"), has)
    checks.equal("and a srcdoc frame", looked("srcdoc"), has)
    checks.equal("another origin has none of it", looked("other"), {"local": "null", "session": "null", "database": "undefined"})
    checks.equal("a sandboxed frame may not even ask", looked("boxed"), refused)
    checks.equal("nor a sandboxed srcdoc frame", looked("boxed srcdoc"), refused)
    checks.equal("nor what an upload with `CSP: sandbox` makes of itself", looked("upload"), dict(refused, secret="refused"))
    checks.equal("which hears nothing of the site either", (got.get("upload") or [None, None])[1], [])
    checks.equal("a blank page has the data of the page that made it, not of the one around", got.get("blank"), ["l", "s"])
    checks.equal("an error page is not of the origin it was asked from", got.get("broken"), ["SecurityError"] * 3)
    checks.equal("the frames of the origin hear of a change", [events(n) for n in ("same", "own-box", "srcdoc")], [["later 1 /page local true"]] * 3)
    checks.equal("the others and the page itself do not", [events("other"), events("boxed"), got.get("own")], [[], [], []])


def tabs(display, checks):
    """Two tabs of one origin, and what the second saves as it is closed"""
    try:
        ctypes.CDLL("libXtst.so.6")
    except OSError:
        print("skip two tabs (libXtst is not installed)")
        return
    import xkeys
    w = Walk()
    w.page("/page", """<div style="height:700px">click</div><iframe src="OTHER/other"></iframe><script>
        localStorage.setItem('k', 'first'); sessionStorage.setItem('k', 'opener');
        var leaked = [];
        onmessage = function (e) { leaked.push(e.data); };
        addEventListener('storage', function (e) {
            if (e.key === 'saved') setTimeout(function () { tell('/end', {heard: heard, saved: localStorage.getItem('saved'), leaked: leaked,
                                                                         session: sessionStorage.getItem('k')}); }, 500);
            else tell('/heard', e.key);
        });
        document.addEventListener('click', function () { window.open('/second'); }, {once: true});
        onload = function () { setTimeout(function () { tell('/ready', 1); }, 500); };</script>""")
    w.page("/other", "<script>addEventListener('storage', function (e) { parent.postMessage(e.key, '*'); });</script>")
    w.page("/second", """<script>
        document.addEventListener('visibilitychange', function () {
            if (!document.hidden) return;
            alert('stay');   // (not shown: it would hold up what follows)
            localStorage.setItem('saved', document.visibilityState);
        });
        onload = function () {
            tell('/second-saw', [localStorage.getItem('k'), sessionStorage.getItem('k')]);
            sessionStorage.setItem('k', 'second');
            setTimeout(function () { localStorage.setItem('from', 'second'); }, 300);
        };</script>""")
    state = {"clicked": False, "closed": False}

    def finished():
        if not state["clicked"] and w.server.seen("/ready"):
            state["clicked"] = True
            screen = xkeys.X(display.name)
            screen.focus_browser()
            time.sleep(0.3)
            screen.click(640, 450)
        if not state["closed"] and w.server.seen("/heard"):
            state["closed"] = True
            time.sleep(0.5)
            screen = xkeys.X(display.name)
            screen.focus_browser()
            screen.combo("ctrl+w")
        return w.server.seen("/end")
    got = w.go(display, finished)
    checks.equal("the second tab has the origin's data and a copy of the opener's session", w.posted("/second-saw"), [["first", "opener"]])
    checks.equal("the tab behind hears of a change", w.posted("/heard"), ["from"])
    checks.equal("a page that is closed can save when it is hidden", got.get("saved"), "hidden")
    checks.equal("the first tab heard both, and nothing of the other's session", got.get("heard"),
                 ["from second /second local true", "saved hidden /second local true"])
    checks.equal("each tab has its own session", got.get("session"), "opener")
    checks.equal("another origin heard nothing", got.get("leaked"), [])


WALKS = (frames, tabs)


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
