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
import tempfile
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


# --- Session history of a page and its frames ------------------------------------------

def history(display, browser):
    # Documents a frame went to, and its page's scroll position and state
    def documents():
        return {
            "/": page("""<iframe id=f src="/one"></iframe><script>
var f = document.getElementById('f'), states = [], paths = [], lengths = [], base, turn = 0;
var plan = [
  function () { base = history.length; f.contentWindow.scrollTo(0, 300); f.contentDocument.getElementById('link').click(); },
  function () { history.back(); },
  function () { until(function () { return f.contentWindow.scrollY === 300; }, function () {
    R.scrolled = f.contentWindow.scrollY; f.contentWindow.history.forward(); }); },
  function () { f.contentWindow.history.back(); },
  function () { f.contentWindow.location.replace('/three'); },
  function () { history.forward(); },
  function () { history.back(); },
  function () { R.paths = paths; R.lengths = lengths; R.states = states; R.page = [location.pathname, stays]; done(); }];
var stays = 1;
f.onload = function () { paths.push(f.contentWindow.location.pathname); setTimeout(function () {
  if (turn) lengths.push(history.length - base, f.contentWindow.history.length - base); plan[turn++](); }, 0); };
</script>"""),
            "/one": bare("""<a id=link href=/two>x</a><div style="height:3000px"></div><script>
parent.states.push(history.state && history.state.at); history.replaceState({at: 'one'}, '');</script>"""),
            "/two": bare("<p>two</p>"), "/three": bare("<p>three</p>"),
        }
    got, server, log = run(display, browser, documents)
    compare("history of a frame's documents", got, {
        "paths": ["/one", "/two", "/one", "/two", "/one", "/three", "/two", "/three"], "lengths": [1] * 14,
        "states": [None, "one", "one"], "scrolled": 300, "page": ["/", 1],
    }, log)

    # Entries the parent and the frame made in turn
    def states():
        return {
            "/": page("""<iframe id=f src="/child"></iframe><script>
var log = [], w;
function step(go, count, then) { var from = log.length; go(); until(function () { return log.length >= from + count; }, then); }
onpopstate = function (e) { log.push('page ' + e.state); };
onload = function () { setTimeout(function () {
  w = document.getElementById('f').contentWindow;
  var base = history.length, h = w.history, back = function () { history.back(); }, frameBack = function () { h.back(); };
  history.pushState('p1', ''); h.pushState('f1', '', '?f1'); history.pushState('p2', ''); h.pushState('f2', '', '?f2');
  R.pushed = [history.length - base, h.length - base];
  step(back, 1, function () { step(frameBack, 1, function () { step(back, 1, function () { step(frameBack, 1, function () {
    R.back = log; R.address = w.location.search; log = [];
    step(function () { history.go(4); }, 2, function () {
      R.forward = log.slice().sort(); R.kept = history.length - base;
      history.back(); history.back(); R.later = [history.state, h.state];
      until(function () { return history.state === 'p1' && h.state === 'f1'; }, function () {
        R.twice = [history.state, h.state, w.location.search];
        h.pushState('f3', ''); R.dropped = [history.length - base, h.length - base];
        history.forward();
        setTimeout(function () { R.nothing = [history.state, h.state]; done(); }, 300);
      });
    });
  }); }); }); });
}, 0); };</script>"""),
            "/child": bare("<script>onpopstate = function (e) { parent.log.push('frame ' + e.state); };</script>"),
        }
    got, server, log = run(display, browser, states)
    compare("history of a page and its frame", got, {
        "pushed": [4, 4], "back": ["frame f1", "page p1", "frame null", "page null"], "address": "",
        "forward": ["frame f2", "page p2"], "kept": 4, "later": ["p2", "f2"], "twice": ["p1", "f1", "?f1"],
        "dropped": [3, 3], "nothing": ["p1", "f3"],
    }, log)

    # What adds an entry and what takes the one there is
    def replaced():
        return {
            "/": page("""<iframe id=f src="/early"></iframe><script>
var f = document.getElementById('f'), base = history.length, turned = 0, lengths = {};
function turn() { if (!turned++) f.src = '/turned'; }
function there(path, then) { until(function () { return f.contentWindow.location.pathname === path && f.contentDocument.readyState === 'complete'; },
  function () { setTimeout(function () { lengths[path] = history.length - base; then(); }, 50); }); }
there('/turned', function () { f.src = '/src';
there('/src', function () { f.contentWindow.location.replace('/replaced');
there('/replaced', function () { f.contentWindow.location.href = '/hops';
there('/landed', function () { f.src = '/empty';
setTimeout(function () { lengths.empty = [f.contentWindow.location.pathname, history.length - base]; history.back();
there('/replaced', function () { R.lengths = lengths; done(); });
}, 500); }); }); }); });
</script>"""),
            "/early": bare("<script>parent.turn();</script>"),
            "/hops": bare("<script>location.href = '/landed';</script>"),
            "/empty": lambda request: (204, [], ""),
            **{p: bare("<p>x</p>") for p in ("/turned", "/src", "/replaced", "/landed")},
        }
    got, server, log = run(display, browser, replaced)
    compare("history: what adds an entry", got, {
        "lengths": {"/turned": 0, "/src": 1, "/replaced": 2, "/landed": 2, "empty": ["/landed", 2]},
    }, log)

    # A frame that is gone takes its steps with it (HTML 7.4.1.1; in Chrome the
    # step stays and does nothing: "removed" is [] there), and one that may not move the page around it
    def limits():
        return {
            "/": page("""<iframe id=gone src="/x?1"></iframe><iframe id=s sandbox="allow-scripts allow-same-origin" src="/x?2"></iframe><script>
var pops = [];
onpopstate = function (e) { pops.push(e.state); };
onload = function () { setTimeout(function () {
  var gone = document.getElementById('gone'), s = document.getElementById('s').contentWindow;
  history.pushState('first', ''); history.pushState('second', '');
  s.history.back();
  setTimeout(function () {
    R.sandboxed = [history.state, pops.length];
    history.back();
    until(function () { return pops.length; }, function () {
      gone.onload = function () { setTimeout(function () {
        gone.remove(); pops = []; history.back();
        until(function () { return pops.length; }, function () { R.removed = pops; done(); });
      }, 0); };
      gone.src = '/x?3';
    });
  }, 300);
}, 0); };</script>"""),
            "/x": bare("<p>x</p>"),
        }
    got, server, log = run(display, browser, limits)
    compare("history: limits", got, {"sandboxed": ["second", 0], "removed": [None]}, log)

    # Past the steps of the document, on to the page before
    def pages():
        return {
            "/": page("""<script>onpageshow = function (e) { if (e.persisted) location.reload(); };   // (kept as it was: once more)
onload = function () { setTimeout(function () {
  if (!localStorage.first) { localStorage.first = history.length; location.href = '/second'; }
  else { localStorage.again = history.length; location.replace('/third'); }
}, 0); };</script>"""),
            "/second": page("""<iframe id=f src="/x"></iframe><script>onload = function () { setTimeout(function () {
  document.getElementById('f').contentWindow.history.pushState(1, '');
  localStorage.second = history.length - localStorage.first;
  document.getElementById('f').contentWindow.history.go(-2);
}, 0); };</script>"""),
            "/x": bare("<p>x</p>"),
            "/third": page("""<script>R.second = +localStorage.second; R.replaced = history.length - localStorage.again; done();</script>"""),
        }
    got, server, log = run(display, browser, pages)
    compare("history: the page before", got, {"second": 2, "replaced": 0}, log)


