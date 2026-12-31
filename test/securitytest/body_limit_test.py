#!/usr/bin/env python3
# Copyright (c) 2026 KetiveeAI. All rights reserved.
# Licensed under KPL-2.0. See LICENSE file for details.
"""body_limit_test.py BROWSER: a page gets no response larger than the limit,
and a file that large is downloaded all the same (exit 77: no Xvfb, skipped).

The server counts what it could send: the browser closes the connection of a
response that it does not want the rest of.
"""

import gzip
import http.server
import io
import json
import platform
import shutil
import sys
import threading
import time

sys.path.insert(0, __file__.rsplit("/", 1)[0])
from harness import Checks, Display, browse, html

BROWSER = sys.argv[1]
MB = 1 << 20
LIMIT = 256 * MB
ENOUGH = 700 * MB      # what the server sends of a body without end
FILE = 300 * MB
BLOCK = b"\0" * MB


def bomb():
    out = io.BytesIO()
    with gzip.GzipFile(fileobj=out, mode="wb", compresslevel=9) as packed:
        for _ in range(ENOUGH // MB):
            packed.write(BLOCK)
    return out.getvalue()


class Server:
    def __init__(self):
        self.sent, self.ranges, self.posted, self.closed = {}, [], [], []
        self.pages, self.bomb = {}, bomb()
        outer = self

        class Handler(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def head(self, status=200, **headers):
                self.send_response(status)
                for name, value in headers.items():
                    self.send_header(name.replace("_", "-"), str(value))
                self.end_headers()

            def stream(self, size):
                outer.sent[self.path] = 0
                try:
                    while outer.sent[self.path] < size:
                        self.wfile.write(BLOCK)
                        outer.sent[self.path] += MB
                except OSError:
                    self.close_connection = True

            def do_POST(self):
                outer.left = time.time()   # (by what the page after it says)
                outer.posted.append(json.loads(self.rfile.read(int(self.headers["Content-Length"]))))
                self.head(Content_Length=0)

            def do_GET(self):
                if self.path in outer.pages:
                    body = html(outer.pages[self.path])[1].encode()
                    self.head(Content_Type="text/html", Content_Length=len(body))
                    self.wfile.write(body)
                elif self.path.startswith("/endless"):
                    self.close_connection = True
                    self.head(Content_Type="text/html" if "page" in self.path else "text/plain", Connection="close")
                    self.stream(ENOUGH)
                elif self.path == "/silent":
                    self.head(Content_Type="text/plain", Content_Length=100)
                    self.wfile.write(b"a few")
                    self.connection.settimeout(20)
                    try:
                        self.connection.recv(1)
                    except TimeoutError:
                        return
                    except OSError:
                        pass   # (a reset closes it as well)
                    outer.closed.append(time.time())
                    self.close_connection = True
                elif self.path == "/announced":
                    self.head(Content_Type="text/plain", Content_Length=5000 * MB)
                    self.stream(ENOUGH)
                    self.close_connection = True
                elif self.path == "/bomb":
                    self.head(Content_Type="text/plain", Content_Encoding="gzip", Content_Length=len(outer.bomb))
                    self.wfile.write(outer.bomb)
                elif self.path == "/ordinary":
                    self.head(Content_Type="text/plain", Content_Length=40 * MB)
                    self.stream(40 * MB)
                elif self.path == "/file":
                    asked = self.headers.get("Range")
                    named = dict(Content_Type="application/octet-stream", Content_Disposition='attachment; filename="big.dat"')
                    if not asked:
                        self.head(Content_Length=FILE, **named)
                        self.stream(FILE)
                        self.close_connection = True
                        return
                    first, last = (int(n) for n in asked.split("=")[1].split("-"))
                    last = min(last, FILE - 1)
                    self.head(206, Content_Length=last - first + 1, Content_Range=f"bytes {first}-{last}/{FILE}", **named)
                    self.wfile.write(b"\0" * (last - first + 1))
                    outer.ranges.append((first, last))
                else:
                    self.head(404, Content_Length=0)

            def log_message(self, *args):
                pass

        self.httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.httpd.daemon_threads = True
        self.site = f"http://127.0.0.1:{self.httpd.server_address[1]}"
        threading.Thread(target=self.httpd.serve_forever, daemon=True).start()


def requests(display, checks):
    server = Server()
    server.pages["/"] = """<script>
        var got = {};
        function text(url) { return fetch(url).then(function (r) { return r.text(); }).then(function (t) { return t.length; },
                                                                                            function (e) { return e.name; }); }
        function xhr(url) { return new Promise(function (done) {
            var x = new XMLHttpRequest();
            x.onload = function () { done(x.responseText.length); };
            x.onerror = function () { done('error ' + x.status); };
            x.open('GET', url); x.send(); }); }
        (async function () {
            got.endless = await text('/endless');
            got.xhr = await xhr('/endless-xhr');
            got.announced = await text('/announced');
            got.bomb = await text('/bomb');
            got.ordinary = await text('/ordinary');
            fetch('/end', {method: 'POST', body: JSON.stringify(got)});
        })();
    </script>"""
    log = browse(BROWSER, display, server.site + "/", lambda: server.posted, timeout=80)
    checks.equal("what the page gets", server.posted[0] if server.posted else log[-2000:],
                 {"endless": "TypeError", "xhr": "error 0", "announced": "TypeError", "bomb": "TypeError", "ordinary": 40 * MB})
    # (the system's buffers hold some more than the browser read)
    for path in ("/endless", "/endless-xhr"):
        checks.equal(f"{path} is cut off at the limit", LIMIT <= server.sent.get(path, 0) < LIMIT + 64 * MB, True)
    checks.equal("what is announced as too large is not read", server.sent.get("/announced", ENOUGH) < 64 * MB, True)


def navigation(display, checks):
    server = Server()
    log = browse(BROWSER, display, server.site + "/endless-page",
                 lambda: server.sent.get("/endless-page", 0) >= ENOUGH, timeout=15)
    checks.equal("a page without end is cut off", LIMIT <= server.sent.get("/endless-page", 0) < LIMIT + 64 * MB, True)
    checks.equal("... with its error", "larger than 256 MB" in log, True)


def download(display, checks):
    server = Server()
    done = lambda: sum(last - first + 1 for first, last in server.ranges) >= FILE
    browse(BROWSER, display, server.site + "/file", done, timeout=40)
    checks.equal("a large file is downloaded in ranges", done(), True)
    checks.equal("... and not read twice", server.sent.get("/file", 0) < 64 * MB, True)


def isolated(display, checks):
    """A page in a process of its own: the browser stops what that page does not want any more"""
    if not sys.platform.startswith("linux") or platform.machine() != "x86_64":
        return
    server = Server()
    server.pages["/"] = """<script>
        fetch('/silent').then(function (r) { return r.text(); }).catch(function () {});
        setTimeout(function () { location = location.href.replace('127.0.0.1', 'localhost') + 'next'; }, 1500);
    </script>"""
    server.pages["/next"] = "<script>fetch('/end', {method: 'POST', body: '{}'});</script>"
    log = browse(BROWSER, display, server.site + "/", lambda: server.closed and server.posted, timeout=12,
                 env={"ZEPRA_SITE_ISOLATION": "1"})
    checks.equal("the next page is shown", len(server.posted) or log[-2000:], 1)
    checks.equal("... and the request of the page before is closed, though the server says nothing",
                 bool(server.closed) and abs(server.closed[0] - server.left) < 3, True)
    server = Server()
    server.pages["/"] = """<script>
        fetch('/endless').then(function (r) { return r.text(); }).then(function () { return 'all'; }, function (e) { return e.name; })
            .then(function (got) { fetch('/end', {method: 'POST', body: JSON.stringify(got)}); });
    </script>"""
    browse(BROWSER, display, server.site + "/", lambda: server.posted, timeout=40, env={"ZEPRA_SITE_ISOLATION": "1"})
    checks.equal("a page process gets no endless response", server.posted, ["TypeError"])
    checks.equal("... which is cut off", 0 < server.sent.get("/endless", 0) < LIMIT + 64 * MB, True)


def main():
    if not shutil.which("Xvfb"):
        print("Xvfb is not installed: skipped")
        return 77
    checks = Checks()
    with Display() as display:
        for walk in (requests, navigation, download, isolated):
            if len(sys.argv) < 3 or walk.__name__ in sys.argv[2:]:
                walk(display, checks)
    return 1 if checks.failed else 0


if __name__ == "__main__":
    sys.exit(main())
