# Copyright (c) 2026 KetiveeAI. All rights reserved.
# Licensed under KPL-2.0. See LICENSE file for details.
"""Runs pages in the real browser against local servers and records every request.

A test walks the browser through pages of its own; the pages report with
plain requests, and the test checks what the servers saw. 127.0.0.1 and
localhost are different sites, so one server is enough for cross-site tests.
"""

import http.server
import os
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse
import zlib


class Request:
    def __init__(self, method, host, path, headers, body):
        self.method, self.host, self.headers, self.body = method, host, headers, body
        parts = urllib.parse.urlsplit(path)
        self.path, self.query = parts.path, dict(urllib.parse.parse_qsl(parts.query, keep_blank_values=True))

    def cookies(self):
        """The names the Cookie header carries"""
        header = self.headers.get("Cookie", "")
        return sorted(c.split("=", 1)[0].strip() for c in header.split(";") if c.strip())


class Server:
    """routes: path -> (headers, body) or a function (Request) -> (status, headers, body)"""

    def __init__(self, tls=None):
        self.routes, self.requests, self.lock = {}, [], threading.Lock()
        outer = self

        class Handler(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def answer(self):
                length = int(self.headers.get("Content-Length") or 0)
                request = Request(self.command, self.headers.get("Host", ""), self.path, self.headers,
                                  self.rfile.read(length) if length else b"")
                with outer.lock:
                    outer.requests.append(request)
                route = outer.routes.get(request.path)
                if route is None:
                    status, headers, body = 404, [], "not found"
                elif callable(route):
                    status, headers, body = route(request)
                else:
                    status, (headers, body) = 200, route
                data = body.encode() if isinstance(body, str) else body
                self.send_response(status)
                for name, value in headers:
                    self.send_header(name, value)
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                if self.command != "HEAD":
                    self.wfile.write(data)

            do_GET = do_POST = do_PUT = do_DELETE = do_OPTIONS = do_HEAD = do_PATCH = answer

            def log_message(self, *args):
                pass

        self.httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.httpd.daemon_threads = True
        if tls:
            self.httpd.socket = tls.wrap_socket(self.httpd.socket, server_side=True)
        self.port = self.httpd.server_address[1]
        threading.Thread(target=self.httpd.serve_forever, daemon=True).start()

    def seen(self, path):
        with self.lock:
            return [r for r in self.requests if r.path == path]


def html(body):
    return [("Content-Type", "text/html")], "<!DOCTYPE html><html><head><title>t</title></head><body>" + body + "</body></html>"


def png(width, height):
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress((b"\0" + b"\x20\x80\x20" * width) * height)) + chunk(b"IEND", b""))


def wav():
    samples = b"\x80" * 800
    return (b"RIFF" + struct.pack("<I", 36 + len(samples)) + b"WAVEfmt " + struct.pack("<IHHIIHH", 16, 1, 1, 8000, 8000, 1, 8) +
            b"data" + struct.pack("<I", len(samples)) + samples)


# Notes what every element and request ends with; `finish` posts it once all have, or after 12 s
HELPERS = """
    var got = {}, waiting = 0;
    function settled(name, value) { if (!(name in got)) { got[name] = value; waiting--; } }
    function element(tag, name, attributes) {
        var e = document.createElement(tag);
        waiting++;
        e.onload = function () { settled(name, tag === 'img' ? 'load ' + e.naturalWidth : 'load'); };
        e.onerror = function () { settled(name, 'error'); };
        for (var key in attributes) e[key] = attributes[key];
        (tag === 'img' ? document.body : document.head).appendChild(e);
        return e;
    }
    function sound(name, url) {
        var a = new Audio();
        waiting++;
        a.onloadedmetadata = function () { settled(name, 'load'); };
        a.onerror = function () { settled(name, 'error'); };
        a.src = url;
        a.load();
    }
    function asked(name, promise) {
        waiting++;
        promise.then(function (value) { settled(name, value); }, function (e) { settled(name, 'refused ' + e.name); });
    }
    function xhr(name, url) {
        var x = new XMLHttpRequest();
        waiting++;
        x.onload = function () { settled(name, x.responseText); };
        x.onerror = function () { settled(name, 'error ' + x.status + x.responseText); };
        try { x.open('GET', url); x.send(); } catch (e) { settled(name, 'refused ' + e.name); }
    }
    function text(response) { return response.text(); }
    function finish(url, last) {
        var left = 120, timer = setInterval(function () {
            if (waiting > 0 && --left > 0) return;
            clearInterval(timer);
            last();
            got.unsettled = waiting;
            fetch(url, {method: 'POST', mode: 'no-cors', body: JSON.stringify(got)});
        }, 100);
    }
"""


class Display:
    def __enter__(self):
        for n in range(140, 200):
            if os.path.exists(f"/tmp/.X{n}-lock") or os.path.exists(f"/tmp/.X11-unix/X{n}"):
                continue
            # -noreset: else it starts anew, and refuses who connects then, each time its last window closes
            self.proc = subprocess.Popen(["Xvfb", f":{n}", "-noreset", "-screen", "0", "1280x800x24", "-nolisten", "tcp"],
                                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            for _ in range(50):
                if os.path.exists(f"/tmp/.X11-unix/X{n}"):
                    time.sleep(0.5)
                    self.name = f":{n}"
                    return self
                if self.proc.poll() is not None:
                    break
                time.sleep(0.1)
            self.proc.kill()
        sys.exit("could not start Xvfb")

    def __exit__(self, *exc):
        self.proc.terminate()
        self.proc.wait()


def browse(browser, display, url, finished, timeout=45, env=None, inside=()):
    """Opens `url` in a fresh profile until finished() or the timeout; returns the browser's log.
    `inside`: a command that becomes (exec) the one after it"""
    profile = tempfile.mkdtemp(prefix="zepra-security-")
    try:
        full = dict(os.environ, DISPLAY=display.name, HOME=profile, XDG_CONFIG_HOME=profile + "/config",
                    XDG_DATA_HOME=profile + "/data", XDG_CACHE_HOME=profile + "/cache", **(env or {}))
        for name in ("config", "data", "cache"):
            os.mkdir(f"{profile}/{name}")
        with open(profile + "/browser.log", "w+b") as log:
            proc = subprocess.Popen([*inside, browser, url], env=full, stdout=log, stderr=subprocess.STDOUT)
            deadline = time.time() + timeout
            while time.time() < deadline and proc.poll() is None and not finished():
                time.sleep(0.1)
            if proc.poll() is None:
                proc.send_signal(signal.SIGTERM)
                try:
                    proc.wait(10)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
            log.seek(0)
            return log.read().decode(errors="replace")
    finally:
        shutil.rmtree(profile, ignore_errors=True)


class Checks:
    def __init__(self):
        self.failed = 0

    def equal(self, what, got, want):
        ok = got == want
        self.failed += not ok
        print(f"{'ok  ' if ok else 'FAIL'} {what}" + ("" if ok else f": got {got!r}, want {want!r}"))
