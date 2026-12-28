#!/usr/bin/env python3
# Copyright (c) 2026 KetiveeAI. All rights reserved.
# Licensed under KPL-2.0. See LICENSE file for details.
"""frames_test.py BROWSER [CASE...]: <iframe> in the real browser (exit 77: no Xvfb, skipped).

Each case is a page opened in a browser of its own, so one that fails or
crashes says nothing about the others. The pages collect what they see and
post it; the checks are what the HTML, CSP, cookie and CSSOM standards say.
127.0.0.1 and localhost are two origins, and two sites.
"""

import ctypes
import json
import os
import shutil
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "test", "securitytest"))
sys.path.insert(0, os.path.join(ROOT, "tools", "beta-sweep"))
from harness import Checks, Display, Server, browse, html

SITE = OTHER = ""      # http://127.0.0.1:port and http://localhost:port
checks = Checks()

# What the pages share. done() reports once; a page that does not get there
# reports what it has after a while.
HELPERS = """<script>
var R = {}, sent = false;
function done() { if (sent) return; sent = true; fetch('/result', {method: 'POST', body: JSON.stringify(R)}); }
function nameOf(f) { try { f(); return 'none'; } catch (e) { return e.name; } }
function until(test, then) { var n = 0, t = setInterval(function () { var ok = false; try { ok = test(); } catch (e) {}
  if (ok || ++n > 150) { clearInterval(t); then(); } }, 20); }
setTimeout(done, 9000);
</script>"""


def page(body, headers=(), helpers=True):
    base, text = html((HELPERS if helpers else "") + body)
    return base + list(headers), text.replace("SITE", SITE).replace("OTHER", OTHER)


def bare(body, headers=()):
    return page(body, headers, helpers=False)


def run(display, browser, routes, path="/", step=None, timeout=20):
    """Opens a page and gives (what it posted, the server, the browser's log)"""
    server = Server()
    global SITE, OTHER
    SITE, OTHER = f"http://127.0.0.1:{server.port}", f"http://localhost:{server.port}"
    server.routes.update(routes())
    ok = [("Content-Type", "text/plain")], "ok"
    server.routes.setdefault("/result", ok)
    server.routes.setdefault("/hit", ok)

    def finished():
        if step:
            step(server)
        return bool(server.seen("/result"))

    log = browse(browser, display, SITE + path, finished, timeout)
    posted = server.seen("/result")
    return (json.loads(posted[0].body) if posted else None), server, log


def compare(case, got, want, log):
    if got is None:
        print(log[-3000:])
        checks.equal(f"{case}: the page reported", False, True)
        return
    for name, value in want.items():
        checks.equal(f"{case}: {name}", got.get(name, "(nothing)"), value)


def hits(server):
    """The names the pages gave with fetch('/hit?name')"""
    return sorted(name for r in server.seen("/hit") for name in r.query)


# --- Loading, load events, windows of one origin ------------------------------

def basics(display, browser):
    def routes():
        return {
            "/": page("""<script>
var log = [], loads = {};
function loaded(e) { loads[e.id] = (loads[e.id] || 0) + 1; log.push(e.id + ' element'); }
document.addEventListener('DOMContentLoaded', function () { log.push('page ready'); });
var fromParent = 'seen';
onload = function () {
  log.push('page window');
  var a = document.getElementById('a'), b = document.getElementById('b'), c = document.getElementById('c'), d = document.getElementById('d');
  var w = a.contentWindow;
  R.loads = loads;
  R.order = log.filter(function (l) { return l[0] === 'a' && l !== 'a nested'; });
  R.innerFirst = log.indexOf('a nested') >= 0 && log.indexOf('a nested') < log.indexOf('a window');
  R.last = log[log.length - 1];
  R.windows = [w === frames[0], frames[0] === first, frames.length, w.parent === window, w.top === window, w.self === w, w !== window,
               w.frameElement === a, w.name, w.Array !== Array, w.document === a.contentDocument];
  R.reads = [w.value, w.whose(), w.document.getElementById('t').textContent, w.sawParent, w.document.title];
  w.whose.call(null); w.document.getElementById('t').textContent = 'changed';
  R.writes = w.document.body.firstElementChild.textContent;
  R.src = [w.location.pathname, w.document.URL === location.origin + '/child?a', w.document.referrer === location.href, w.origin === origin];
  R.srcdoc = [b.contentWindow.location.href, b.contentDocument.URL, b.contentDocument.baseURI === document.baseURI, b.contentWindow.origin === origin,
              b.contentDocument.getElementById('link').href === location.origin + '/rel', b.contentWindow.ran, b.contentDocument.compatMode];
  R.blank = [c, d].map(function (f) { return [f.contentWindow.location.href, f.contentDocument.body.childNodes.length, f.contentDocument.readyState,
              f.contentWindow.origin === origin, f.contentDocument.compatMode].join(); });
  localStorage.setItem('shared', 'yes');
  R.storage = w.localStorage.getItem('shared');
  R.selfInside = w.document.getElementById('nested').contentWindow.parent === w;
  R.nestedTop = w.document.getElementById('nested').contentWindow.top === window;
  done();
};</script>
<iframe id=a name=first src="/child?a" onload="loaded(this)"></iframe>
<iframe id=b src="/never" srcdoc="<!DOCTYPE html><a id=link href=rel>x</a><script>var ran = parent.fromParent</script>" onload="loaded(this)"></iframe>
<iframe id=c onload="loaded(this)"></iframe>
<iframe id=d src="about:blank" onload="loaded(this)"></iframe>
<p>after</p>"""),
            "/child": bare("""<p id=t>text</p><script>
parent.log.push('a script'); var value = 7, sawParent = parent.fromParent;
function whose() { return location.pathname; }
document.addEventListener('DOMContentLoaded', function () { parent.log.push('a ready'); });
onload = function () { parent.log.push('a window'); };</script><iframe id=nested srcdoc="<p>deep" onload="parent.log.push('a nested')"></iframe>"""),
        }
    got, server, log = run(display, browser, routes)
    compare("basics", got, {
        "loads": {"a": 1, "b": 1, "c": 1, "d": 1},
        "order": ["a script", "a ready", "a window", "a element"], "innerFirst": True,
        "last": "page window",
        "windows": [True, True, 4, True, True, True, True, True, "first", True, True],
        "reads": [7, "/child", "text", "seen", "t"],
        "writes": "changed",
        "src": ["/child", True, True, True],
        "srcdoc": ["about:srcdoc", "about:srcdoc", True, True, True, "seen", "CSS1Compat"],
        "blank": ["about:blank,0,complete,true,BackCompat"] * 2,
        "storage": "yes", "selfInside": True, "nestedTop": True,
    }, log)
    child = server.seen("/child")
    checks.equal("basics: src is requested once, with a Referer",
                 [r.headers.get("Referer") for r in child], [SITE + "/"])
    checks.equal("basics: srcdoc wins over src", server.seen("/never"), [])