# --- History: addresses and entries when documents change ----------------------------------

def leaving(display, browser):
    # The document a frame's entries are of now comes from another origin: the
    # step back loads the old one again, and does not give this one its address
    def redirected():
        visits = {"/one": 0}
        fresh = [("Cache-Control", "no-store")]   # (each visit is to get its own answer)

        def one(request):
            visits["/one"] += 1
            if visits["/one"] > 1:
                return (200, *bare("<script>parent.postMessage({again: location.href}, '*');</script>", fresh))
            return (200, *bare("""<script>onload = function () { setTimeout(function () {
  history.pushState(1, '', '/two'); location.reload(); }, 0); };</script>""", fresh))
        return {
            "/": page("""<iframe src="OTHER/one"></iframe><script>
R.popped = 0;
addEventListener('message', function (e) {
  if (e.data.app) { R.app = e.data.app; setTimeout(function () { history.back(); }, 50); }
  if (e.data.popped) R.popped = e.data.popped;
  if (e.data.again) { R.again = e.data.again; done(); }
});</script>"""),
            "/one": one,
            "/two": lambda request: (302, [("Location", SITE + "/app"), ("Cache-Control", "no-store")], ""),
            "/app": bare("""<script>onpopstate = function () { parent.postMessage({popped: [location.href, document.baseURI]}, '*'); };
parent.postMessage({app: [location.href, history.state]}, '*');</script>"""),
        }
    got, server, log = run(display, browser, redirected)
    compare("leaving: another origin in the frame", got,
            {"app": [SITE + "/app", None], "popped": 0, "again": OTHER + "/one"}, log)

    # The next page waits for its style sheet, and the one before goes on changing its address
    def slow(seconds):
        def sheet(request):
            time.sleep(seconds)
            return 200, [("Content-Type", "text/css")], "p { color: red }"
        return sheet

    def waiting():
        return {
            "/": page("""<script>var n = 0; onload = function () { setTimeout(function () {
  localStorage.whose = 'the first page';
  setInterval(function () { history.pushState(0, '', '/?' + ++n); }, 20); location.href = 'OTHER/next'; }, 0); };</script>"""),
            "/next": page("""<link rel=stylesheet href="/slow.css"><script>
R.href = location.href; R.origin = origin; R.storage = localStorage.whose === undefined; fetch('/hit').then(done);</script>"""),
            "/slow.css": slow(0.6),
        }
    got, server, log = run(display, browser, waiting)
    compare("leaving: a page that waits for its style sheet", got,
            {"href": OTHER + "/next", "origin": OTHER, "storage": True}, log)
    checks.equal("leaving: its requests are its own", [r.host for r in server.seen("/hit")], [OTHER[len("http://"):]])

    # ... and the user goes back from it
    if has_input("leaving: Back"):
        def stepped():
            return {
                "/": page("""<script>onload = function () { setTimeout(function () {
  history.pushState(1, '', '/two'); location.href = 'OTHER/next'; }, 0); };</script>"""),
                "/two": page("<script>R.at = location.pathname; done();</script>"),
                "/next": page("""<link rel=stylesheet href="/slow.css"><script>R.at = location.href; done();</script>"""),
                "/slow.css": slow(3),
            }
        state = {"screen": None}

        def back(server):
            if state["screen"] or not server.seen("/slow.css"):
                return
            state["screen"] = Screen(display.name)
            state["screen"].keys.focus_browser()
            time.sleep(0.2)
            state["screen"].keys.combo("alt+Left")

        got, server, log = run(display, browser, stepped, step=back)
        if state["screen"]:
            state["screen"].close()
        compare("leaving: Back while the next page waits", got, {"at": "/two"}, log)

    # The entries a page made are still there once it was left
    def entries():
        walk = page("""<script>onpageshow = function (e) { if (e.persisted) location.reload(); };   // (kept in memory)
onload = function () { setTimeout(function () {
  var log = JSON.parse(localStorage.log || '[]'), at = location.pathname + location.hash;
  if (!log.length && at === '/') { location.href = '/a'; return; }
  log.push(at); localStorage.log = JSON.stringify(log);
  if (log.length === 1) {
    localStorage.base = history.length; location.hash = 'one'; location.hash = 'two'; location.href = '/b';
  } else if (at === '/') { R.log = log; R.grown = +localStorage.grown; done(); }
  else { if (at === '/b') localStorage.grown = history.length - localStorage.base; history.back(); }
}, 0); };</script>""")
        return {"/": walk, "/a": walk, "/b": walk}
    got, server, log = run(display, browser, entries)
    compare("leaving: the entries of a page that was left", got,
            {"log": ["/a", "/b", "/a#two", "/a#one", "/a", "/"], "grown": 3}, log)

    # A step that ends without a document changes nothing: a frame's, then the tab's
    def dropped():
        visits = {"/one": 0, "/": 0}

        def one(request):
            visits["/one"] += 1
            if visits["/one"] == 2:
                return 204, [], ""
            headers, text = bare("<p>one</p>", [("Cache-Control", "no-store")])
            return 200, headers, text

        def first(request):
            visits["/"] += 1
            if visits["/"] == 2:
                return 200, [("Content-Type", "application/octet-stream"), ("Content-Disposition", "attachment; filename=x")], "x"
            headers, text = page("""<script>onload = function () { setTimeout(function () {
  if (!localStorage.steps) location.href = '/a';
  else { R.steps = JSON.parse(localStorage.steps); R.forward = history.length - localStorage.length_; done(); } }, 0); };</script>""")
            return 200, headers + [("Cache-Control", "no-store")], text
        return {
            "/": first,
            "/one": one, "/two": bare("<p>two</p>"),
            "/a": page("""<iframe id=f src="/one"></iframe><script>
var f = document.getElementById('f'), steps = [], loads = 0;
function at() { steps.push(f.contentWindow.location.pathname, history.length - localStorage.length_); }
f.onload = function () { setTimeout(function () {
  loads++;
  if (loads === 1) { localStorage.length_ = history.length; f.contentWindow.location.href = '/two'; }
  else if (loads === 2) { history.back(); setTimeout(function () { at(); history.back(); }, 400); }
  else {
    at(); localStorage.steps = JSON.stringify(steps);
    history.back(); setTimeout(function () { history.back(); }, 500);
  }
}, 0); };</script>"""),
        }
    got, server, log = run(display, browser, dropped)
    compare("leaving: steps without a document", got, {"steps": ["/two", 1, "/one", 1], "forward": 0}, log)
    checks.equal("leaving: the first page is asked for again after the download", len(server.seen("/")), 3)

    # A form is sent once: the step back to its answer asks for the address alone
    def posted():
        return {
            "/": page("""<iframe id=f src="/form"></iframe><script>
var f = document.getElementById('f'), turn = 0, plan = [
  function () { f.contentDocument.forms[0].submit(); },
  function () { f.contentWindow.location.href = '/two'; },
  function () { history.back(); },
  function () { R.at = f.contentWindow.location.pathname; done(); }];
f.onload = function () { setTimeout(function () { plan[turn++](); }, 0); };</script>"""),
            "/form": bare("<form method=post action='/order'><input name=a value=1></form>"),
            "/order": bare("<p>thanks</p>", [("Cache-Control", "no-store")]), "/two": bare("<p>two</p>"),
        }
    got, server, log = run(display, browser, posted)
    compare("leaving: a frame's form", got, {"at": "/order"}, log)
    checks.equal("leaving: it is sent once", [r.method for r in server.seen("/order")], ["POST", "GET"])

    # A page that submits its form while it loads leaves no entry (HTML 4.10.22.3)
    def forwarded():
        return {
            "/": page("""<script>onload = function () { setTimeout(function () {
  sessionStorage.base = history.length; location.href = '/sends'; }, 0); };</script>"""),
            "/sends": bare("<form method=post action='/done'></form><script>document.forms[0].submit();</script>"),
            "/done": page("<script>R.entries = history.length - sessionStorage.base; done();</script>"),
        }
    got, server, log = run(display, browser, forwarded)
    compare("leaving: a form that submits itself", got, {"entries": 1}, log)

    # The page scrolls back to an entry after its popstate listeners and the frame that follows, once
    def scrolled():
        return {
            "/": page("""<div id=list style="height:4000px"></div><script>
var list = document.getElementById('list');
function show() { list.style.display = 'block'; }
function visit(then) {   // the list, scrolled down; a view that fits the window; and back
  scrollTo(0, 1500); history.pushState(1, ''); list.style.display = 'none'; scrollTo(0, 0);
  setTimeout(function () { history.back(); setTimeout(function () { var y = scrollY; show(); then(y); }, 600); }, 150);
}
onload = function () { setTimeout(function () {
  onpopstate = show;
  visit(function (y) { R.atOnce = y;
    onpopstate = function () { setTimeout(show, 100); };
    visit(function (y) { R.later = y;
      onpopstate = function () { show(); scrollTo(0, 70); };
      visit(function (y) { R.own = y;
        onpopstate = function () { requestAnimationFrame(show); };
        visit(function (y) { R.nextFrame = y; done(); });
      });
    });
  });
}, 0); };</script>"""),
        }
    got, server, log = run(display, browser, scrolled)
    compare("leaving: scrolling back within a page", got, {"atOnce": 1500, "later": 0, "own": 1500, "nextFrame": 1500}, log)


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


