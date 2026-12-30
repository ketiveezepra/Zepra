#!/usr/bin/env python3
# Copyright (c) 2026 KetiveeAI. All rights reserved.
# Licensed under KPL-2.0. See LICENSE file for details.
"""broker_answers_test.py BROWSER: what a page learns from an answer that the
network and cookie broker lets through (exit 77: no Xvfb, skipped).

Repeated response headers count, all of them; the errors of another site's
script stay that site's; a refusal does not say what a redirect led to; and
what a POST changed is asked for again.
"""

import json
import shutil
import sys

sys.path.insert(0, __file__.rsplit("/", 1)[0])
from harness import HELPERS, Checks, Display, Server, browse, html

BROWSER = sys.argv[1]
TEXT, SCRIPT = ("Content-Type", "text/plain"), ("Content-Type", "text/javascript")
KEEP = ("Cache-Control", "max-age=600")
NOTHING = ["Script error.", "", 0, 0, None]


def walk(display, server, url):
    log = browse(BROWSER, display, url, lambda: server.seen("/end"))
    if not server.seen("/end"):
        print(f"no /end; the end of the browser's log:\n{log[-3000:]}")
        return {}
    return json.loads(server.seen("/end")[0].body)


def headers(display, checks):
    server = Server()
    site, other = f"http://127.0.0.1:{server.port}", f"http://localhost:{server.port}"
    routes = server.routes
    allow = [("Access-Control-Allow-Origin", site), ("Access-Control-Allow-Credentials", "true")]
    partner = ("Access-Control-Allow-Origin", "https://partner.test")
    routes["/one"] = ([TEXT] + allow, "read")
    routes["/two-last"] = ([TEXT, partner] + allow, "read")
    routes["/two-first"] = ([TEXT] + allow + [partner], "read")
    routes["/exposed"] = ([TEXT, ("X-A", "1"), ("X-B", "2"), ("X-C", "3"), ("Access-Control-Expose-Headers", "X-A"),
                           ("Access-Control-Expose-Headers", "X-B")] + allow, "")
    routes["/sniffed.js"] = ([TEXT, ("X-Content-Type-Options", "nosniff"), ("X-Content-Type-Options", "other")], "window.sniffed = 1")
    routes["/list"] = ([TEXT, ("X-List", "a"), ("X-List", "b"), ("Set-Cookie", "c1=1"), ("Set-Cookie", "c2=2; Path=/")], "")
    routes["/kind"] = lambda r: (200, [TEXT, KEEP, ("Vary", "X-Kind"), ("Vary", "Accept-Encoding")], r.headers.get("X-Kind", ""))

    def fresh(request):
        if request.headers.get("If-None-Match") == '"1"':
            return 304, [("ETag", '"1"'), ("Cache-Control", "no-cache"), ("X-List", "c"), ("X-List", "d")], ""
        return 200, [TEXT, ("ETag", '"1"'), ("Cache-Control", "no-cache"), ("X-List", "a"), ("X-List", "b"), ("X-Kept", "k")], "body"
    routes["/fresh"] = fresh

    count = {"list": 0, "framed": 0}

    def counted(name):
        def answer(request):
            if request.method == "GET":
                count[name] += 1
                return 200, [("Content-Type", "text/html"), KEEP], str(count[name])
            return 200, [("Content-Type", "text/html")], "<script>parent.saved()</script>"
        return answer
    routes["/things"], routes["/framed-things"] = counted("list"), counted("framed")
    routes["/save"] = lambda r: (303, [("Location", "/things")], "")

    # Who may frame a page: the strictest header counts, wherever it stands
    self_only, nobody = ("Content-Security-Policy", "frame-ancestors 'self'"), ("Content-Security-Policy", "frame-ancestors 'none'")
    rest, same, deny = ("Content-Security-Policy", "default-src * 'unsafe-inline'"), ("X-Frame-Options", "SAMEORIGIN"), ("X-Frame-Options", "DENY")
    frames = {"policy-self": [self_only, rest], "policy-none-first": [nobody, rest], "policy-none-last": [rest, nobody],
              "options-same": [same, same], "options-deny-first": [deny, same], "options-deny-last": [same, deny]}
    for name, extra in frames.items():
        kind, page = html(f"<script>parent.postMessage('{name}', '*'); fetch('/ran-{name}');</script>")
        routes["/" + name] = (kind + extra, page)
        routes["/ran-" + name] = ([TEXT], "ok")

    # A form in another site's frame changes what that frame has stored
    routes["/form"] = html("""<iframe name="target"></iframe><form method="post" action="/framed-things" target="target"></form><script>
        function get() { return fetch('/framed-things').then(function (r) { return r.text(); }); }
        var first, before;
        function saved() { get().then(function (now) { parent.postMessage([first, before, now], '*'); }); }
        get().then(function (t) { first = t; return get(); }).then(function (t) { before = t; document.forms[0].submit(); });</script>""")
    # The text of getAllResponseHeaders() is parsed by line and lowercase name
    asks = """function ask(done) { var x = new XMLHttpRequest(); x.open('GET', '/total');
        x.onload = function () { done(x.getAllResponseHeaders().split('\\r\\n').filter(function (l) { return /^(content-type|link|x-total)/i.test(l); })); };
        x.send(); }"""
    routes["/total"] = ([("X-Total-Count", "42"), ("Link", "<a>"), ("Content-Type", "application/json"), ("Link", "<b>")], "{}")
    routes["/asks.js"] = ([("Content-Type", "text/javascript")], asks + "ask(function (l) { postMessage(l); });")
    routes["/end"] = ([TEXT], "ok")
    routes["/start"] = html(f"""{''.join(f'<iframe src="/{name}"></iframe>' for name in frames)}<iframe src="{other}/form"></iframe>
        <script>{HELPERS}
        var other = '{other}';
        waiting++;
        window.onmessage = function (e) {{ if (Array.isArray(e.data)) settled('form in a frame', e.data); }};
        ['/one', '/two-last', '/two-first'].forEach(function (p) {{
            asked(p, fetch(other + p, {{credentials: 'include'}}).then(text)); }});
        asked('exposed', fetch(other + '/exposed', {{credentials: 'include'}}).then(function (r) {{
            return [r.headers.get('x-a'), r.headers.get('x-b'), r.headers.get('x-c')]; }}));
        {asks}
        waiting += 2;
        ask(function (l) {{ settled('lines', l); }});
        new Worker('/asks.js').onmessage = function (e) {{ settled('lines in a worker', e.data); }};
        element('script', 'sniffed', {{src: other + '/sniffed.js'}});
        asked('list', fetch('/list').then(function (r) {{
            var each = [];
            r.headers.forEach(function (v, k) {{ if (k === 'x-list') each.push(v); }});
            return [r.headers.get('x-list'), each, document.cookie.split('; ').sort().join()]; }}));
        function kind(k) {{ return fetch('/kind', {{headers: {{'X-Kind': k}}}}).then(text); }}
        asked('kinds', kind('a').then(function (a) {{ return kind('b').then(function (b) {{ return kind('b').then(function (c) {{ return [a, b, c]; }}); }}); }}));
        function fresh() {{ return fetch('/fresh').then(function (r) {{ return r.text().then(function (t) {{
            return [r.status, t, r.headers.get('x-list'), r.headers.get('x-kept')]; }}); }}); }}
        asked('fresh', fresh().then(function (a) {{ return fresh().then(function (b) {{ return [a, b]; }}); }}));
        function things() {{ return fetch('/things').then(text); }}
        asked('things', things().then(function (a) {{
            return things().then(function (b) {{
                return fetch('/save', {{method: 'POST'}}).then(text).then(function (c) {{
                    return things().then(function (d) {{ return [a, b, c, d]; }}); }}); }}); }}));
        finish('/end', function () {{ got.ran = window.sniffed || 0; }});
        </script>""")
    got = walk(display, server, site + "/start")
    checks.equal("one allowed origin lets the page read", got.get("/one"), "read")
    checks.equal("two do not, in either order", [got.get("/two-last"), got.get("/two-first")], ["refused TypeError"] * 2)
    checks.equal("two lists of exposed headers are one", got.get("exposed"), ["1", "2", None])
    checks.equal("nosniff counts though another value follows", [got.get("sniffed"), got.get("ran")], ["error", 0])
    checks.equal("a repeated header is joined, and each cookie is kept", got.get("list"), ["a, b", ["a, b"], "c1=1,c2=2"])
    for where in ("lines", "lines in a worker"):
        checks.equal(f"getAllResponseHeaders(): sorted, lowercase, repeated ones joined ({where})", got.get(where),
                     ["content-type: application/json", "link: <a>, <b>", "x-total-count: 42"])
    checks.equal("both Vary headers count for a stored answer", got.get("kinds"), ["a", "b", "b"])
    checks.equal("an answer that is still fresh gets the new headers and keeps the rest", got.get("fresh"),
                 [[200, "body", "a, b", "k"], [200, "body", "c, d", "k"]])
    checks.equal("what a POST changed is asked for again after its redirect, and stored", got.get("things"), ["1", "1", "2", "2"])
    checks.equal("so it is after a form in another site's frame", got.get("form in a frame"), ["1", "1", "2"])
    checks.equal("the strictest framing header counts", [n for n in frames if server.seen("/ran-" + n)], ["policy-self", "options-same"])