# --- Two origins ---------------------------------------------------------------

def cross(display, browser):
    def routes():
        return {
            "/": page("""<iframe id=x name=ad src="OTHER/there"></iframe><iframe id=y src="OTHER/mover"></iframe><script>
var secret = 1, heard = [];
var x = document.getElementById('x'), w;
addEventListener('message', function (e) {
  heard.push([e.origin === 'OTHER', e.source === w, e.data]);
  if (e.data.inside) { R.inside = e.data.inside; R.answer = [e.origin === 'OTHER', e.source === w, e.data.list === undefined]; }
});
onload = function () {
  w = x.contentWindow;
  R.document = x.contentDocument === null;
  R.allowed = [w === frames[0], ad === w, w.window === w, w.self === w, w.parent === window, w.top === window, w.length, w.closed, typeof w.postMessage];
  R.refused = ['document', 'value', 'name', 'localStorage'].map(function (k) { return nameOf(function () { w[k]; }); })
    .concat(nameOf(function () { w.value = 1; }), nameOf(function () { 'value' in w; }), nameOf(function () { delete w.value; }),
            nameOf(function () { w.location.href; }), nameOf(function () { w.location.reload(); }));
  try { w.document; } catch (e) { R.error = e instanceof DOMException && e.code; }
  R.proto = Object.getPrototypeOf(w) === null;
  w.postMessage({text: 'not for you'}, 'SITE');
  w.postMessage({text: 'hello', list: [1, 2], when: new Date(5), map: new Map([['k', 'v']])}, 'OTHER');
  document.getElementById('y').contentWindow.location = 'OTHER/moved';
  until(function () { return R.answer && heard.some(function (h) { return h[2] === 'moved'; }); }, function () {
    R.moved = heard.filter(function (h) { return h[2] === 'moved'; }).length;
    R.untouched = secret;
    done();
  });
};</script>"""),
            "/there": bare("""<iframe srcdoc=x></iframe><script>
var value = 1, got = [];
function nameOf(f) { try { f(); return 'none'; } catch (e) { return e.name; } }
addEventListener('message', function (e) {
  got.push(e.data.text);
  e.source.postMessage({inside: {
    got: got, origin: e.origin === 'SITE', source: e.source === parent, list: e.data.list.join(), when: e.data.when instanceof Date && e.data.when.getTime(),
    map: e.data.map instanceof Map && e.data.map.get('k'),
    parent: nameOf(function () { parent.document; }), secret: nameOf(function () { top.secret; }), set: nameOf(function () { parent.secret = 2; }),
    href: nameOf(function () { top.location.href; }), element: frameElement === null, tree: [parent === top, top !== self, parent.length],
    own: [origin === 'OTHER', document.referrer === 'SITE/']}}, e.origin);
});</script>"""),
            "/mover": bare("<p>first</p>"),
            "/moved": bare("<script>parent.postMessage('moved', '*');</script>"),
        }
    got, server, log = run(display, browser, routes)
    compare("cross-origin", got, {
        "document": True,
        "allowed": [True, True, True, True, True, True, 1, False, "function"],
        "refused": ["SecurityError"] * 9, "error": 18, "proto": True,
        "answer": [True, True, True],
        "inside": {"got": ["hello"], "origin": True, "source": True, "list": "1,2", "when": 5, "map": "v",
                   "parent": "SecurityError", "secret": "SecurityError", "set": "SecurityError", "href": "SecurityError",
                   "element": True, "tree": [True, True, 2], "own": [True, True]},
        "moved": 1, "untouched": 1,
    }, log)
    # strict-origin-when-cross-origin, the default policy
    checks.equal("cross-origin: the Referer is the origin alone",
                 [r.headers.get("Referer") for r in server.seen("/there")], [SITE + "/"])