# --- Web Storage across the pages of a tab ------------------------------------------------

def storage(display, browser):
    def routes():
        return {
            "/": page("""<script>sessionStorage.step = 'one'; localStorage.kept = 1; sessionStorage.setItem('n', 2);
onload = function () { setTimeout(function () { location.href = '/two'; }, 0); };</script>"""),
            "/two": page("""<iframe src="/inner"></iframe><script>
onload = function () {
  R.values = [sessionStorage.step, localStorage.kept, sessionStorage.length];
  R.frame = [sessionStorage.inner, frames[0].sessionStorage.step, typeof Storage, localStorage instanceof Storage];
  done();
};</script>"""),
            "/inner": bare("<script>sessionStorage.inner = 'in';</script>"),
        }
    got, server, log = run(display, browser, routes)
    compare("storage", got, {"values": ["one", "1", 3], "frame": ["in", "one", "function", True]}, log)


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


# --- The keyboard: Tab, window focus, downloads -----------------------------------------------

def has_input(case):
    try:
        ctypes.CDLL("libXtst.so.6")
        return True
    except OSError:
        print(f"{case}: libXtst is not installed, skipped")
        return False


def tabbing(display, browser):
    if not has_input("tabbing"):
        return

    def routes():
        return {
            "/": page("""<style>#gone { display: none } #unseen { visibility: hidden }</style>
<input id=two value=some><input id=gone><input id=unseen><button disabled>x</button><button id=skip tabindex=-1>x</button>
<input id=r1 type=radio name=g><input id=r2 type=radio name=g checked><button id=first tabindex=1>x</button>
<iframe id=f src="OTHER/inner"></iframe><div style="height:3000px"></div><a id=last href="#here">x</a><script>
var log = [], wins = [];
function note(id) { log.push(id); if (log.length === 11) { R.order = log; R.windows = wins; setTimeout(done, 200); } }
// (the frame's element is no stop: the focus is in its page)
document.addEventListener('focusin', function (e) { if (e.target.id !== 'f') note(e.target.id); });
document.addEventListener('keydown', function (e) {
  var at = document.activeElement;
  if (at.id === 'two' && !e.shiftKey) R.field = [at.selectionStart, at.selectionEnd, at.matches(':focus-visible'), getComputedStyle(at).outlineStyle];
  if (at.id === 'last' && !e.shiftKey) { var r = at.getBoundingClientRect(); R.last = [scrollY > 0, r.top >= 0 && r.bottom <= innerHeight]; }
});
addEventListener('blur', function () { wins.push('blur'); }); addEventListener('focus', function () { wins.push('focus'); });
addEventListener('message', function (e) {
  if (e.data[0] === 'x' && !R.inside) R.inside = [e.data[1], document.hasFocus(), document.activeElement.id];
  note(e.data[0]);
});
onload = function () { setTimeout(function () { fetch('/hit?ready'); }, 500); };</script>"""),
            "/inner": bare("""<input id=x><p>text</p><button id=y>y</button><script>
document.addEventListener('focusin', function (e) { parent.postMessage([e.target.id, document.hasFocus()], '*'); });</script>"""),
        }

    state = {"screen": None}

    def step(server):
        if state["screen"] or "ready" not in hits(server):
            return
        state["screen"] = Screen(display.name)
        keys = state["screen"].keys
        keys.focus_browser()
        time.sleep(0.3)
        for combo in ["Tab"] * 7 + ["shift+Tab"] * 4:
            keys.combo(combo)
            time.sleep(0.2)

    got, server, log = run(display, browser, routes, step=step)
    if state["screen"]:
        state["screen"].close()
    compare("tabbing", got, {
        "order": ["first", "two", "r2", "x", "y", "last", "first", "last", "y", "x", "r2"],
        "field": [0, 4, True, "auto"], "last": [True, True], "inside": [True, True, "f"],
        "windows": ["blur", "focus", "blur", "focus"],
    }, log)


