#!/usr/bin/env python3
# Copyright (c) 2026 KetiveeAI. All rights reserved.
# Licensed under KPL-2.0. See LICENSE file for details.
"""viewers_test.py BROWSER: what a PDF or an image says, and its address, is
text in the browser's viewer pages (exit 77: no Xvfb, skipped).

Markup that was parsed asks the server for /ran, or for /1.
"""

import json
import shutil
import sys
import time

sys.path.insert(0, __file__.rsplit("/", 1)[0])
from harness import Checks, Display, Server, browse, html, png

BROWSER = sys.argv[1]
OK = ([("Content-Type", "text/plain")], "ok")
MARKUP = "</pre><script>fetch('/ran?{0}-script')</script><img src='/ran?{0}-image'> R&D &lt; \"quoted\""


def pdf(text, title=""):
    """One page that says `text`; `title` stands where the browser looks for the name of a document"""
    text = text.replace("\\", "\\\\").replace("(", "\\(").replace(")", "\\)")
    stream = f"BT /F1 24 Tf 72 720 Td ({text}) Tj ET"
    out, offsets = f"%PDF-1.4\n%<title>{title}</title>\n" if title else "%PDF-1.4\n", []
    for number, body in enumerate((
            "<< /Type /Catalog /Pages 2 0 R >>",
            "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << /Font << /F1 5 0 R >> >> /Contents 4 0 R >>",
            f"<< /Length {len(stream)} >>\nstream\n{stream}\nendstream",
            "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>"), 1):
        offsets.append(len(out))
        out += f"{number} 0 obj\n{body}\nendobj\n"
    xref = len(out)
    out += "xref\n0 6\n0000000000 65535 f \n" + "".join(f"{offset:010} 00000 n \n" for offset in offsets)
    return [("Content-Type", "application/pdf")], out + f"trailer\n<< /Size 6 /Root 1 0 R >>\nstartxref\n{xref}\n%%EOF\n"


def ran(server):
    return sorted([r.query for r in server.seen("/ran")], key=str) + ["address"] * len(server.seen("/1"))


def in_tab(display, checks, what, path, answer, shown):
    """A page sends its tab to the file; the viewer has 4 s to run what it should not"""
    server = Server()
    server.routes.update({"/ran": OK, "/1": OK, path: answer,
                          "/start": html(f"<script>location.href = {json.dumps(path)};</script>")})
    came = []

    def finished():
        if not came and server.seen(path):
            came.append(time.time())
        return came and time.time() > came[0] + 4
    log = browse(BROWSER, display, f"http://127.0.0.1:{server.port}/start", finished)
    checks.equal(f"{what} in a tab: the viewer has it", [bool(came), shown in log], [True, True])
    checks.equal(f"{what} in a tab: nothing in it ran", ran(server), [])


def in_frame(display, checks):
    """The page around, of the same origin, reads what the viewer shows"""
    server = Server()
    text = MARKUP.format("text")
    # (its name has to be escaped, but once)
    server.routes.update({"/ran": OK, "/end": OK, "/R&D's.pdf": pdf(text), "/page": html("""
        <iframe id=f></iframe><script>
        var f = document.getElementById('f');
        f.onload = function () {
            var d = f.contentDocument, pre = d.querySelector('pre');
            if (!d.querySelector('h1')) return;
            var got = {title: d.title, heading: d.querySelector('h1').textContent, text: pre && pre.textContent,
                       made: d.querySelectorAll('script, img').length};
            setTimeout(function () { fetch('/end', {method: 'POST', body: JSON.stringify(got)}); }, 1500);
        };
        f.src = "/R&D's.pdf";
        </script>""")})
    log = browse(BROWSER, display, f"http://127.0.0.1:{server.port}/page", lambda: server.seen("/end"))
    posted = server.seen("/end")
    if not posted:
        print(f"no /end; the end of the browser's log:\n{log[-3000:]}")
    checks.equal("a PDF in a frame: its name and text are shown as they are", json.loads(posted[0].body) if posted else None,
                 {"title": "R&D's.pdf", "heading": "R&D's.pdf", "text": text, "made": 0})
    checks.equal("a PDF in a frame: nothing in it ran", ran(server), [])


def main():
    if not shutil.which("Xvfb"):
        print("Xvfb is not installed: skipped")
        return 77
    checks = Checks()
    with Display() as display:
        in_frame(display, checks)
        in_tab(display, checks, "a PDF's text", "/text.pdf", pdf(MARKUP.format("text")), "PDF Document intercepted")
        in_tab(display, checks, "a PDF's title", "/title.pdf", pdf("text", "</Title>" + MARKUP.format("title")),
               "PDF Document intercepted")
        kind, picture = [("Content-Type", "image/png")], png(20, 10)
        in_tab(display, checks, "an image's title", "/title.png",
               (kind, picture + b"<title></Title>" + MARKUP.format("title").encode() + b"</title>"), "Async load complete")
        in_tab(display, checks, "an image's address", "/a'onerror='fetch(1)'id='.png", (kind, picture), "Async load complete")
    return 1 if checks.failed else 0


if __name__ == "__main__":
    sys.exit(main())