# --- sandbox --------------------------------------------------------------------

def sandbox(display, browser):
    def routes():
        return {
            "/": page("""<script>var said = {}, order = [];
addEventListener('message', function (e) { said[e.data.name] = e.data; e.data.origin = e.origin; });</script>
<iframe id=none sandbox src="/silent" onload="order.push('none')"></iframe>
<iframe id=scripts sandbox="allow-scripts" src="/talk?scripts" onload="order.push('scripts')"></iframe>
<iframe id=both sandbox="ALLOW-SCRIPTS  allow-same-origin" src="/talk?both" onload="order.push('both')"></iframe>
<iframe id=header src="/headersandbox" onload="order.push('header')"></iframe>
<script>onload = function () {
  R.loaded = order.sort();
  R.access = ['none', 'scripts', 'both', 'header'].map(function (id) { return document.getElementById(id).contentDocument !== null; });
  R.refused = nameOf(function () { document.getElementById('scripts').contentWindow.document; });
  until(function () { return said.scripts && said.both && said.header; }, function () {
    R.scripts = said.scripts; R.both = said.both; R.header = said.header && said.header.origin;
    setTimeout(function () { R.here = location.pathname; done(); }, 700);
  });
};</script>"""),
            "/silent": bare("""<script>fetch('/hit?ranscript'); parent.postMessage({name: 'none'}, '*');</script>
<img src="/hit?image" onerror="fetch('/hit?ranhandler')" onload="fetch('/hit?ranhandler')">
<noscript><img src="/hit?noscript"></noscript>"""),
            "/talk": bare("""<form id=f action="/hit" method=get><input name=posted value=1></form><iframe name=sink></iframe><script>
function nameOf(f) { try { f(); return 'none'; } catch (e) { return e.name; } }
var m = {name: location.search.slice(1)};
m.self = window.origin; m.storage = nameOf(function () { localStorage.length; }); m.cookie = nameOf(function () { document.cookie; });
m.parent = nameOf(function () { parent.document; }); m.alert = alert('must not be shown') === undefined; m.confirm = confirm('nor this');
m.popup = window.open('/hit?popup') === null; m.top = nameOf(function () { top.location = '/hit?top'; });
document.getElementById('f').target = 'sink'; document.getElementById('f').submit();
parent.postMessage(m, '*');</script>"""),
            "/headersandbox": bare("<script>parent.postMessage({name: 'header'}, '*');</script>",
                                   [("Content-Security-Policy", "sandbox allow-scripts")]),
        }
    got, server, log = run(display, browser, routes)
    shared = {"alert": True, "confirm": False, "popup": True, "top": "SecurityError"}
    compare("sandbox", got, {
        "loaded": ["both", "header", "none", "scripts"],
        "access": [False, False, True, False],
        "refused": "SecurityError",
        "scripts": dict(shared, name="scripts", origin="null", self="null", storage="SecurityError", cookie="SecurityError",
                        parent="SecurityError"),
        "both": dict(shared, name="both", origin=SITE, self=SITE, storage="none", cookie="none", parent="none"),
        "header": "null",
        "here": "/",
    }, log)
    seen = hits(server)
    checks.equal("sandbox: no script, handler, form, pop-up or top navigation got through",
                 [h for h in seen if h not in ("image", "noscript")], [])
    checks.equal("sandbox: the picture of a page without scripts loads", "image" in seen, True)
    checks.equal("sandbox: <noscript> is content where scripts are off", "noscript" in seen, True)


# --- X-Frame-Options and Content-Security-Policy ---------------------------------

def policies(display, browser):
    frames = [   # name, host of the frame, headers, shown?
        ("deny", "SITE", [("X-Frame-Options", "DENY")], False),
        ("sameorigin-same", "SITE", [("X-Frame-Options", "SAMEORIGIN")], True),
        ("sameorigin-other", "OTHER", [("X-Frame-Options", "SAMEORIGIN")], False),
        ("allowall", "OTHER", [("X-Frame-Options", "ALLOWALL")], True),
        ("ancestors-none", "SITE", [("Content-Security-Policy", "frame-ancestors 'none'")], False),
        ("ancestors-self-same", "SITE", [("Content-Security-Policy", "frame-ancestors 'self'")], True),
        ("ancestors-self-other", "OTHER", [("Content-Security-Policy", "frame-ancestors 'self'")], False),
        ("ancestors-wins", "OTHER", [("X-Frame-Options", "DENY"), ("Content-Security-Policy", "frame-ancestors http:")], True),
        ("report-only", "OTHER", [("Content-Security-Policy-Report-Only", "frame-ancestors 'none'")], True),
    ]

    def routes():
        made = {"/": page("<script>var loads = [];</script>" + "".join(
            f"""<iframe id="{n}" src="{h}/{n}" onload="loads.push(this.id)"></iframe>""" for n, h, _, _ in frames) +
            """<script>onload = function () { R.loads = loads.sort(); R.deny = document.getElementById('deny').contentDocument === null;
            setTimeout(done, 700); };</script>""")}
        for name, _, headers, _ in frames:
            made["/" + name] = bare(f"<script>fetch('/hit?{name}');</script>", headers)
        return made
    got, server, log = run(display, browser, routes)
    # A refused document is an error page of another origin, and `load` fires all the same
    compare("policies", got, {"loads": sorted(f[0] for f in frames), "deny": True}, log)
    checks.equal("policies: the pages that show", hits(server), sorted(f[0] for f in frames if f[3]))

    def parent_routes():
        return {
            "/": page("""<iframe src="/own"></iframe><iframe src="OTHER/foreign"></iframe><iframe src="/bounce"></iframe>
<iframe srcdoc="<script>fetch('/hit?srcdoc')</script>"></iframe><script>onload = function () { setTimeout(done, 500); };</script>""",
                      [("Content-Security-Policy", "frame-src 'self'")]),
            "/own": bare("<script>fetch('/hit?own')</script>"),
            "/foreign": bare("<script>fetch('/hit?foreign')</script>"),
            "/bounce": lambda request: (302, [("Location", OTHER + "/bounced")], ""),
            "/bounced": bare("<script>fetch('/hit?bounced')</script>"),
        }
    got, server, log = run(display, browser, parent_routes)
    compare("frame-src", got, {}, log)
    checks.equal("frame-src: what the page's own policy lets in", hits(server), ["own", "srcdoc"])
    checks.equal("frame-src: the others are not even requested", [r.path for r in server.seen("/foreign") + server.seen("/bounced")], [])