def windowfocus(display, browser):
    if not has_input("windowfocus"):
        return

    def routes():
        return {
            "/": page("""<input id=i><script>
var log = [], i = document.getElementById('i');
onload = function () {
  i.focus();
  ['focus', 'blur'].forEach(function (t) {
    addEventListener(t, function () { log.push('window ' + t + ' ' + document.hasFocus()); if (t === 'blur') fetch('/hit?blurred'); });
    i.addEventListener(t, function () { log.push('field ' + t); if (t === 'focus') { R.log = log; R.active = document.activeElement.id; done(); } });
  });
  setTimeout(function () { fetch('/hit?ready'); }, 300);
};</script>"""),
        }

    state = {"screen": None, "back": False}

    def step(server):
        seen = hits(server)
        if "ready" in seen and not state["screen"]:
            state["screen"] = Screen(display.name)
            keys = state["screen"].keys
            keys.focus_browser()
            time.sleep(0.3)
            keys.x11.XSetInputFocus(keys.dpy, 0, 0, 0)   # nobody has the keyboard
            keys.x11.XSync(keys.dpy, 0)
        elif "blurred" in seen and not state["back"]:
            state["back"] = True
            state["screen"].keys.focus_browser()

    got, server, log = run(display, browser, routes, step=step)
    if state["screen"]:
        state["screen"].close()
    compare("windowfocus", got, {
        "log": ["field blur", "window blur false", "window focus true", "field focus"], "active": "i",
    }, log)


