#!/usr/bin/env python3
# Copyright (c) 2026 KetiveeAI. All rights reserved.
# Licensed under KPL-2.0. See LICENSE file for details.
"""isolation_test.py BROWSER [CASE...]: pages in processes of their own, ZEPRA_SITE_ISOLATION=1
(exit 77: no Xvfb or libXtst, or not Linux on x86-64, skipped; with CI set it fails then).

The real browser against local servers. http://127.0.0.1 and http://localhost
are two origins, and so are two ports of one of them. A page process is a
child of the browser with --page-process in its command line. Nothing in the
browser helps this test: it reads a page's memory through files that it opened
in the moment before the process shuts itself in, and makes system calls there
as a debugger that it attached in that moment.
"""

import contextlib
import ctypes
import errno
import json
import os
import platform
import queue
import secrets
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "test", "layouttest"))
sys.path.insert(0, os.path.join(ROOT, "tools", "beta-sweep"))
from harness import Checks, Display, Server, html, png

checks = Checks()


def until(test, timeout=15.0):
    """What test() gives once that is something, or the last nothing"""
    end = time.time() + timeout
    while True:
        value = test()
        if value or time.time() > end:
            return value
        time.sleep(0.05)


class PageProcess:
    """A page process, with its memory opened while that was still allowed"""

    def __init__(self, pid):
        self.pid, self.maps, self.memory, self.refused = pid, None, None, ""
        try:
            self.maps = open(f"/proc/{pid}/maps", "rb", buffering=0)
            self.memory = os.open(f"/proc/{pid}/mem", os.O_RDONLY)
        except OSError as error:
            self.refused = str(error)

    def close(self):
        if self.maps:
            self.maps.close()
        if self.memory is not None:
            os.close(self.memory)

    def alive(self):
        try:
            with open(f"/proc/{self.pid}/stat") as stat:
                return stat.read().rsplit(")", 1)[1].split()[0] not in "ZX"
        except OSError:
            return False

    def threads(self):
        """(Seccomp, NoNewPrivs) of every thread"""
        found = []
        for thread in os.listdir(f"/proc/{self.pid}/task"):
            with open(f"/proc/{self.pid}/task/{thread}/status") as status:
                lines = dict(line.split(":", 1) for line in status if ":" in line)
            found.append((lines["Seccomp"].strip(), lines["NoNewPrivs"].strip()))
        return found

    def mappings(self):
        """(start, end, "rwxp", file) of all its memory"""
        self.maps.seek(0)
        listing = b""
        while part := self.maps.read(1 << 16):
            listing += part
        for line in listing.decode(errors="replace").splitlines():
            fields = line.split(None, 5)
            yield *(int(n, 16) for n in fields[0].split("-")), fields[1], fields[5] if len(fields) > 5 else ""

    def holds(self, *texts):
        """Which of the texts are in its memory, as bytes or as UTF-16; None: it could not be read"""
        if self.memory is None:
            return None
        wanted = {text: (text.encode(), text.encode("utf-16-le")) for text in texts}
        found, bytes_read, overlap = set(), 0, 128
        for start, end, may, file in self.mappings():
            # (what it only reads from files of the system is the same in every process)
            if "r" not in may or ("w" not in may and file.startswith("/usr/")):
                continue
            tail = b""
            while start < end:
                try:
                    part = os.pread(self.memory, min(end - start, 1 << 22), start)
                except OSError:   # (vvar, or gone since the list was made)
                    break
                if not part:
                    break
                start += len(part)
                bytes_read += len(part)
                part = tail + part
                found.update(text for text, forms in wanted.items() if any(form in part for form in forms))
                tail = part[-overlap:]
        return found if bytes_read else None