# --- Cookies ---------------------------------------------------------------------

def cookies(display, browser):
    def routes():
        return {
            "/start": bare("<script>location.href = 'SITE/embedder';</script>",
                           [("Set-Cookie", c) for c in ("plain=1", "lax=1; SameSite=Lax", "strict=1; SameSite=Strict", "hidden=1; HttpOnly")]),
            "/embedder": page("""<iframe src="OTHER/there"></iframe><script>onload = function () {
              setTimeout(function () { location.href = 'OTHER/after'; }, 700); };</script>""", [("Set-Cookie", "mine=1")]),
            "/there": bare("""<script>document.cookie = 'byscript=1';
              fetch('/seen?cookies=' + encodeURIComponent(document.cookie));</script><iframe src="SITE/around"></iframe>""",
                           [("Set-Cookie", "planted=1")]),
            "/around": bare("inside a page of another site"),
            "/seen": ([("Content-Type", "text/plain")], "ok"),
            "/after": page("""<iframe src="/samesite"></iframe><script>onload = function () {
              R.cookies = document.cookie.split('; ').sort(); done(); };</script>"""),
            "/samesite": bare("<p>x</p>"),
        }
    got, server, log = run_at_other(display, browser, routes, "/start")
    compare("cookies", got, {"cookies": ["lax=1", "plain=1", "strict=1"]}, log)
    sent = lambda path: [r.cookies() for r in server.seen(path)]
    checks.equal("cookies: a cross-site frame is asked for without cookies", sent("/there"), [[]])
    checks.equal("cookies: its scripts see none", [r.query.get("cookies") for r in server.seen("/seen")], [""])
    checks.equal("cookies: its own requests carry none", sent("/seen"), [[]])
    checks.equal("cookies: nor does the top page's site inside another site's frame", sent("/around"), [[]])
    checks.equal("cookies: a frame of the page's site gets them all", sent("/samesite"), [["hidden", "lax", "plain", "strict"]])


def run_at_other(display, browser, routes, path):
    """run(), starting at localhost"""
    def start():
        made = routes()
        made["/go"] = bare(f"<script>location.href = '{OTHER}{path}';</script>")
        return made
    return run(display, browser, start, "/go", timeout=25)


# --- Frames that scripts make, write and remove -------------------------------------