def downloads(display, browser):
    if not has_input("downloads"):
        return

    def routes():
        return {
            "/": page("""<a id=own href="/own" download="own.txt">x</a><button id=b>x</button>
<iframe src="/away"></iframe><iframe id=box sandbox="allow-scripts" src="/boxed"></iframe><script>
function save(href, name) { var a = document.createElement('a'); a.href = href; a.download = name; a.click(); }
var presses = [function () {
  var url = URL.createObjectURL(new Blob(['of a blob'], {type: 'text/plain'}));
  save(url, 'a/b.txt'); URL.revokeObjectURL(url);
}, function () { save('data:text/plain,of%20data', 'note.txt');
}, function () { save('/named', 'given.txt');
}, function () {   // one press is good for one file
  save('/header', 'given.txt'); save('data:text/plain,more1', 'more1.txt'); save('data:text/plain,more2', 'more2.txt');
  setTimeout(done, 1500);
}];
document.getElementById('b').onclick = function () { presses.shift()(); };
onload = function () { save('data:text/plain,early', 'early.txt'); setTimeout(function () { fetch('/hit?ready'); }, 500); };</script>"""),
            "/own": ([("Content-Type", "text/plain")], "the user's"),
            "/named": ([("Content-Type", "text/plain")], "of the server"),
            "/header": ([("Content-Type", "text/plain"), ("Content-Disposition", "attachment; filename=header.txt")], "with a name"),
            # Another origin: the attribute does not count, the link is followed
            "/away": bare("""<script>onload = function () { var a = document.createElement('a'); a.href = 'OTHER/landed'; a.download = 'no.txt'; a.click(); };</script>"""),
            "/landed": bare("landed"),
            "/boxed": bare("""<script>var a = document.createElement('a'); a.href = 'data:text/plain,no'; a.download = 'boxed.txt'; a.click();</script>"""),
        }

    folder = tempfile.mkdtemp(prefix="zepra-downloads-")
    before = os.environ.get("XDG_DOWNLOAD_DIR")
    os.environ["XDG_DOWNLOAD_DIR"] = folder
    state = {"screen": None, "files": {}}
    want = {"own.txt": "the user's", "a_b.txt": "of a blob", "note.txt": "of data", "given.txt": "of the server", "header.txt": "with a name"}

    def step(server):
        if not state["screen"] and "ready" in hits(server):
            state["screen"] = Screen(display.name)
            keys = state["screen"].keys
            keys.focus_browser()
            time.sleep(0.3)
            for combo in ("Tab", "Return", "Tab") + ("Return",) * 4:   # the link, then the button
                keys.combo(combo)
                time.sleep(0.3)
        files = {}
        for name in os.listdir(folder):
            if not name.endswith(".part"):
                with open(os.path.join(folder, name)) as file:
                    files[name] = file.read()
        state["files"] = files

    try:
        got, server, log = run(display, browser, routes, step=step)
    finally:
        if before is None:
            del os.environ["XDG_DOWNLOAD_DIR"]
        else:
            os.environ["XDG_DOWNLOAD_DIR"] = before
        if state["screen"]:
            state["screen"].close()
        shutil.rmtree(folder, ignore_errors=True)
    checks.equal("downloads: the files", state["files"], want)
    checks.equal("downloads: another origin's link is followed", len(server.seen("/landed")), 1)
    checks.equal("downloads: without a click the user is asked", "Asking before data:text/plain,early" in log, True)
    checks.equal("downloads: for a second file of one press too", "Asking before data:text/plain,more1" in log, True)
    checks.equal("downloads: a sandboxed frame does not even ask", "data:text/plain,no" in log, False)