# What goes wrong in this script, now and later: WHO in every message
FAILS = """(function () {
    function fail(what) { throw new Error('WHO ' + what); }
    window.addEventListener('probe', function () { fail('listener'); });
    setTimeout(function () { fail('timer'); }, 0);
    setTimeout("throw new Error('WHO text timer')", 0);
    eval("setTimeout(function () { throw new Error('WHO eval'); }, 0)");
    new Function("setTimeout(function () { throw 'WHO made function'; }, 0)")();
    requestAnimationFrame(function () { fail('frame'); });
    queueMicrotask(function () { fail('microtask'); });
    [1].forEach.call([1], function () { setTimeout(function () { null.WHO; }, 0); });
    var node = document.createElement('p');
    new MutationObserver(function () { fail('observer'); }).observe(node, {attributes: true});
    node.id = 'x';
    var channel = new MessageChannel();
    channel.port1.onmessage = function () { fail('port'); };
    channel.port2.postMessage(1);
    if (window.PerformanceObserver) {
        // (once: the next script's mark may come in the same turn or in a later one)
        new PerformanceObserver(function (list, self) { self.disconnect(); fail('entries'); }).observe({entryTypes: ['mark']});
        performance.mark('WHO');
    }
    Promise.reject(new Error('WHO rejection'));
    Promise.resolve().then(function () { fail('then'); });
    Promise.resolve().then(function () { fail('passed on'); }).then(function () {}).finally(function () {});
    Promise.all([Promise.resolve().then(function () { fail('all'); })]);
    (async function () { await null; fail('async'); })();
    new Promise(function () { fail('executor'); });
    window.WHO_call = function () { fail('call'); };
    window.WHO_async = async function () { fail('called async'); };
    reportError(new Error('WHO reported'));
    fail('script');
})();"""
THROWN = sorted(["listener", "timer", "text timer", "eval", "made function", "frame", "microtask", "observer", "port", "entries", "reported",
                 "script"])