class Debugger:
    """Makes system calls in the first thread of a process (ptrace, x86-64). Only for the thread that made it."""

    CONT, STEP, GET, SET, SEIZE, INTERRUPT = 7, 9, 12, 13, 0x4206, 0x4207
    RAX, ORIG_RAX, RIP, RSP, ARGUMENTS = 10, 15, 16, 19, (14, 13, 12, 7, 9, 8)   # places in user_regs_struct
    EVERY_CHILD = 0x40000000   # __WALL

    def __init__(self, process):
        self.process, self.libc = process, ctypes.CDLL(None, use_errno=True)
        self.libc.ptrace.argtypes = [ctypes.c_long, ctypes.c_long, ctypes.c_void_p, ctypes.c_void_p]
        self.libc.ptrace.restype = ctypes.c_long
        self.memory = os.open(f"/proc/{process.pid}/mem", os.O_RDWR)
        self.ask(self.SEIZE)

    def ask(self, request, data=None):
        if self.libc.ptrace(request, self.process.pid, None, data) == -1:
            raise OSError(ctypes.get_errno(), f"ptrace request {request}")

    def serve(self):
        """Lets it have the signal that it was stopped for; False: it ended"""
        pid, status = os.waitpid(self.process.pid, os.WNOHANG | self.EVERY_CHILD)
        if pid and os.WIFSTOPPED(status):
            self.ask(self.CONT, 0 if status >> 16 else os.WSTOPSIG(status))
        return not pid or os.WIFSTOPPED(status)

    def stop(self, request, go_on):
        """Has it stop, or make a step (a signal that comes first is let through)"""
        self.ask(request)
        while True:
            _, status = os.waitpid(self.process.pid, self.EVERY_CHILD)
            if not os.WIFSTOPPED(status):
                raise OSError(errno.ESRCH, "it ended")
            if os.WSTOPSIG(status) == signal.SIGTRAP:
                return
            self.ask(go_on, os.WSTOPSIG(status))

    def instruction(self):
        """Where its C library has a `syscall`"""
        for start, end, may, file in self.process.mappings():
            if "x" in may and "/libc.so" in file:
                return start + os.pread(self.memory, end - start, start).index(b"\x0f\x05")
        raise OSError(errno.ENOENT, "no C library")

    def call(self, calls):
        """The kernel's answer to each (number, arguments...); bytes are passed as a pointer to them"""
        instruction = self.instruction()
        self.stop(self.INTERRUPT, self.CONT)
        before, answers = (ctypes.c_ulonglong * 27)(), []
        self.ask(self.GET, before)
        for number, *arguments in calls:
            registers, room = type(before)(*before), before[self.RSP] - 4096
            for place, value in zip(self.ARGUMENTS, arguments + [0] * (6 - len(arguments))):
                if isinstance(value, bytes):
                    os.pwrite(self.memory, value + b"\0", room)
                    value, room = room, room + len(value) + 1
                registers[place] = value & (1 << 64) - 1
            # (-1: the kernel is not to go on with what it was stopped in)
            registers[self.RAX], registers[self.ORIG_RAX], registers[self.RIP] = number, (1 << 64) - 1, instruction
            self.ask(self.SET, registers)
            self.stop(self.STEP, self.STEP)
            self.ask(self.GET, registers)
            answers.append(ctypes.c_longlong(registers[self.RAX]).value)
        self.ask(self.SET, before)
        self.ask(self.CONT)
        return answers


