#!/usr/bin/env python3
# Copyright (c) 2026 KetiveeAI. All rights reserved.
# Licensed under KPL-2.0. See LICENSE file for details.
"""tab_unload_test.py BROWSER: which answers to a form a background tab may drop (exit 77: no Xvfb, skipped).

A page that came from a POST stays, as its address alone brings another page.
Not when a site's check of the browser made that POST by itself, on the
address the user asked for.
"""

import ctypes
import os
import shutil
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "test", "securitytest"))
sys.path.insert(0, os.path.join(ROOT, "tools", "beta-sweep"))
from harness import Checks, Display, Server, browse, html

IDLE_S = 2
checks = Checks()
SELF_POST = "<form method=post action='{0}'><input type=hidden name=ok value=1></form><script>setTimeout(function () {{ document.forms[0].submit(); }}, 300);</script>"
ANSWER = "<p>the answer</p><script>setTimeout(function () { fetch('/there'); }, 300);</script>"


def checked(path):
    """Asked for, it posts to itself; that answer is the page"""
    def route(request):
        headers, body = html(ANSWER if request.method == "POST" else SELF_POST.format(path))
        return 200, headers, body
    return route


def unloaded(display, browser, routes, keys=()):
    """Opens /, presses `keys`, waits for the page to say it is there, goes to a new tab: whether the page went"""
    import xkeys
    server = Server()
    server.routes.update(routes)
    server.routes["/there"] = [("Content-Type", "text/plain")], "ok"
    server.routes["/ready"] = [("Content-Type", "text/plain")], "ok"
    state = {"pressed": not keys, "left": 0}

    def finished():
        if not state["pressed"] and server.seen("/ready"):
            state["pressed"] = True
            screen = xkeys.X(display.name)
            screen.focus_browser()
            time.sleep(0.3)
            for combo in keys:
                screen.combo(combo)
                time.sleep(0.2)
        if not state["left"] and server.seen("/there"):
            time.sleep(0.5)
            screen = xkeys.X(display.name)
            screen.focus_browser()
            screen.combo("ctrl+t")
            state["left"] = time.time()
        return state["left"] and time.time() > state["left"] + IDLE_S + 4

    log = browse(browser, display, f"http://127.0.0.1:{server.port}/", finished, 25, {"ZEPRA_TAB_UNLOAD_S": str(IDLE_S)})
    if not state["left"]:
        print(log[-3000:])
        return "the page did not come"
    return f"[Tab] Unloaded tab 1: http://127.0.0.1:{server.port}/" in log


def main():
    if not shutil.which("Xvfb"):
        print("Xvfb is not installed: skipped")
        return 77
    try:
        ctypes.CDLL("libXtst.so.6")
    except OSError:
        print("libXtst is not installed: skipped")
        return 77
    ready = "<script>onload = function () { setTimeout(function () { fetch('/ready'); }, 500); };</script>"
    cases = [
        ("a plain page goes", True, {"/": html(ANSWER)}, ()),
        ("the page behind a check of the browser goes", True, {"/": checked("/")}, ()),
        ("it goes when the check changed the address shown", True,
         {"/": lambda r: (200, *html(ANSWER if r.method == "POST" else
                                     "<script>history.replaceState(null, '', '/?token=1');</script>" + SELF_POST.format("/")))}, ()),
        ("the answer to a form the user sent stays", False,
         {"/": html(ready + "<form method=post action=/answer><input name=q></form>"), "/answer": html(ANSWER)}, ("Tab", "a", "Return")),
        ("it stays when a download starts with it", False,
         {"/": html(ready + """<form method=post action=/answer onsubmit="location.href = '/receipt.zip'"><input name=q></form>"""),
          "/answer": html(ANSWER), "/receipt.zip": ([("Content-Type", "application/zip")], "PK")}, ("Tab", "a", "Return")),
        ("a bank's page that sends itself on after a press on Pay stays", False,
         {"/": html(ready + "<a href=/bank>Pay</a>"), "/bank": checked("/bank")}, ("Tab", "Return")),
        ("a form that goes on to another address stays", False,
         {"/": html(SELF_POST.format("/next")), "/next": html(ANSWER)}, ()),
        ("a form that a frame sends to the page's address stays", False,
         {"/": lambda r: (200, *html(ANSWER if r.method == "POST" else "<iframe src=/inner></iframe>")),
          "/inner": html(SELF_POST.format("/").replace("<form ", "<form target=_top "))}, ()),
    ]
    with Display() as display:
        for name, want, routes, keys in cases:
            checks.equal(name, unloaded(display, sys.argv[1], routes, keys), want)
    return 1 if checks.failed else 0


if __name__ == "__main__":
    sys.exit(main())