def dynamic(display, browser):
    def routes():
        return {
            "/": page("""<body><script>
var ticks = 0, log = [];
function make(attributes) { var f = document.createElement('iframe'); for (var k in attributes) f.setAttribute(k, attributes[k]); return f; }
onload = function () {
  var blank = make({}), sync = 0;
  R.detached = blank.contentWindow === null && blank.contentDocument === null;
  blank.onload = function () { sync++; };
  document.body.appendChild(blank);
  R.blankAtOnce = [blank.contentWindow === frames[0], blank.contentDocument.body !== null, blank.contentWindow.location.href];
  R.blankLoad = sync;   // HTML 4.8.5: at the insertion, before appendChild() returns

  var written = make({}); document.body.appendChild(written);
  var d = written.contentDocument;
  d.open(); d.write('<!DOCTYPE html><p id=w>written</p><script>parent.wrote = document.getElementById("w").textContent<\\/script>');
  d.write('<style>#w{width:123px;margin:0}</style>'); d.close();
  R.written = [window.wrote, d.getElementById('w').textContent, written.contentDocument === d, d.getElementById('w').getBoundingClientRect().width];

  var loaded = make({src: '/child?1'}); document.body.appendChild(loaded);
  var n = 0;
  loaded.onload = function () {
    if (++n === 1) {
      R.inserted = [loaded.contentWindow.location.search, loaded.contentWindow.frameElement === loaded];
      loaded.src = '/child?2';
    } else if (n === 2) {
      R.newSrc = loaded.contentWindow.location.search;
      loaded.srcdoc = '<p id=doc>';
    } else if (n === 3) {
      R.newSrcdoc = loaded.contentDocument.getElementById('doc') !== null;
      loaded.removeAttribute('srcdoc');
    } else if (n === 4) {
      R.srcAgain = loaded.contentWindow.location.search;
      loaded.contentWindow.old = true;
      loaded.src = loaded.src;   // the same value loads it again
    } else if (n === 5) {
      R.sameSrc = loaded.contentWindow.old === undefined;
      var url = URL.createObjectURL(new Blob(['<p id=inblob>'], {type: 'text/html'}));
      loaded.src = url;
      setTimeout(function () { URL.revokeObjectURL(url); }, 0);
    } else if (n === 6) {
      R.blob = loaded.contentDocument.getElementById('inblob') !== null;
      removal();
    }
  };
  function removal() {
    var f = make({srcdoc: '<script>setInterval(function () { parent.ticks++; }, 5)<\\/script>'});
    f.onload = function () {
      until(function () { return ticks > 2; }, function () {
        var w = f.contentWindow, before = frames.length;
        f.remove();
        var at = ticks;
        R.removed = [w.closed, w.parent === null, f.contentWindow === null, before - frames.length];
        setTimeout(function () {
          R.stopped = ticks === at;
          document.body.appendChild(f);
          R.again = [f.contentWindow !== null, f.contentWindow !== w];
          f.remove();
          suicide();
        }, 300);
      });
    };
    document.body.appendChild(f);
  }
  function suicide() {
    document.body.appendChild(make({id: 'gone', srcdoc: '<script>var p = parent; p.log.push("before"); frameElement.remove();'
      + 'p.log.push("after"); p.Promise.resolve().then(p.finish);<\\/script>'}));
  }
};
function finish() { R.selfRemoval = log.join() + (document.getElementById('gone') === null); done(); }
</script>"""),
            "/child": bare("<p>child</p>"),
        }
    got, server, log = run(display, browser, routes)
    compare("dynamic", got, {
        "detached": True, "blankAtOnce": [True, True, "about:blank"], "blankLoad": 1,
        "written": ["written", "written", True, 123],
        "inserted": ["?1", True], "newSrc": "?2", "newSrcdoc": True, "srcAgain": "?2", "sameSrc": True, "blob": True,
        "removed": [True, True, True, 1], "stopped": True, "again": [True, True],
        "selfRemoval": "before,aftertrue",
    }, log)


# --- Navigation ---------------------------------------------------------------------

def navigation(display, browser):
    def routes():
        return {
            "/": page("""<iframe id=f name=target src="/dir/one"></iframe>
<form id=form action="/formed" target=target><input name=q value=1></form><script>
var f = document.getElementById('f'), w = f.contentWindow, steps = [], loads = 0, hashes = 0;
var plan = [
  function () { f.contentWindow.location.href = 'two'; },             // against this page's URL, not the frame's
  function () { f.contentWindow.go('three'); },                       // against the frame's own
  function () { f.contentWindow.location.replace('/four'); },
  function () { f.contentWindow.marked = 1; f.contentWindow.location.reload(); },
  function () { R.reloaded = f.contentWindow.marked === undefined; R.opened = window.open('/five', 'target') === f.contentWindow; },
  function () { document.getElementById('form').submit(); },
  function () { f.contentWindow.document.getElementById('link').click(); },
  function () {
    R.steps = steps; R.sameWindow = w === f.contentWindow; R.name = f.contentWindow.name;
    var before = loads; f.contentWindow.stays = 1;
    f.contentWindow.onhashchange = function () { hashes++; };
    f.contentWindow.location.hash = '#there';
    setTimeout(function () { R.fragment = [f.contentWindow.location.hash, f.contentWindow.stays, hashes, loads - before]; R.page = location.pathname; done(); }, 400);
  }];
f.onload = function () { steps.push(f.contentWindow.location.pathname + f.contentWindow.location.search); plan[loads++](); };
</script>"""),
            **{p: bare("<a id=link href=/linked>x</a><script>function go(u) { location.href = u; }</script>")
               for p in ("/dir/one", "/two", "/dir/three", "/three", "/four", "/five", "/formed", "/linked")},
        }
    got, server, log = run(display, browser, routes)
    compare("navigation", got, {
        "steps": ["/dir/one", "/two", "/three", "/four", "/four", "/five", "/formed?q=1", "/linked"],
        "reloaded": True, "opened": True, "sameWindow": True, "name": "target",
        "fragment": ["#there", 1, 1, 0], "page": "/",
    }, log)

    def top_routes():
        return {"/": bare("""<iframe src="/middle"></iframe>"""),
                "/middle": bare("""<iframe src="/inner"></iframe>"""),
                "/inner": bare("""<script>onload = function () { window.open('/landed?top', '_top'); };</script>"""),
                "/landed": page("""<script>R.top = top === self; R.query = location.search; done();</script>""")}
    got, server, log = run(display, browser, top_routes)
    compare("_top", got, {"top": True, "query": "?top"}, log)

    def parent_routes():
        return {"/": page("""<iframe src="/middle"></iframe>"""),
                "/middle": bare("""<iframe src="/inner"></iframe>"""),
                "/inner": bare("""<script>onload = function () { parent.location = '/landed'; };</script>"""),
                "/landed": bare("""<script>parent.R.depth = [parent === top, self !== top, parent.length, length]; parent.done();</script>""")}
    got, server, log = run(display, browser, parent_routes)
    compare("parent.location", got, {"depth": [True, True, 1, 0]}, log)


# --- Focus across frames ------------------------------------------------------------------