# --- MessagePorts of frames and workers --------------------------------------------

def ports(display, browser):
    def routes():
        return {
            "/": page("""<iframe id=x src="OTHER/asks"></iframe><script>
var w = new Worker('/doubler.js');
addEventListener('message', function (e) {
  if (e.data === 'port') { R.same = e.ports.length === 1 && e.ports[0] instanceof MessagePort; w.postMessage({p: e.ports[0]}, [e.ports[0]]); }
  else { R.answers = e.data; R.again = nameOf(function () { w.postMessage(0, [c.port2]); }); done(); }
});
w.onmessage = function (e) { R.worker = e.data; };
var c = new MessageChannel();
w.postMessage({p: c.port2}, [c.port2]);
</script>"""),
            "/asks": bare("""<script>
var c = new MessageChannel(), got = [];
c.port1.onmessage = function (e) { got.push(e.data); if (got.length === 3) parent.postMessage(got, '*'); };
c.port1.postMessage(1);
onload = function () {
  parent.postMessage('port', '*', [c.port2]);
  c.port1.postMessage(2);
  setTimeout(function () { c.port1.postMessage(3); }, 700);   // the browser is idle by then
};</script>"""),
            "/doubler.js": ([("Content-Type", "text/javascript")], """onmessage = function (e) {
  var p = e.ports[0];
  postMessage([e.data.p === p, Object.isFrozen(e.ports)]);
  p.onmessage = function (m) { p.postMessage(m.data * 2); };
};"""),
        }
    got, server, log = run(display, browser, routes)
    compare("ports", got, {"same": True, "worker": [True, True], "answers": [2, 4, 6], "again": "DataCloneError"}, log)


