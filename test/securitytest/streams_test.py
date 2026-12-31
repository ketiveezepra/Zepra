#!/usr/bin/env python3
# Copyright (c) 2026 KetiveeAI. All rights reserved.
# Licensed under KPL-2.0. See LICENSE file for details.
"""streams_test.py BROWSER: WebSocket and EventSource of real pages (exit 77:
no Xvfb, skipped).

Whose the connections are (Origin, cookies that script does not see), where
they may go (mixed content, CORS, redirects), that a page has only its own,
and that they end with it. 127.0.0.1 is the page's site, localhost another.
"""

import base64
import hashlib
import json
import os
import shutil
import socket
import sys
import threading
import time

sys.path.insert(0, __file__.rsplit("/", 1)[0])
from harness import HELPERS, Checks, Display, browse, html, own_names

BROWSER = sys.argv[1]
TEXT, CLOSE = 1, 8
STREAM = ("Content-Type", "text/event-stream")


class Connection:
    """One request, and what follows on its connection"""

    def __init__(self, sock):
        self.sock, self.file = sock, sock.makefile("rb")
        line = self.file.readline().decode("latin-1").split()
        self.method, target = (line[0], line[1]) if len(line) > 1 else ("", "")
        self.path, _, self.query = target.partition("?")
        self.headers = {}
        while (header := self.file.readline().decode("latin-1").strip()):
            name, _, value = header.partition(":")
            self.headers[name.lower()] = value.strip()
        self.body = self.file.read(int(self.headers.get("content-length", 0)))
        self.cookies = sorted(c.strip() for c in self.headers.get("cookie", "").split(";") if c.strip())
        self.origin = self.headers.get("origin", "-")

    def answer(self, status, headers, body=None):
        """Without a body the connection stays, for what comes later"""
        data = body.encode() if isinstance(body, str) else body
        lines = [f"HTTP/1.1 {status} X", "Connection: close"] + [f"{n}: {v}" for n, v in headers]
        if data is not None:
            lines.append(f"Content-Length: {len(data)}")
        self.sock.sendall("\r\n".join(lines).encode() + b"\r\n\r\n" + (data or b""))

    def accept(self, *headers):
        key = self.headers["sec-websocket-key"] + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
        lines = ["HTTP/1.1 101 Switching Protocols", "Upgrade: websocket", "Connection: Upgrade",
                 "Sec-WebSocket-Accept: " + base64.b64encode(hashlib.sha1(key.encode()).digest()).decode(), *headers]
        self.sock.sendall("\r\n".join(lines).encode() + b"\r\n\r\n")

    def send(self, data, opcode=TEXT):
        data = data.encode() if isinstance(data, str) else data
        size = len(data)
        head = bytes([0x80 | opcode]) + (bytes([size]) if size < 126 else b"\x7e" + size.to_bytes(2, "big") if size < 65536
                                         else b"\x7f" + size.to_bytes(8, "big"))
        self.sock.sendall(head + data)

    def send_close(self, code, reason=""):
        self.send(code.to_bytes(2, "big") + reason.encode(), CLOSE)

    def receive(self):
        """(opcode, bytes) of the next message; (None, b"") when the connection is over"""
        start = self.file.read(2)
        if len(start) < 2:
            return None, b""
        size = start[1] & 127
        if size > 125:
            size = int.from_bytes(self.file.read(2 if size == 126 else 8), "big")
        mask, data = self.file.read(4), self.file.read(size)
        key = (mask * (size // 4 + 1))[:size]
        return start[0] & 15, (int.from_bytes(data, "big") ^ int.from_bytes(key, "big")).to_bytes(size, "big")

    def last_word(self):
        """How the browser ends a WebSocket: the close code, "none" or "cut" """
        while True:
            try:
                opcode, data = self.receive()
            except OSError:
                return "cut"
            if opcode is None:
                return "cut"
            if opcode == CLOSE:
                return str(int.from_bytes(data[:2], "big")) + " " + data[2:].decode() if data else "none"

    def hung_up(self, timeout=15):
        """Whether the browser ends the connection within the time"""
        self.sock.settimeout(timeout)
        try:
            return self.sock.recv(1) == b""
        except TimeoutError:
            return False
        except OSError:
            return True


class StreamServer:
    """routes: path -> function (Connection). Every request is noted."""

    def __init__(self, tls=None):
        self.routes, self.requests, self.notes, self.lock = {}, [], {}, threading.Lock()
        self.tls = tls
        self.listener = socket.create_server(("127.0.0.1", 0), backlog=64)
        self.port = self.listener.getsockname()[1]
        threading.Thread(target=self.serve, daemon=True).start()

    def serve(self):
        while True:
            sock, _ = self.listener.accept()
            threading.Thread(target=self.handle, args=(sock,), daemon=True).start()

    def handle(self, sock):
        try:
            if self.tls:
                sock = self.tls.wrap_socket(sock, server_side=True)
            with sock:
                connection = Connection(sock)
                with self.lock:
                    self.requests.append(connection)
                route = self.routes.get(connection.path)
                if route:
                    route(connection)
                else:
                    connection.answer(404, [], "not found")
                sock.shutdown(socket.SHUT_RDWR)   # (closing alone leaves it to the file on it)
        except OSError:
            pass   # the browser hung up, as it may at any time: the checks go by what was seen until then

    def seen(self, path):
        with self.lock:
            return [r for r in self.requests if r.path == path]

    def note(self, name, value):
        with self.lock:
            self.notes.setdefault(name, []).append(value)

    def page(self, path, body, *headers):
        kind, text = html(body)
        self.routes[path] = lambda c: c.answer(200, kind + list(headers), text)


def walk(display, server, url, end="/end", inside=()):
    server.routes[end] = lambda c: c.answer(200, [], "ok")
    log = browse(BROWSER, display, url, lambda: server.seen(end), inside=inside)
    if not server.seen(end):
        print(f"no {end}; the end of the browser's log:\n{log[-3000:]}")
        return {}, log
    return json.loads(server.seen(end)[0].body), log


# What a WebSocket or an EventSource goes through, by name; `then` says when it is enough
WATCH = HELPERS + """
    function socket(name, url, protocols, use) {
        var ws = protocols ? new WebSocket(url, protocols) : new WebSocket(url), log = [];
        waiting++;
        ws.onopen = function () { log.push('open ' + ws.protocol); if (use) use(ws, log); };
        ws.onmessage = function (e) { log.push(e.data); };
        ws.onerror = function () { log.push('error'); };
        ws.onclose = function (e) { log.push('close ' + e.code + ' ' + e.reason + ' ' + e.wasClean); settled(name, log); };
        return ws;
    }
    function stream(name, url, options, enough) {
        var es = new EventSource(url, options), log = [];
        waiting++;
        function add(what) {
            log.push(what);
            if (es.readyState === 2 || log.length >= enough) { es.close(); settled(name, log); }
        }
        es.onopen = function () { add('open'); };
        es.onmessage = function (e) { add(e.data + ' ' + e.origin + ' ' + e.lastEventId); };
        es.onerror = function () { add('error ' + es.readyState); };
        return es;
    }
"""


def common(server):
    routes = server.routes

    def who(c):   # says who asked, then closes
        c.accept("Set-Cookie: handshake=1; HttpOnly; Path=/", "Sec-WebSocket-Protocol: two")
        c.send(json.dumps([c.origin, c.cookies, c.headers.get("sec-websocket-protocol")]))
        c.send_close(4002, "enough")
        c.last_word()
    routes["/who"] = who

    def plain(c):
        c.accept()
        c.send(json.dumps([c.origin, c.cookies]))
        c.send_close(1000)
        c.last_word()
    routes["/plain"] = plain

    def echo(c):
        c.accept()
        while True:
            opcode, data = c.receive()
            if opcode is None:
                return
            c.send(data, opcode)
            if opcode == CLOSE:
                server.note("echo closed", data[2:].decode() if len(data) > 2 else "")
                return
    routes["/echo"] = echo

    def drop(c):
        c.accept()
        c.send("cut")
    routes["/drop"] = drop

    def stays(c):   # until the page goes; the note says how it went
        c.accept()
        c.send("hello")
        server.note("stays", c.last_word())
    routes["/stays"] = stays

    def stream_stays(c):
        c.answer(200, [STREAM])
        c.sock.sendall(b"data: hello\n\n")
        server.note("stream stays", c.hung_up())
    routes["/stream-stays"] = stream_stays

    def events(*headers, body="retry: 20\nid: 7\ndata: one\n\n", status=200, kind=STREAM):
        return lambda c: c.answer(status, [kind, *headers], body)
    return events


def one_page(display, checks):
    server = StreamServer()
    site, other = f"http://127.0.0.1:{server.port}", f"http://localhost:{server.port}"
    ws, ws_other = site.replace("http", "ws"), other.replace("http", "ws")
    events = common(server)
    routes = server.routes
    allow = ("Access-Control-Allow-Origin", site)
    credentials = ("Access-Control-Allow-Credentials", "true")

    routes["/events"] = events(("Set-Cookie", "stream=1; HttpOnly; Path=/"))
    routes["/no-cors"] = events()
    routes["/cors"] = events(allow)
    routes["/cors-credentials"] = events(allow, credentials)
    routes["/any"] = events(("Access-Control-Allow-Origin", "*"))
    routes["/text"] = events(kind=("Content-Type", "text/plain"))
    routes["/gone"] = events(status=404)
    routes["/to-cors"] = lambda c: c.answer(302, [("Location", other + "/cors")], "")
    routes["/to-no-cors"] = lambda c: c.answer(302, [("Location", other + "/no-cors")], "")
    routes["/to-file"] = lambda c: c.answer(302, [("Location", "file:///etc/hostname")], "")
    routes["/cookies"] = lambda c: c.answer(200, [], json.dumps(c.cookies))
    routes["/worker.js"] = lambda c: c.answer(200, [("Content-Type", "text/javascript")], f"""
        var ws = new WebSocket('{ws}/plain'), got = [];
        ws.onmessage = function (e) {{ got.push(e.data); }};
        ws.onclose = function (e) {{ postMessage(got.concat(e.code)); }};""")
    # Another site's frame has a socket too, and tries what it can reach
    server.page("/frame", f"""<script>
        var ws = new WebSocket('{ws_other}/plain'), got = [], names = [];
        ws.onmessage = function (e) {{ got.push(e.data); }};
        ws.onclose = function () {{
            Object.getOwnPropertyNames(window).forEach(function (n) {{ if (/zepra.*(socket|stream|event)/i.test(n)) names.push(n); }});
            names.forEach(function (n) {{
                for (var id = 0; id < 30; id++) {{
                    try {{ window[n](id, 'forged', false, true); }} catch (e) {{}}
                    try {{ window[n](id, 1000, 'forged'); }} catch (e) {{}}
                }}
            }});
            parent.postMessage(got, '*');
        }};</script>""", )
    server.page("/leaves", f"""<script>
        var ws = new WebSocket('{ws}/stays'), es = new EventSource('{site}/stream-stays'), here = 0;
        ws.onmessage = es.onmessage = function () {{ if (++here === 2) parent.leaves(); }};</script>""")

    server.page("/start", f"""<iframe id="leaves" src="/leaves"></iframe><iframe id="goes" src="/leaves"></iframe>
        <script>{WATCH}
        var ws = '{ws}', gone = 0;
        waiting += 4;   // left, box, frame and worker
        function leaves() {{
            if (++gone < 2) return;
            document.getElementById('leaves').remove();
            document.getElementById('goes').src = 'about:blank';
            settled('left', true);
        }}
        var kept = socket('kept', ws + '/echo', null, function (s) {{
            // The frame of another site comes while this one is open
            var f = document.createElement('iframe'), box = document.createElement('iframe');
            f.src = '{other}/frame';
            document.body.appendChild(f);
            box.sandbox = 'allow-scripts';
            box.srcdoc = "<script>var ws = new WebSocket('" + ws + "/plain'); ws.onmessage = function (e) {{ parent.postMessage('box ' + e.data, '*'); }};<" + "/script>";
            document.body.appendChild(box);
        }});
        window.onmessage = function (e) {{
            if (typeof e.data === 'string') return settled('box', e.data);
            settled('frame', e.data);
            kept.addEventListener('message', function () {{ kept.close(3001, 'by the page'); }});
            setTimeout(function () {{ kept.send('still mine'); }}, 300);
        }};
        socket('who', ws + '/who', ['one', 'two']);
        socket('other', '{ws_other}/plain');
        socket('dropped', ws + '/drop');
        socket('none', ws + '/missing');
        var big = new Array(5 * 1024 * 1024 + 1).join('x'), counts = [];
        var large = new WebSocket(ws + '/echo');
        waiting++;
        large.onopen = function () {{ large.send(big); counts.push(large.bufferedAmount); }};
        large.onmessage = function (e) {{ counts.push(e.data === big, large.bufferedAmount); large.close(); }};
        large.onclose = function (e) {{ settled('large', counts.concat(e.code, e.wasClean)); }};
        new Worker('/worker.js').onmessage = function (e) {{ settled('worker', e.data); }};

        stream('events', '/events', undefined, 6);
        stream('no-cors', '{other}/no-cors', undefined, 2);
        stream('cors', '{other}/cors', undefined, 2);
        stream('any with credentials', '{other}/any', {{withCredentials: true}}, 2);
        stream('credentials', '{other}/cors-credentials', {{withCredentials: true}}, 2);
        stream('text', '/text', undefined, 9);
        stream('gone', '/gone', undefined, 9);
        stream('to-cors', '/to-cors', undefined, 2);
        stream('to-no-cors', '/to-no-cors', undefined, 2);
        stream('to-file', '/to-file', undefined, 2);
        finish('/cookies-next', function () {{ got.document = document.cookie.split('; ').sort(); }});
        var send = window.fetch;
        window.fetch = function (url, options) {{
            return send('/cookies').then(function (r) {{ return r.json(); }}).then(function (jar) {{
                got.jar = jar;
                options.body = JSON.stringify(got);
                return send('/end', options);
            }});
        }};
        </script>""", ("Set-Cookie", "secret=1; HttpOnly; Path=/"), ("Set-Cookie", "open=1; Path=/"))
    got, _ = walk(display, server, site + "/start")

    mine = ["open=1", "secret=1"]
    who = got.get("who") or ["", "[null, [], null]"]
    checks.equal("a socket opens with the protocol the server chose, and ends with its code and reason",
                 [who[0], *who[2:]], ["open two", "close 4002 enough true"])
    first = json.loads(who[1])
    checks.equal("its Origin and protocols", [first[0], first[2]], [site, "one, two"])
    checks.equal("it carries the site's cookies, HttpOnly ones too", [c for c in mine if c in first[1]], mine)
    checks.equal("script sees no HttpOnly cookie, a handshake's neither", got.get("document"), ["open=1"])
    checks.equal("but the jar has what the answers set", got.get("jar"), ["handshake=1", "open=1", "secret=1", "stream=1"])
    strangers = got.get("other") or ["", "[null, null]"]
    checks.equal("another site's socket: this Origin, no cookies of its own pages", json.loads(strangers[1]), [site, []])
    checks.equal("a sandboxed frame's Origin is null", (got.get("box") or "")[:12], 'box ["null",')
    checks.equal("a server that hangs up", got.get("dropped"), ["open ", "cut", "close 1006  false"])
    checks.equal("a server that has no socket there", got.get("none"), ["error", "close 1006  false"])
    checks.equal("a message of 5 MiB there and back, and bufferedAmount", got.get("large"), [5 * 1024 * 1024, True, 0, 1005, True])
    worker = got.get("worker") or ["[null, []]", 0]
    checks.equal("a worker's socket is its page's", [json.loads(worker[0])[0], "secret=1" in json.loads(worker[0])[1], worker[1]],
                 [site, True, 1000])
    checks.equal("another site's frame has a socket of its own", json.loads((got.get("frame") or ["[0]"])[0])[0], other)
    checks.equal("and reaches none of the page's", got.get("kept"), ["open ", "still mine", "close 3001 by the page true"])
    checks.equal("the server hears the page's close", "by the page" in server.notes.get("echo closed", []), True)
    checks.equal("the pages that went told their servers", [got.get("left"), sorted(server.notes.get("stays", [])),
                 server.notes.get("stream stays")], [True, ["1001 ", "1001 "], [True, True]])

    one = f"one {site} 7"
    checks.equal("a stream, and again after it ended", got.get("events"), ["open", one, "error 0"] * 2)
    asked = server.seen("/events")
    checks.equal("the second time with the last id", [r.headers.get("last-event-id") for r in asked[:2]], [None, "7"])
    checks.equal("it is asked for as a stream, past every cache, without an Origin of its own",
                 [asked[0].headers.get("accept"), asked[0].headers.get("cache-control"), asked[0].origin] if asked else [],
                 ["text/event-stream", "no-cache", "-"])
    checks.equal("no stream says which page asked: the page may have forbidden it",
                 {r.headers.get("referer") for p in ("/events", "/cors", "/no-cors") for r in server.seen(p)}, {None})
    checks.equal("with cookies", bool(asked) and "secret=1" in asked[0].cookies, True)
    checks.equal("another origin's stream needs its permission", [got.get("no-cors"), got.get("cors")],
                 [["error 0"] * 2, ["open", f"one {other} 7"]])
    checks.equal("for one with credentials a wildcard is none", [got.get("any with credentials"), got.get("credentials")],
                 [["error 0"] * 2, ["open", f"one {other} 7"]])
    checks.equal("each says whose it is", sorted({r.origin for p in ("/no-cors", "/cors", "/any", "/cors-credentials") for r in server.seen(p)}), [site])
    checks.equal("no preflight", [r.path for r in server.requests if r.method == "OPTIONS"], [])
    checks.equal("what is no stream is closed for good", [got.get("text"), len(server.seen("/text")), got.get("gone"), len(server.seen("/gone"))],
                 [["error 2"], 1, ["error 2"], 1])
    checks.equal("a redirect is followed where the target allows it", [got.get("to-cors"), got.get("to-no-cors")],
                 [["open", f"one {other} 7"], ["error 0"] * 2])
    checks.equal("and never to a file", got.get("to-file"), ["error 0"] * 2)


def secure_page(display, checks):
    """https://a.test; b.test has no TLS"""
    with own_names() as names:
        if not names:
            print("skip a secure page (no openssl, or no user namespaces here)")
            return
        inside, tls = names
        server, plain = StreamServer(tls), StreamServer()
        for each in (server, plain):
            common(each)
        server.routes["/events"] = lambda c: c.answer(200, [STREAM], "data: one\n\n")
        server.routes["/to-plain"] = lambda c: c.answer(302, [("Location", f"http://b.test:{plain.port}/events")], "")
        plain.routes["/events"] = lambda c: c.answer(200, [STREAM, ("Access-Control-Allow-Origin", "*")], "data: secret\n\n")
        secure, insecure = f"a.test:{server.port}", f"b.test:{plain.port}"

        def never_done(c):
            """A TLS record that comes a byte at a time, for as long as the browser listens"""
            raw, begun = socket.socket(fileno=os.dup(c.sock.fileno())), time.time()
            with raw:
                raw.settimeout(1)
                try:
                    raw.sendall(b"\x17\x03\x03\x40\x00")
                    while time.time() - begun < 12:
                        time.sleep(0.1)
                        raw.sendall(b"\0")
                except OSError:
                    pass   # the browser gave the connection up: how soon is what is noted below
            server.note("never done", round(time.time() - begun))

        def stuck_socket(c):
            c.accept()
            c.send("hello")
            never_done(c)
        server.routes["/stuck"] = stuck_socket

        def stuck_stream(c):
            c.answer(200, [STREAM])
            c.sock.sendall(b"data: hello\n\n")
            never_done(c)
        server.routes["/stuck-stream"] = stuck_stream
        server.page("/leaves", f"""<script>var here = 0, ws = new WebSocket('wss://{secure}/stuck'), es = new EventSource('/stuck-stream');
            ws.onmessage = es.onmessage = function () {{ if (++here === 2) setTimeout(function () {{ parent.leaves(); }}, 500); }};</script>""")
        server.page("/start", f"""<iframe id="leaves" src="/leaves"></iframe><script>{WATCH}
            waiting++;
            function leaves() {{
                document.getElementById('leaves').remove();
                setTimeout(function () {{ settled('left', true); }}, 3000);
            }}
            socket('secure', 'wss://{secure}/plain');
            socket('insecure', 'ws://{insecure}/plain');
            socket('here', 'ws://127.0.0.1:{plain.port}/plain');
            stream('secure stream', '/events', undefined, 2);
            stream('insecure stream', 'http://{insecure}/events', undefined, 2);
            stream('redirected stream', '/to-plain', undefined, 2);
            finish('/end', function () {{}});</script>""", ("Set-Cookie", "tls=1; Secure; HttpOnly; Path=/"))
        got, _ = walk(display, server, f"https://{secure}/start", inside=inside)
        opened = got.get("secure") or ["", "[]"]
        checks.equal("a secure page's secure socket, with its Secure cookie", json.loads(opened[1]), [f"https://{secure}", ["tls=1"]])
        checks.equal("its insecure one fails", got.get("insecure"), ["error", "close 1006  false"])
        checks.equal("one to this machine opens", (got.get("here") or [""])[0], "open ")
        checks.equal("a secure stream", got.get("secure stream"), ["open", f"one https://{secure} "])
        checks.equal("a server that never ends a TLS record holds no connection of a page that went",
                     [got.get("left"), [seconds < 5 for seconds in server.notes.get("never done", [])]], [True, [True, True]])
        checks.equal("an insecure one fails, by a redirect too", [got.get("insecure stream"), got.get("redirected stream")],
                     [["error 0"] * 2] * 2)
        checks.equal("and the plain server was asked for nothing else", sorted({r.headers.get("host") for r in plain.requests}),
                     [f"127.0.0.1:{plain.port}"])


def main():
    if not shutil.which("Xvfb"):
        print("Xvfb is not installed: skipped")
        return 77
    checks = Checks()
    with Display() as display:
        for part in (one_page, secure_page):
            part(display, checks)
    return 1 if checks.failed else 0


if __name__ == "__main__":
    sys.exit(main())