def focus(display, browser):
    def routes():
        return {
            "/": page("""<input id=i><iframe id=a srcdoc="<input id=x>"></iframe><iframe id=b src="OTHER/asks"></iframe><script>
var blurs = 0, answers = [];
function active(d) { return d.activeElement.id || d.activeElement.tagName; }
onload = function () {
  var a = document.getElementById('a'), b = document.getElementById('b'), i = document.getElementById('i');
  var x = a.contentDocument.getElementById('x');
  x.onblur = function () { blurs++; };
  x.focus();
  R.inner = [active(document), active(a.contentDocument)];
  i.focus();
  R.back = [active(document), active(a.contentDocument), blurs];
  addEventListener('message', function () {
    answers.push(active(document));
    if (answers.length === 1) { i.blur(); b.contentWindow.postMessage('ask', '*'); }
    else { R.foreign = answers; done(); }
  });
  b.contentWindow.postMessage('ask', '*');   // the user is in the field: it stays there
};</script>"""),
            "/asks": bare("""<input id=y><script>onmessage = function () {
  document.getElementById('y').focus(); parent.postMessage('asked', '*'); };</script>"""),
        }
    got, server, log = run(display, browser, routes)
    compare("focus", got, {"inner": ["a", "x"], "back": ["i", "BODY", 1], "foreign": ["i", "b"]}, log)


# --- javascript: URLs and document.referrer --------------------------------------------------

def made(display, browser):
    def routes():
        return {
            "/": page("""<script>var loads = {}; function loaded(e) { loads[e.id] = (loads[e.id] || 0) + 1; }</script>
<iframe id=text onload="loaded(this)" src="javascript:'<p id=p>made</p><script>parent.ran = document.URL</script>'"></iframe>
<iframe id=nothing onload="loaded(this)" src="javascript:void 0"></iframe>
<iframe id=query onload="loaded(this)" src="about:blank?a#b"></iframe>
<iframe id=doc onload="loaded(this)" srcdoc="<p>x"></iframe>
<iframe id=none onload="loaded(this)" referrerpolicy=no-referrer src="/child"></iframe>
<iframe id=origin onload="loaded(this)" referrerpolicy=origin src="/child"></iframe>
<script>onload = function () {
  var of = function (id) { return document.getElementById(id).contentDocument; };
  R.loads = Object.assign({}, loads);
  R.text = [of('text').getElementById('p').textContent, window.ran, of('text').defaultView.origin === origin];
  R.nothing = [of('nothing').URL, of('nothing').body.childNodes.length];
  R.query = of('query').URL;
  R.referrers = [of('doc').referrer === location.href, of('none').referrer, of('origin').referrer === origin + '/'];
  document.getElementById('nothing').contentWindow.location = "javascript:'<p id=late>'";
  until(function () { return of('nothing').getElementById('late'); }, function () { R.late = !!of('nothing').getElementById('late'); done(); });
};</script>"""),
            "/child": bare("<p>child</p>"),
        }
    got, server, log = run(display, browser, routes)
    compare("made", got, {
        "loads": {"text": 1, "nothing": 1, "query": 1, "doc": 1, "none": 1, "origin": 1},
        "text": ["made", "about:blank", True], "nothing": ["about:blank", 0], "query": "about:blank?a#b",
        "referrers": [True, "", True], "late": True,
    }, log)

    def top_routes():
        return {"/": page("<script>location.href = '/next';</script>"),
                "/next": page("<script>R.referrer = document.referrer === 'SITE/'; done();</script>")}
    got, server, log = run(display, browser, top_routes)
    compare("document.referrer of the tab's page", got, {"referrer": True}, log)


# --- The frame's viewport --------------------------------------------------------------