def unpainted(display, browser):
    """What a frame that is not painted posts to itself comes, without a timer or an answer from outside"""
    def routes():
        return {
            "/": page("""<iframe style="display:none" src="/hidden"></iframe><script>
function got(what) { R[what] = true; if (R.window && R.port) done(); }</script>"""),
            "/hidden": bare("""<iframe src="/inner"></iframe><script>
onmessage = function () { parent.got('window'); };
var c = new MessageChannel(); c.port1.onmessage = function () { parent.got('port'); };
onload = function () { postMessage('go', '*'); c.port2.postMessage('go'); };</script>"""),
            "/inner": bare("<p>x"),
        }
    got, server, log = run(display, browser, routes)
    compare("unpainted", got, {"window": True, "port": True}, log)


def scriptless(display, browser):
    """A frame's page without scripts gets a window only once something needs it, and nobody can tell"""
    started = "DOMContentLoaded fired"

    def left_alone():
        return {
            "/": page("""<script>
var loads = {}, said = [];
function loaded(e) { loads[e.id] = (loads[e.id] || 0) + 1; }
onmessage = function (e) { said.push(e.data); };
onload = function () { var early = JSON.stringify(loads);
  setTimeout(function () { R.early = JSON.parse(early); R.loads = loads; R.said = said; R.count = length; done(); }, 600); };</script>
<iframe id=a src="/plain" onload="loaded(this)"></iframe><iframe id=b src="OTHER/styled" onload="loaded(this)"></iframe>
<iframe id=c srcdoc="<p>x" onload="loaded(this)"></iframe><iframe id=d src="OTHER/handler" onload="loaded(this)"></iframe>"""),
            "/plain": bare("<p>text"),
            "/styled": bare("<link rel=stylesheet href=/sheet><p>text"),
            "/sheet": ([("Content-Type", "text/css")], "p { color: red }"),
            "/handler": bare("""<body onload="parent.postMessage('handler ran', '*')">"""),
        }
    got, server, log = run(display, browser, left_alone)
    once = {"a": 1, "b": 1, "c": 1, "d": 1}
    compare("scriptless", got, {"early": once, "loads": once, "said": ["handler ran"], "count": 4}, log)
    # The page's own and the one with a handler
    checks.equal("scriptless: pages that got a window", log.count(started), 2)

    def reached():
        return {
            "/": page("""<script>
var loads = 0;
onload = function () {
  var f = document.getElementById('f'), w = f.contentWindow, d = f.contentDocument;
  R.document = [d.readyState, d.getElementById('t').textContent, d.URL === location.origin + '/plain', w.document === d, w.frameElement === f];
  R.style = w.getComputedStyle(d.getElementById('t')).color;
  w.addEventListener('load', function () { R.late = true; });
  w.eval('var made = 1'); R.eval = w.made;
  d.getElementById('t').onclick = function () { R.clicked = true; }; d.getElementById('t').click();
  setTimeout(function () { R.loads = loads; done(); }, 400);
};</script><iframe id=f src="/plain" onload="loads++"></iframe>"""),
            "/plain": bare("<style>p { color: rgb(1, 2, 3) }</style><p id=t>text"),
        }
    got, server, log = run(display, browser, reached)
    compare("scriptless, reached", got, {
        "document": ["complete", "text", True, True, True], "style": "rgb(1, 2, 3)", "eval": 1, "clicked": True, "loads": 1,
        "late": "(nothing)",
    }, log)

    if not has_input("scriptless"):
        return

    def typed():
        return {
            "/": page("""<iframe id=f src="OTHER/form"></iframe><script>
onload = function () { setTimeout(function () { fetch('/hit?ready'); }, 500); };</script>"""),
            "/form": bare("<form action=/sent><input name=q><input type=checkbox name=c></form>"),
            "/sent": bare("""<script>parent.postMessage(location.search, '*')</script>"""),
        }
    state = {"screen": None}

    def step(server):
        if state["screen"] or "ready" not in hits(server):
            return
        state["screen"] = Screen(display.name)
        keys = state["screen"].keys
        keys.focus_browser()
        time.sleep(0.3)
        for combo in ["Tab", "a", "Tab", "space", "shift+Tab", "Return"]:
            keys.combo(combo)
            time.sleep(0.2)

    def listening():
        routes = typed()
        base, text = routes["/"]
        routes["/"] = base, text.replace("onload =", "onmessage = function (e) { R.sent = e.data; done(); };\nonload =")
        return routes
    got, server, log = run(display, browser, listening, step=step)
    if state["screen"]:
        state["screen"].close()
    compare("scriptless, typed in", got, {"sent": "?q=a&c=on"}, log)


CASES = {"basics": basics, "scriptless": scriptless, "ports": ports, "unpainted": unpainted, "cross": cross, "sandbox": sandbox, "policies": policies, "cookies": cookies, "dynamic": dynamic,
         "navigation": navigation, "history": history, "leaving": leaving, "focus": focus, "made": made, "viewport": viewport, "scrollbar": scrollbar, "storage": storage, "painting": painting,
         "tabbing": tabbing, "windowfocus": windowfocus, "downloads": downloads}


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