REJECTED = sorted(["rejection", "then", "passed on", "all", "async", "executor", "called async"])


def errors(display, checks):
    """The same script from the site, from another that allows the page to read it, and from one that does not"""
    server = Server()
    site, other = f"http://127.0.0.1:{server.port}", f"http://localhost:{server.port}"
    routes = server.routes
    routes["/own.js"] = ([SCRIPT], FAILS.replace("WHO", "own"))
    routes["/open.js"] = ([SCRIPT, ("Access-Control-Allow-Origin", "*")], FAILS.replace("WHO", "open"))
    routes["/closed.js"] = ([SCRIPT], FAILS.replace("WHO", "closed"))
    routes["/moved.js"] = lambda r: (302, [("Location", other + "/closed.js?moved")], "")
    routes["/name.js"] = ([SCRIPT], "\n\nclosedToken;")
    routes["/syntax.js"] = ([SCRIPT], '{"user": "closedJson", "b": 1}')
    routes["/fine.js"] = ([SCRIPT], "self.fine = 1;")
    routes["/later.js"] = ([SCRIPT], "setTimeout(function () { throw new Error('closed later'); }, 0);")
    routes["/own-later.js"] = ([SCRIPT], "setTimeout(function () { throw new Error('own later'); }, 0);")
    routes["/own-now.js"] = ([SCRIPT], "throw new RangeError('own now');")
    routes["/worker.js"] = ([SCRIPT], f"""
        var told = [], errors = [];
        self.onerror = function (m, f, l, c, e) {{ errors.push([m, f, l, c, e && String(e)]); }};
        ['{other}/fine.js', '{other}/name.js', '{other}/syntax.js', '{other}/now.js', '/own-now.js'].forEach(function (url) {{
            try {{ importScripts(url); told.push('ran'); }}
            catch (e) {{ told.push(e.name + (e instanceof DOMException ? '' : ' ' + e.message) + (/closed/.test(e.message + e.stack) ? ' closed' : '')); }}
        }});
        importScripts('{other}/later.js');
        setTimeout(function () {{ importScripts('/own-later.js'); }}, 50);
        setTimeout(function () {{ postMessage([told, errors, self.fine]); }}, 300);""")
    routes["/now.js"] = ([SCRIPT], "throw new Error('closedThrown');")
    for name, target in (("data", "data:text/plain,x"), ("file", "file:///etc/hostname"), ("loop", "/to-loop"), ("app", "tel:1")):
        routes["/to-" + name] = lambda r, target=target: (302, [("Location", target)], "")
    routes["/end"] = ([TEXT], "ok")
    routes["/start"] = html(f"""<script>{HELPERS}
        var other = '{other}', handler = [], events = [], rejections = [], stolen = [];
        window.onerror = function (m, f, l, c, e) {{ handler.push([m, f, l, c, e && String(e)]); }};
        window.addEventListener('error', function (e) {{ if (e.message) events.push([e.message, e.filename, e.lineno, e.colno, e.error && String(e.error)]); }});
        window.addEventListener('unhandledrejection', function (e) {{ rejections.push(String(e.reason)); }});
        </script>
        <script src="/own.js"></script>
        <script src="{other}/open.js" crossorigin></script>
        <script src="{other}/closed.js"></script>
        <script src="/moved.js"></script>
        <script>
        element('script', 'closed with crossorigin', {{src: other + '/closed.js?cors', crossOrigin: 'anonymous'}});
        element('script', 'name', {{src: other + '/name.js'}});
        element('script', 'syntax', {{src: other + '/syntax.js'}});
        window.dispatchEvent(new Event('probe'));
        // What the page calls itself, it may catch
        try {{ closed_call(); }} catch (e) {{ got.caught = String(e); }}
        ['own', 'open', 'closed'].forEach(function (who) {{ window[who + '_async'](); }});
        // Its own reportError sees nothing of what the browser reports
        window.reportError = function (e) {{ stolen.push(String(e)); }};

        ['data', 'file', 'loop', 'app'].forEach(function (name) {{
            waiting++;
            fetch(other + '/to-' + name, {{mode: 'no-cors'}}).then(function () {{ settled('to ' + name, 'answered'); }},
                                                                  function (e) {{ settled('to ' + name, e.name + ': ' + e.message); }});
        }});
        waiting += 2;
        var worker = new Worker('/worker.js'), workerErrors = [];
        worker.onerror = function (e) {{ workerErrors.push([e.message, e.filename, e.lineno]); }};
        worker.onmessage = function (e) {{ settled('worker', e.data); }};
        setTimeout(function () {{ settled('time', 'over'); }}, 1500);
        finish('/end', function () {{
            got.handler = handler; got.events = events; got.rejections = rejections; got.stolen = stolen; got.workerErrors = workerErrors;
        }});
        </script>""")
    got = walk(display, server, site + "/start")
    handler, rejections = got.get("handler", []), got.get("rejections", [])

    def told(who, messages):
        return sorted(m.split(who + " ", 1)[1] for m in messages if who + " " in m)
    for who, name in (("own", "the site's own"), ("open", "an open")):
        checks.equal(f"{name} script's errors are the page's to read", told(who, [h[0] for h in handler]), THROWN)
        checks.equal(f"{name} script's rejections too", told(who, rejections), REJECTED)
        checks.equal(f"{name} script's errors say where, and what", [h[1].rsplit("/", 1)[1:] and h[2] > 0 and h[4] is not None for h in handler
                                                                   if h[0].endswith(who + " script")], [True])
    # (closed.js twice, once by a redirect of the site's own, each with a property of null; name.js once)
    closed = [h for h in handler if h[0] == "Script error."]
    checks.equal("another site's script only says that it failed", closed, [NOTHING] * (2 * (len(THROWN) + 1) + 1))
    checks.equal("the error event says the same as window.onerror", sorted(map(json.dumps, got.get("events", []))),
                 sorted(map(json.dumps, handler)))
    checks.equal("nothing of it is told in any other way",
                 [x for x in handler + rejections + got.get("stolen", ["missing"]) if "closed" in json.dumps(x)], [])
    checks.equal("the page's own reportError is not called for the browser's reports", got.get("stolen"), [])
    checks.equal("a page that calls such a script may catch its error", got.get("caught"), "Error: closed call")
    checks.equal("crossorigin: the other site has to agree", got.get("closed with crossorigin"), "error")
    checks.equal("scripts that fail are loaded all the same", [got.get("name"), got.get("syntax")], ["load", "load"])
    checks.equal("a refused redirect does not say where it led",
                 len({got.get("to " + n) for n in ("data", "file", "loop", "app")}), 1)
    checks.equal("it is refused", str(got.get("to data")).split(":")[0], "TypeError")
    told_worker, errors_worker, fine = got.get("worker") or [None, None, None]
    checks.equal("importScripts: another site's script runs, or fails without a word", told_worker,
                 ["ran", "NetworkError", "NetworkError", "NetworkError", "RangeError own now"])
    checks.equal("an imported script's later errors", [e[0] for e in errors_worker or []], ["Script error.", "Uncaught Error: own later"])
    checks.equal("another site's say nothing more", (errors_worker or [None])[0], NOTHING)
    checks.equal("nor to the page", [e[0] for e in got.get("workerErrors", [])], ["Script error.", "Uncaught Error: own later"])
    checks.equal("the imported script ran", fine, 1)


def main():
    if not shutil.which("Xvfb"):
        print("Xvfb is not installed: skipped")
        return 77
    checks = Checks()
    with Display() as display:
        for part in (headers, errors):
            part(display, checks)
    return 1 if checks.failed else 0


if __name__ == "__main__":
    sys.exit(main())