def viewport(display, browser):
    def routes():
        return {
            "/": page("""<style>body{margin:0}</style>
<iframe id=plain srcdoc="<p>x"></iframe>
<iframe id=f width=400 height=120 style="border:0" src="/sized"></iframe>
<iframe id=css style="width:351px;height:80px;border:3px solid;padding:5px;box-sizing:border-box" srcdoc="<p>x"></iframe>
<iframe id=hidden style="display:none" srcdoc="<p>x"></iframe>
<div style="height:20000px"></div><iframe id=lazy loading=lazy src="/hit?lazy"></iframe>
<script>onload = function () {
  var box = function (id) { var r = document.getElementById(id).getBoundingClientRect(); return [r.width, r.height]; };
  var f = document.getElementById('f'), w = f.contentWindow, outer = innerWidth;
  R.plain = box('plain').concat(document.getElementById('plain').contentWindow.innerWidth, document.getElementById('plain').contentWindow.innerHeight);
  R.display = getComputedStyle(f).display;
  R.size = [w.innerWidth, w.innerHeight, w.document.documentElement.clientWidth];
  R.media = [w.matchMedia('(max-width: 500px)').matches, w.matchMedia('(width: 400px) and (height: 120px)').matches, matchMedia('(max-width: 500px)').matches];
  R.layout = w.measure();
  var c = document.getElementById('css');
  R.css = [c.contentWindow.innerWidth, c.clientWidth, c.contentWindow.innerHeight];
  R.hidden = document.getElementById('hidden').contentDocument.body.textContent;
  R.scroll = [w.scrollY, scrollY];
  w.scrollTo(0, 50);
  R.scrolled = [w.scrollY, scrollY, w.document.getElementById('m').getBoundingClientRect().top];
  w.scrollTo(0, 0);
  f.style.width = '600px';
  until(function () { return w.events.length >= 2; }, function () {
    R.events = w.events.sort(); R.resized = [w.innerWidth, w.measure().join(), innerWidth === outer];
    done();
  });
};</script>"""),
            "/sized": bare("""<style>body{margin:0;height:500px}::-webkit-scrollbar{display:none}html{scrollbar-width:none}
#m{height:10px;width:11px}@media (max-width:500px){#m{width:77px}}#v{width:50vw;height:50vh}#p{width:25%}</style>
<div id=m></div><div id=v></div><div id=p></div><script>var events = [];
onresize = function () { events.push('resize'); };
matchMedia('(max-width: 500px)').addEventListener('change', function (e) { events.push('change ' + e.matches); });
function measure() { var r = function (id) { return document.getElementById(id).getBoundingClientRect(); };
  return [r('m').width, r('v').width, r('v').height, r('p').width, r('m').left, r('m').top]; }</script>"""),
        }
    got, server, log = run(display, browser, routes)
    compare("viewport", got, {
        "plain": [304, 154, 300, 150], "display": "inline",
        "size": [400, 120, 400], "media": [True, True, False],
        "layout": [77, 200, 60, 100, 0, 0], "css": [335, 345, 64], "hidden": "x",
        "scroll": [0, 0], "scrolled": [50, 0, -50],
        "events": ["change false", "resize"], "resized": [600, "11,300,60,150,0,0", True],
    }, log)
    checks.equal("viewport: a lazy frame far below is not loaded", hits(server), [])


# --- The tab's own scrollbar ---------------------------------------------------------------

def scrollbar(display, browser):
    def routes():
        return {"/": page("""<style>body{margin:0}</style><div style="height:5000px"></div><script>onload = function () {
  var root = document.documentElement, bar = function () { return innerWidth - root.clientWidth; };
  R.shown = bar() > 0; R.fits = [root.scrollWidth === root.clientWidth, root.offsetWidth === root.clientWidth];
  document.body.style.overflow = 'hidden'; R.locked = bar();
  scrollTo(0, 100); R.scripted = scrollY;
  document.body.style.overflow = ''; R.back = bar() > 0;
  root.style.scrollbarWidth = 'none'; R.none = [bar(), getComputedStyle(root).scrollbarWidth];
  done();
};</script>""")}
    got, server, log = run(display, browser, routes)
    compare("scrollbar", got, {"shown": True, "fits": [True, True], "locked": 0, "scripted": 100, "back": True, "none": [0, "none"]}, log)


# --- Painting and input ------------------------------------------------------------------

class XImage(ctypes.Structure):
    _fields_ = [("width", ctypes.c_int), ("height", ctypes.c_int), ("xoffset", ctypes.c_int), ("format", ctypes.c_int),
                ("data", ctypes.c_void_p), ("byte_order", ctypes.c_int), ("bitmap_unit", ctypes.c_int),
                ("bitmap_bit_order", ctypes.c_int), ("bitmap_pad", ctypes.c_int), ("depth", ctypes.c_int),
                ("bytes_per_line", ctypes.c_int), ("bits_per_pixel", ctypes.c_int)]


class Screen:
    """What the display shows, and a mouse and keyboard (XTest)"""

    def __init__(self, name):
        import xkeys
        self.keys = xkeys.X(name)
        x11, xtst, pointer = self.keys.x11, self.keys.xtst, ctypes.c_void_p
        xtst.XTestFakeMotionEvent.argtypes = [pointer, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_ulong]
        xtst.XTestFakeButtonEvent.argtypes = [pointer, ctypes.c_uint, ctypes.c_int, ctypes.c_ulong]
        x11.XGetImage.restype = ctypes.POINTER(XImage)
        x11.XGetImage.argtypes = [pointer, ctypes.c_ulong, ctypes.c_int, ctypes.c_int, ctypes.c_uint, ctypes.c_uint,
                                  ctypes.c_ulong, ctypes.c_int]
        x11.XCloseDisplay.argtypes = [pointer]

    def close(self):
        self.keys.x11.XCloseDisplay(self.keys.dpy)

    def grab(self, width=1280, height=800):
        x11 = self.keys.x11
        image = x11.XGetImage(self.keys.dpy, x11.XDefaultRootWindow(self.keys.dpy), 0, 0, width, height, 0xFFFFFFFF, 2)
        if not image or image.contents.bits_per_pixel != 32:
            return []
        stride = image.contents.bytes_per_line
        data = ctypes.string_at(image.contents.data, stride * height)   # (this short program does not free it)
        return [data[y * stride:y * stride + width * 4] for y in range(height)]