class Browser:
    """The browser in a fresh profile, its log, and every page process it starts"""

    def __init__(self, program, display, url, isolated=True, inside=(), debugged=False):
        from frames_test import Screen
        self.home = tempfile.mkdtemp(prefix="zepra-isolation-")
        for name in ("config", "data", "cache"):
            os.mkdir(f"{self.home}/{name}")
        env = dict(os.environ, DISPLAY=display.name, HOME=self.home, XDG_CONFIG_HOME=self.home + "/config",
                   XDG_DATA_HOME=self.home + "/data", XDG_CACHE_HOME=self.home + "/cache", ZEPRA_UPDATES="store")
        env.pop("ZEPRA_SITE_ISOLATION", None)
        if isolated:
            env["ZEPRA_SITE_ISOLATION"] = "1"
        self.started, self.ended = [], threading.Event()
        self.debugged, self.debuggers, self.asked, self.answers = debugged, {}, queue.Queue(), queue.Queue()
        with open(self.home + "/browser.log", "wb") as log:
            self.proc = subprocess.Popen([*inside, program, url], env=env, stdout=log, stderr=subprocess.STDOUT)
        self.watcher = threading.Thread(target=self.watch, daemon=True)
        self.watcher.start()
        self.screen = Screen(display.name)
        self.keys = self.screen.keys

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        if self.running():
            self.proc.send_signal(signal.SIGTERM)
            try:
                self.proc.wait(10)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        self.ended.set()
        self.watcher.join()
        self.screen.close()
        for page in self.started:
            page.close()
        shutil.rmtree(self.home, ignore_errors=True)

    def running(self):
        return self.proc.poll() is None

    def children(self):
        pids = []
        for task in os.listdir(f"/proc/{self.proc.pid}/task"):
            with contextlib.suppress(OSError), open(f"/proc/{self.proc.pid}/task/{task}/children") as listed:
                pids += map(int, listed.read().split())
        return pids

    def watch(self):
        """Opens the memory of each page process as soon as there is one: about 0.1 s later it may not"""
        known = set()
        while not self.ended.is_set():
            with contextlib.suppress(OSError):
                for pid in self.children():
                    if pid in known:
                        continue
                    with contextlib.suppress(OSError), open(f"/proc/{pid}/cmdline", "rb") as line:
                        if b"--page-process" in line.read().split(b"\0"):
                            known.add(pid)
                            self.started.append(PageProcess(pid))
                            if self.debugged:
                                self.debuggers[pid] = Debugger(self.started[-1])
            self.debuggers = {pid: debugger for pid, debugger in self.debuggers.items() if debugger.serve()}
            with contextlib.suppress(queue.Empty):
                pid, calls = self.asked.get_nowait()
                try:
                    self.answers.put(self.debuggers[pid].call(calls))
                except (OSError, KeyError, ValueError) as error:
                    self.answers.put(repr(error))
            time.sleep(0.003)

    def call_in(self, page, calls):
        """Makes these system calls in a page process: the answers, or a text that says why not"""
        self.asked.put((page.pid, calls))
        return self.answers.get(timeout=10)

    def pages(self):
        return [page for page in self.started if page.alive()]

    def page(self):
        """The only page process there is, once there is only one"""
        until(lambda: len(self.pages()) == 1, 5)
        pages = self.pages()
        return pages[0] if len(pages) == 1 else None

    def log(self):
        with open(self.home + "/browser.log", errors="replace") as log:
            return log.read()

    def find(self, colour):
        """The middle of what is painted in exactly this colour"""
        from frames_test import box_of
        box = until(lambda: box_of(self.screen.grab(), colour), 8)
        return box and (box[0] + box[2] // 2, box[1] + box[3] // 2)

    def click(self, colour):
        at = self.find(colour)
        if at:
            self.keys.focus_browser()
            self.keys.click(*at)
        return at is not None

    def press(self, combination):
        self.keys.focus_browser()
        self.keys.combo(combination)

    def go(self, url):
        self.press("ctrl+l")
        time.sleep(0.1)
        self.keys.type(url)
        self.keys.combo("Return")


RELOAD, TRY_AGAIN = (100, 62), (425, 397)   # the browser's own buttons, in its window of 1280x800
LINK, BUTTON, PUSH, FIELD, SEND = (150, 60, 190), (240, 200, 20), (20, 200, 90), (10, 120, 200), (200, 10, 100)


def rgb(colour):
    return "rgb(%d,%d,%d)" % colour


def block(colour, tag="div", attributes="", inside=""):
    return f'<{tag} {attributes} style="display:block;width:120px;height:40px;border:0;background:{rgb(colour)};color:{rgb(colour)}">{inside}</{tag}>'


def served():
    server = Server()
    server.routes["/hit"] = [("Content-Type", "text/plain")], "ok"
    return server


def hit(server, name):
    """What a page said about it, once it has"""
    found = until(lambda: [r for r in server.seen("/hit") if name in r.query])
    return found[-1].query[name] if found else None


def count(server, name):
    return len([r for r in server.seen("/hit") if name in r.query])


# ---------------------------------------------------------------------------
# A page works as it does in the browser's own process
# ---------------------------------------------------------------------------

APP = """<style>body{margin:0;background:#fff} @font-face{font-family:Served;src:url(/font.ttf)}
#styled{width:123px;height:7px} #wide,#narrow{position:absolute;top:1500px;font:20px Served}</style>
<div id=styled></div><img id=image src="/image.png" width=60 height=30><span id=wide>WWWWWWWW</span><span id=narrow>iiiiiiii</span>
%s%s
<input id=field style="display:block;width:120px;height:40px;border:0;background:%s">
<form method=post action="/posted"><input type=hidden name=word value="sent on"><button id=send
 style="display:block;width:120px;height:40px;border:0;background:%s"></button></form>
<div style="height:3000px"></div>
<script>
function say(name, value) { fetch('/hit?' + name + '=' + encodeURIComponent(value)); }
function id(name) { return document.getElementById(name); }
var pushed = 0, told = false;
id('button').onclick = function (e) { say('click', [e.isTrusted, e.target.id, e.clientX > 0, e.clientX < 120]); };
id('push').onclick = function () { pushed++; history.pushState({n: pushed}, '', '/app?pushed'); say('push', [history.length > 1, location.search, history.state.n]); };
onpopstate = function (e) { say('popstate', [JSON.stringify(e.state), location.pathname + location.search, pushed]); };
id('field').oninput = function () { if (this.value.length > 2) say('typed', [this.value, document.activeElement === this]); };
onscroll = function () { if (scrollY > 50 && !told) { told = true; say('scroll', [scrollY > 50, scrollX]); } };
onload = function () {
  var kept = localStorage.getItem('kept'), visits = +sessionStorage.getItem('visits') + 1;
  localStorage.setItem('kept', 'value'); sessionStorage.setItem('visits', visits);
  // The font may come after load: document.fonts.load() does not wait for it yet
  var looks = 0;
  document.fonts.load('20px Served').then(function tell() { setTimeout(function () {
    if (id('wide').offsetWidth !== id('narrow').offsetWidth && ++looks < 15) return tell();
    say('loaded', JSON.stringify({visits: visits, kept: kept, cookie: document.cookie, width: getComputedStyle(id('styled')).width,
      image: [id('image').naturalWidth, id('image').naturalHeight], font: id('wide').offsetWidth === id('narrow').offsetWidth,
      host: location.hostname, focus: document.hasFocus(), view: [innerWidth, innerHeight, devicePixelRatio], zone: new Date(0).getTimezoneOffset()}));
  }, 300); });
};
</script>""" % (block(BUTTON, attributes="id=button"), block(PUSH, attributes="id=push"), rgb(FIELD), rgb(SEND))


def fixed_width_font():
    """A font of this machine whose letters all have one width: no other page font does that"""
    for path in ("/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf", "/usr/share/fonts/truetype/liberation/LiberationMono-Regular.ttf"):
        if os.path.exists(path):
            with open(path, "rb") as font:
                return font.read()
    return None


def use_page(program, display, isolated):
    """A user's visit to a page: (all it said, what the server saw, how many page processes there were)"""
    server = served()
    font = fixed_width_font()
    server.routes.update({
        "/app": lambda request: (200, [("Content-Type", "text/html"), ("Set-Cookie", "plain=1"),
                                       ("Set-Cookie", "hidden=2; HttpOnly")], html(APP)[1]),
        "/image.png": ([("Content-Type", "image/png")], png(60, 30)),
        "/font.ttf": ([("Content-Type", "font/ttf")], font or b""),
        "/posted": html("<script>fetch('/hit?posted=' + document.referrer.split('/').pop())</script>"),
    })
    said = {}
    with Browser(program, display, f"http://127.0.0.1:{server.port}/app", isolated) as browser:

        def note(name):
            said[name] = hit(server, name)

        def loaded(times):
            until(lambda: count(server, "loaded") >= times)
            said[f"loaded {times}"] = json.loads(hit(server, "loaded") or "{}")

        loaded(1)
        browser.press("F5")
        loaded(2)
        browser.click(BUTTON)
        note("click")
        browser.click(FIELD)
        time.sleep(0.3)
        browser.keys.type("abc")
        note("typed")
        browser.click(PUSH)
        note("push")
        browser.press("alt+Left")
        note("popstate")
        for _ in range(3):
            browser.keys.click(700, 500, 5)
        note("scroll")
        for _ in range(8):
            browser.keys.click(700, 500, 4)
        browser.click(SEND)
        note("posted")
        browser.press("alt+Left")
        loaded(3)
        started = len(browser.started)
        problems = [page.refused for page in browser.started if page.refused]
        said["alive"] = browser.running()
    posted = server.seen("/posted")
    said["form"] = [(r.method, r.body.decode()) for r in posted]
    said["cookies"] = [r.cookies() for r in server.seen("/app")]
    if not font:
        print("web font: no font with letters of one width here, not checked")
    return said, started, problems, font is not None


def works(program, display):
    said, started, problems, has_font = use_page(program, display, True)
    first, again = said["loaded 1"], said["loaded 2"]
    checks.equal("the script ran and the style applied", first.get("width"), "123px")
    checks.equal("the image has its size", first.get("image"), [60, 30])
    if has_font:
        checks.equal("the web font is used", first.get("font"), True)
    checks.equal("no localStorage at first", first.get("kept"), None)
    checks.equal("localStorage and sessionStorage after a reload", (again.get("kept"), again.get("visits")), ("value", 2))
    checks.equal("document.cookie lacks the HttpOnly one", again.get("cookie"), "plain=1")
    checks.equal("the server got both", said["cookies"][1:2], [["hidden", "plain"]])
    checks.equal("a click", said["click"], "true,button,true,true")
    checks.equal("typed text", said["typed"], "abc,true")
    checks.equal("pushState", said["push"], "true,?pushed,1")
    checks.equal("Back to the entry before it", said["popstate"], "null,/app,1")
    checks.equal("the wheel scrolls", said["scroll"], "true,0")
    checks.equal("the form", said["form"], [("POST", "word=sent+on")])
    checks.equal("the page after it", said["posted"], "app")
    checks.equal("Back to the page", said["loaded 3"].get("visits"), 3)
    checks.equal("it ran in processes of its own", started >= 4, True)
    checks.equal("the browser runs", said["alive"], True)

    here, started, problems, _ = use_page(program, display, False)
    checks.equal("without the flag there is no page process", started, 0)
    for name in here:
        checks.equal(f"without the flag the same: {name}", here[name], said[name])


# ---------------------------------------------------------------------------
# One origin, one process
# ---------------------------------------------------------------------------

def apart(program, display):
    one, two = served(), served()
    a, b, port = f"http://127.0.0.1:{one.port}", f"http://localhost:{one.port}", f"http://127.0.0.1:{two.port}"
    of_a, of_b, of_port, hidden = (f"{name}{secrets.token_hex(16)}" for name in ("secretofa", "secretofb", "secretofp", "secretofh"))
    said = "<script>onload = function () { fetch('/hit?%s=' + document.body.textContent.length); };</script>"
    one.routes.update({
        # (the secret comes from a request: it is in no address and in no other page)
        "/a": lambda r: (200, [("Content-Type", "text/html"), ("Set-Cookie", f"hidden={hidden}; HttpOnly")],
                         html(block(LINK, "a", f'href="{b}/b"') + "<pre id=p></pre><script>fetch('/a.json').then(function (r) { return r.text(); })"
                              ".then(function (t) { document.getElementById('p').textContent = t; fetch('/hit?a'); });</script>")[1]),
        "/a.json": ([("Content-Type", "application/json")], json.dumps({"secret": of_a})),
        "/framed": html(f"<p>{of_a}</p><script>fetch('/hit?framed');</script>"),
        "/b": html(block(LINK, "a", f'href="{port}/port"') + f"<p>{of_b}</p><iframe src='{a}/framed'></iframe><img src='{a}/a.json'>"
                   f"<script>fetch('{a}/a.json', {{mode: 'no-cors'}}).then(function () {{ fetch('/hit?b'); }});</script>"),
    })
    two.routes["/port"] = html(f"<p>{of_port}</p><iframe src='{a}/framed'></iframe><iframe src='/own'></iframe>" + said % "port")
    two.routes["/own"] = html("<script>fetch('/hit?own');</script>")

    with Browser(program, display, a + "/a") as browser:
        checks.equal("A shows", hit(one, "a"), "")
        first = browser.page()
        checks.equal("A has a process, not the browser's", first is not None and first.pid != browser.proc.pid, True)
        if not first:
            return
        until(lambda: "ready" in browser.log(), 3)
        states = first.threads()
        checks.equal("every thread of it is under the filter", (len(states) > 1, set(states)), (True, {("2", "1")}))
        checks.equal("its memory was opened in time", first.refused, "")
        checks.equal("A's secret is in A, the HttpOnly cookie is not", first.holds(of_a, hidden), {of_a})
        checks.equal("the browser had that cookie", one.seen("/a.json")[0].cookies(), ["hidden"])

        checks.equal("the link to B", browser.click(LINK), True)
        checks.equal("B shows", hit(one, "b"), "")
        checks.equal("A's process is gone within 2 s", bool(until(lambda: not first.alive(), 2)), True)
        second = browser.page()
        checks.equal("B has a process of its own", second is not None and second.pid not in (first.pid, browser.proc.pid), True)
        if not second:
            return
        time.sleep(0.5)   # (for what should not arrive)
        checks.equal("its memory was opened in time", second.refused, "")
        checks.equal("B asked for A's secret twice, as an image and with fetch()", len(one.seen("/a.json")), 3)
        checks.equal("B's own secret is in B, A's is not", second.holds(of_a, of_b, hidden), {of_b})
        checks.equal("the frame of A did not run in B", count(one, "framed"), 0)

        checks.equal("the link to another port", browser.click(LINK), True)
        hit(two, "port")
        checks.equal("its frame of the same port runs", hit(two, "own"), "")
        third = browser.page()
        checks.equal("the other port has a process of its own", third is not None and third.pid not in (first.pid, second.pid), True)
        time.sleep(0.5)
        checks.equal("its frame of the first port does not run", (count(one, "framed"), len(one.seen("/framed"))), (0, 0))
        if third:
            checks.equal("only its own secret is in it", third.holds(of_a, of_b, of_port), {of_port})

        # Two tabs side by side
        browser.press("ctrl+t")
        time.sleep(0.5)
        browser.go(a + "/a")
        until(lambda: count(one, "a") == 2)
        pids = {page.pid for page in browser.pages()}
        checks.equal("two tabs, two processes", (len(pids), third is not None and third.pid in pids), (2, True))
        checks.equal("the browser runs", browser.running(), True)


# ---------------------------------------------------------------------------
# Pages that fail
# ---------------------------------------------------------------------------

def killed(program, display):
    server = served()
    server.routes["/"] = html("<p>here</p><script>fetch('/hit?page');</script>")
    with Browser(program, display, f"http://127.0.0.1:{server.port}/") as browser:
        checks.equal("the page shows", hit(server, "page"), "")
        page = browser.page()
        if not page:
            checks.equal("it has a process", None, "one")
            return
        os.kill(page.pid, signal.SIGKILL)
        ended = f"page process {page.pid} tab 1 failed: Ended"
        checks.equal("the log says it ended", bool(until(lambda: ended in browser.log(), 5)), True)
        checks.equal("and how", bool(until(lambda: f"page process {page.pid} tab 1 ended by signal 9" in browser.log(), 5)), True)
        before = len(server.requests)
        time.sleep(1.5)
        checks.equal("the browser runs, and asks for nothing by itself",
                     (browser.running(), len(server.requests) - before, len(browser.pages())), (True, 0, 0))
        browser.press("F5")
        checks.equal("F5 loads the page again", bool(until(lambda: count(server, "page") == 2)), True)
        again = browser.page()
        checks.equal("in a new process", again is not None and again.pid != page.pid, True)


def killed_while_loading(program, display):
    server, answer = served(), threading.Event()

    def slow(content):
        answer.wait(20)
        return 200, content[0], content[1]

    script = [("Content-Type", "text/javascript")], "fetch('/hit?ran');"
    server.routes.update({
        "/start": html("<script>fetch('/hit?start');</script>"),
        "/document": lambda request: slow(html("<script>fetch('/hit?document');</script>")),
        "/half": html("<p>half</p><script>fetch('/hit?half');</script><script src='/slow.js'></script>"),
        "/slow.js": lambda request: slow(script),
    })
    site = f"http://127.0.0.1:{server.port}"
    with Browser(program, display, site + "/start") as browser:
        hit(server, "start")
        first = browser.page()

        # The process that waits for a document, while the page before it still shows
        browser.go(site + "/document")
        until(lambda: server.seen("/document") and len(browser.pages()) == 2)
        coming = browser.pages()[-1]
        checks.equal("the next page has a process before its document came", first is not None and coming.pid != first.pid, True)
        os.kill(coming.pid, signal.SIGKILL)
        checks.equal("killed then: the log says so", bool(until(lambda: f"page process {coming.pid} tab 1 failed: Ended" in browser.log(), 5)), True)
        answer.set()
        time.sleep(1.5)
        checks.equal("its document runs nowhere, and nothing is asked for again", (count(server, "document"), len(server.seen("/document"))), (0, 1))
        checks.equal("the browser runs", browser.running(), True)
        browser.keys.click(*TRY_AGAIN)
        checks.equal("Try again loads it", bool(until(lambda: count(server, "document") == 1)), True)

        # The process of a page that came in part
        answer.clear()
        browser.go(site + "/half")
        checks.equal("half a page runs", hit(server, "half"), "")
        until(lambda: server.seen("/slow.js"))
        half = browser.page()
        if half:
            os.kill(half.pid, signal.SIGKILL)
        checks.equal("killed then: the log says so", bool(half and until(lambda: f"page process {half.pid} tab 1 failed: Ended" in browser.log(), 5)), True)
        answer.set()
        time.sleep(1.5)
        checks.equal("the rest runs nowhere, no process is left", (count(server, "ran"), len(browser.pages()), browser.running()), (0, 0, True))
        browser.press("F5")
        checks.equal("F5 loads all of it", bool(until(lambda: count(server, "ran") == 1)), True)


def killed_behind(program, display):
    server = served()
    for name in ("behind", "front"):
        server.routes["/" + name] = html(f"<script>fetch('/hit?{name}'); setInterval(function () {{ fetch('/hit?{name}runs'); }}, 200);</script>")
    site = f"http://127.0.0.1:{server.port}"
    with Browser(program, display, site + "/behind") as browser:
        hit(server, "behind")
        behind = browser.page()
        browser.press("ctrl+t")
        time.sleep(0.5)
        browser.go(site + "/front")
        checks.equal("both tabs show", (hit(server, "front"), len(browser.pages())), ("", 2))
        front = [page for page in browser.pages() if behind is None or page.pid != behind.pid][0]
        if behind:
            os.kill(behind.pid, signal.SIGKILL)
        checks.equal("the log says it ended", bool(behind and until(lambda: f"page process {behind.pid} tab 1 failed: Ended" in browser.log(), 5)), True)
        before = count(server, "frontruns")
        checks.equal("the page in front goes on", bool(until(lambda: count(server, "frontruns") > before + 3, 5)), True)
        checks.equal("in its process, the only one left", [page.pid for page in browser.pages()], [front.pid])
        checks.equal("nothing was loaded again", (count(server, "behind"), count(server, "front")), (1, 1))
        browser.press("ctrl+1")
        time.sleep(1)
        browser.press("F5")
        checks.equal("F5 in that tab loads its page again", bool(until(lambda: count(server, "behind") == 2)), True)
        checks.equal("in a new process, next to the other", (len(browser.pages()), front.alive()), (2, True))


def busy(program, display):
    """A script that never ends: what the browser itself can do about it"""
    server = served()
    server.routes.update({
        "/first": html(block(LINK, "a", 'href="/busy"') + "<script>fetch('/hit?first');</script>"),
        "/busy": html(block(BUTTON, attributes="id=button") + """<script>fetch('/hit?busy');
document.getElementById('button').onclick = function () {
  fetch('/hit?stuck');
  setTimeout(function () { while (true) {} }, 200);
};</script>"""),
    })
    with Browser(program, display, f"http://127.0.0.1:{server.port}/first") as browser:
        hit(server, "first")
        browser.click(LINK)
        hit(server, "busy")
        ways = [("F5", "busy", lambda: browser.press("F5")), ("ctrl+r", "busy", lambda: browser.press("ctrl+r")),
                ("the Reload button", "busy", lambda: browser.keys.click(*RELOAD)), ("alt+Left", "first", lambda: browser.press("alt+Left"))]
        for time_of_it, (way, wanted, act) in enumerate(ways, 1):
            stuck = browser.page()
            browser.click(BUTTON)
            until(lambda: count(server, "stuck") == time_of_it)
            time.sleep(1.5)
            before = count(server, wanted)
            act()
            # (the browser waits 1 s for the page to take a key, and then does it)
            checks.equal(f"{way} on a busy page", bool(until(lambda: count(server, wanted) == before + 1, 6)), True)
            checks.equal(f"{way}: the busy process is gone", bool(stuck and until(lambda: not stuck.alive(), 3)), True)
            if stuck and stuck.alive():   # for the ways after this one
                browser.keys.click(*RELOAD)
                until(lambda: not stuck.alive(), 5)
                time.sleep(1)
        checks.equal("the browser runs", browser.running(), True)


# ---------------------------------------------------------------------------
# What a page process may ask the kernel for
# ---------------------------------------------------------------------------

def ordinary(calls):
    """What an ordinary process gets for the same calls"""
    with subprocess.Popen(["sleep", "60"]) as proc:
        try:
            time.sleep(0.3)
            return Debugger(PageProcess(proc.pid)).call(calls)
        finally:
            proc.kill()


def refused(program, display):
    server = served()
    server.routes["/"] = html("<script>fetch('/hit?page'); setInterval(function () { fetch('/hit?runs'); }, 200);</script>")
    with tempfile.TemporaryDirectory(prefix="zepra-isolation-") as folder, Browser(
            program, display, f"http://127.0.0.1:{server.port}/", debugged=True) as browser:
        hit(server, "page")
        page = browser.page()
        if not page:
            checks.equal("it has a process", None, "one")
            return
        with open(folder + "/secret", "w") as file:
            file.write("secret")
        secret, made, here = f"{folder}/secret".encode(), f"{folder}/made".encode(), -100   # (AT_FDCWD)
        address = bytes((2, 0, *server.port.to_bytes(2, "big"), 127, 0, 0, 1)) + bytes(8)
        files = {   # (the numbers of x86-64)
            "open": (2, secret, os.O_RDONLY),
            "openat": (257, here, secret, os.O_RDONLY),
            "openat of a folder": (257, here, b"/", os.O_RDONLY | os.O_DIRECTORY),
            "openat of a new file": (257, here, made, os.O_CREAT | os.O_WRONLY, 0o600),
            "stat": (4, secret, bytes(256)),
            "readlink": (89, b"/proc/self/exe", bytes(256), 256),
            "unlink": (87, made),
        }
        network = {
            "a TCP socket": (41, 2, 1, 0),
            "a UDP socket": (41, 2, 2, 0),
            "a socket of this machine": (41, 1, 1, 0),
            "a pair of sockets": (53, 1, 1, 0, bytes(8)),
        }
        processes = {"a signal to the browser": (62, browser.proc.pid, 0)}
        connect = lambda socket: (42, socket, address, 16)
        calls = {**files, **network, **processes}

        # First that these calls do work, or the refusals would say nothing
        plain = dict(zip(calls, ordinary(list(calls.values()))))
        checks.equal("an ordinary process may do all of it", [name for name in calls if plain[name] < 0], [])
        checks.equal("and connect", ordinary([(41, 2, 1, 0), connect(3)]), [3, 0])

        calls = {"getpid": (39,), **calls, "connect": connect(0)}
        answers = browser.call_in(page, list(calls.values()))
        got = dict(zip(calls, answers)) if isinstance(answers, list) else {"getpid": answers}
        checks.equal("system calls can be made in the page process", got.pop("getpid"), page.pid)
        checks.equal("each of the others is refused there", got, {name: -errno.EPERM for name in calls if name != "getpid"})
        before = count(server, "runs")
        checks.equal("the page runs on", bool(until(lambda: count(server, "runs") > before + 2, 5)), True)
        checks.equal("in the same process", (page.alive(), len(browser.started)), (True, 1))


# Refuses seccomp(2) (EPERM) to the program it becomes, and to all that starts
NO_FILTERS = r"""
import ctypes, os, struct, sys
code = b"".join(struct.pack("<HBBI", *line) for line in (
    (0x20, 0, 0, 0),             # the number of the call
    (0x15, 0, 1, 317),           # seccomp on x86-64
    (0x06, 0, 0, 0x00050001),    # EPERM
    (0x06, 0, 0, 0x7fff0000)))   # allowed
held = ctypes.create_string_buffer(code, len(code))
class Program(ctypes.Structure):
    _fields_ = [("length", ctypes.c_ushort), ("filter", ctypes.c_void_p)]
libc = ctypes.CDLL(None, use_errno=True)
if libc.prctl(38, 1, 0, 0, 0) or libc.prctl(22, 2, ctypes.byref(Program(4, ctypes.addressof(held))), 0, 0):
    sys.exit("no filter: " + os.strerror(ctypes.get_errno()))
os.execv(sys.argv[1], sys.argv[1:])
"""


def shut_out(program, display):
    server = served()
    server.routes.update({
        "/": html("<img src='/image.png'><script src='/script.js'></script><script>fetch('/hit?page');</script>"),
        "/image.png": ([("Content-Type", "image/png")], png(60, 30)),
        "/script.js": ([("Content-Type", "text/javascript")], "fetch('/hit?script');"),
    })
    launcher = [sys.executable, "-I", "-c", NO_FILTERS]
    with Browser(program, display, f"http://127.0.0.1:{server.port}/", inside=launcher) as browser:
        failed = until(lambda: [line for line in browser.log().splitlines() if "[Isolation]" in line and " failed: Sandbox" in line])
        checks.equal("without its filter the page process gives up", len(failed), 1)
        checks.equal("the document was asked for", bool(until(lambda: server.seen("/"), 5)), True)
        time.sleep(1.5)
        checks.equal("and nothing of it ran or loaded anywhere", sorted({r.path for r in server.requests}), ["/"])
        checks.equal("no page process is left, the browser runs", (len(browser.pages()), browser.running()), (0, True))
    # The same page and launcher do work where no page process is asked for
    with Browser(program, display, f"http://127.0.0.1:{server.port}/", isolated=False, inside=launcher) as browser:
        checks.equal("without the flag that page loads there", (hit(server, "script"), hit(server, "page")), ("", ""))


CASES = [works, apart, killed, killed_while_loading, killed_behind, busy, refused, shut_out]


def main():
    missing = None
    if not shutil.which("Xvfb") or not sys.platform.startswith("linux") or platform.machine() != "x86_64":
        missing = "Xvfb, and Linux on x86-64"
    try:
        ctypes.CDLL("libXtst.so.6")
    except OSError:
        missing = missing or "libXtst"
    if missing:
        print(f"needs {missing}: " + ("must run in CI" if os.environ.get("CI") else "skipped"))
        return 1 if os.environ.get("CI") else 77
    program, wanted = os.path.abspath(sys.argv[1]), sys.argv[2:]
    for case in CASES:
        if wanted and case.__name__ not in wanted:
            continue
        print(f"-- {case.__name__}", flush=True)
        with Display() as display:   # one each: its window is the only one there
            case(program, display)
    print(f"{checks.failed} failed" if checks.failed else "all passed")
    return 1 if checks.failed else 0


if __name__ == "__main__":
    sys.exit(main())