def box_of(rows, colour):
    """(left, top, width, height) of what has exactly this colour; None when nothing has"""
    want = bytes((colour[2], colour[1], colour[0]))   # little-endian BGRX
    left, right, top, bottom = 1 << 30, -1, None, None
    for y, row in enumerate(rows):
        first = row.find(want)
        while first >= 0 and first % 4:
            first = row.find(want, first + 1)
        if first < 0:
            continue
        last = row.rfind(want)
        while last % 4:
            last = row.rfind(want, 0, last + 2)
        left, right = min(left, first // 4), max(right, last // 4)
        top, bottom = y if top is None else top, y
    return None if top is None else (left, top, right - left + 1, bottom - top + 1)


BORDER, INSIDE, MARK, CUT, LINK = (200, 10, 100), (10, 120, 200), (240, 200, 20), (20, 200, 90), (150, 60, 190)


def painting(display, browser):
    rgb = lambda c: "rgb(%d,%d,%d)" % c

    def routes():
        return {
            "/": page(f"""<style>body{{margin:0;background:#fff}}iframe{{position:absolute;top:30px}}</style>
<iframe id=f scrolling=no style="left:40px;width:200px;height:100px;border:10px solid {rgb(BORDER)}" src="/drawn"></iframe>
<iframe id=g scrolling=no style="left:320px;width:120px;height:60px;border:0" src="/linking"></iframe>
<script>var clicks = 0, landed;
document.addEventListener('click', function () {{ clicks++; }});
onload = function () {{ requestAnimationFrame(function () {{ setTimeout(function () {{ fetch('/hit?ready'); }}, 300); }}); }};
</script>"""),
            "/drawn": bare(f"""<style>body{{margin:0;background:{rgb(INSIDE)}}}div,input{{position:absolute}}</style>
<div id=mark style="left:20px;top:10px;width:50px;height:40px;background:{rgb(MARK)}"></div>
<div style="left:150px;top:60px;width:500px;height:500px;background:{rgb(CUT)}"></div>
<input id=i style="left:90px;top:10px;width:80px;height:30px;box-sizing:border-box">
<script>
document.getElementById('mark').onclick = function (e) {{ fetch('/hit?mark'); parent.R.click = [e.clientX, e.clientY, e.target.id, e.view === window, e.isTrusted, parent.clicks]; }};
document.getElementById('i').oninput = function () {{ if (this.value.length < 2) return;
  parent.R.typed = [this.value, document.activeElement === this, parent.document.activeElement === frameElement, document.hasFocus()]; fetch('/hit?typed'); }};
</script>"""),
            "/linking": bare(f"""<style>body{{margin:0}}a{{display:block;width:120px;height:60px;background:{rgb(LINK)}}}</style><a href="/followed"></a>"""),
            "/followed": bare("""<script>parent.R.followed = [parent !== self, location.pathname, frameElement.id]; parent.R.clicks = parent.clicks; parent.done();</script>"""),
        }

    state = {"next": "ready", "found": {}, "screen": None}

    def step(server):
        """The user's part, one move for each thing the page has said"""
        if state["next"] not in hits(server):
            return
        if state["next"] == "ready":
            state["screen"] = screen = Screen(display.name)
            for _ in range(30):   # until the frame is on the screen
                rows = screen.grab()
                found = {name: box_of(rows, c) for name, c in
                         (("border", BORDER), ("inside", INSIDE), ("mark", MARK), ("cut", CUT), ("link", LINK))}
                if all(found.values()):
                    break
                time.sleep(0.1)
            state["found"] = found
            if not all(found.values()):
                state["next"] = None
                return
            screen.keys.focus_browser()
            screen.keys.click(found["mark"][0] + 25, found["mark"][1] + 20)
            state["next"] = "mark"
            return
        keys, found = state["screen"].keys, state["found"]
        if state["next"] == "mark":
            keys.click(found["mark"][0] + 110, found["mark"][1] + 15)   # the field
            time.sleep(0.3)
            keys.type("ab")
            state["next"] = "typed"
        elif state["next"] == "typed":
            keys.click(found["link"][0] + 60, found["link"][1] + 30)
            state["next"] = None

    try:
        ctypes.CDLL("libXtst.so.6")
    except OSError:
        print("painting and input: libXtst is not installed, skipped")
        return
    got, server, log = run(display, browser, routes, step=step)
    if state["screen"]:
        state["screen"].close()
    found = state["found"]
    if not found.get("border"):
        checks.equal("painting: the frame is on the screen", found, "its colours")
    else:
        x, y = found["border"][:2]
        at = lambda name: found[name] and (found[name][0] - x, found[name][1] - y) + found[name][2:]
        checks.equal("painting: the border box", at("border"), (0, 0, 220, 120))
        checks.equal("painting: the page fills the content box", at("inside"), (10, 10, 200, 100))
        checks.equal("painting: an element stands where the page has it", at("mark"), (30, 20, 50, 40))
        checks.equal("painting: what overflows is cut at the frame's edge", at("cut"), (160, 70, 50, 40))
        checks.equal("painting: the second frame", at("link"), (280, 0, 120, 60))
    compare("input", got, {
        "click": [45, 30, "mark", True, True, 0],
        "typed": ["ab", True, True, True],
        "followed": [True, "/followed", "g"], "clicks": 0,
    }, log)


CASES = {"basics": basics, "cross": cross, "sandbox": sandbox, "policies": policies, "cookies": cookies, "dynamic": dynamic,
         "navigation": navigation, "focus": focus, "made": made, "viewport": viewport, "scrollbar": scrollbar, "painting": painting}


def main():
    if not shutil.which("Xvfb"):
        print("Xvfb is not installed: skipped")
        return 77
    with Display() as display:
        for name in sys.argv[2:] or CASES:
            CASES[name](display, sys.argv[1])
    return 1 if checks.failed else 0


if __name__ == "__main__":
    sys.exit(main())
