#!/usr/bin/env python3
"""Compare Zepra's rendering with Chrome's, or its window with offscreen painting, case by case.

    tools/render-compat/compare.py [--offscreen] [--bin PATH] [--out DIR] [--only AREA] [--case NAME]

Each cases/*.html page holds up to 16 cases. Both browsers load it; harness.js reports each
marked element's geometry (compared within GEOMETRY_TOLERANCE px) and both frames are
captured (each case's area compared pixel by pixel). Writes report.md and, for every
failing case, NAME.png (Zepra | Chrome | difference). Exits 1 when a case listed as passing
in baseline.txt fails. Needs Xvfb, google-chrome (or --chrome PATH) and Pillow.

--offscreen loads each page in Zepra twice instead, in its window and without one
(ZEPRA_OFFSCREEN), and expects the same geometry and the same frame, to the last pixel.
Exits 1 on any difference. Needs Mesa's EGL, no Chrome.
"""
import argparse, functools, http.server, json, os, re, shutil, signal, subprocess, sys
import tempfile, threading, time
from pathlib import Path
from PIL import Image, ImageChops, ImageFilter

HERE = Path(__file__).resolve().parent
CASES = HERE / "cases"
BASELINE = HERE / "baseline.txt"
CASE_W, CASE_H = 340, 180
SCREEN = "1900x1080"          # Xvfb's, and what the browser believes in without a display
GEOMETRY_TOLERANCE = 1.0      # px
TEXT_TOLERANCE = 3.0          # px, pages whose boxes are sized by glyphs
PIXEL_DELTA = 48              # a channel further off than this is a different pixel
PIXEL_SHARE = 0.012           # of the case's area (antialiased edges stay below it)
TEXT_PIXEL_SHARE = 0.06       # the two browsers rasterise glyphs differently
STRAY_BLUR = 1.5              # px: evens out how each browser antialiases a glyph
STRAY_REACH = 2               # px: glyphs move less than this between the two
STRAY_DELTA = 48              # a channel further off than this is another colour
STRAY_PIXELS = 34             # a missing 5 px bullet leaves 37, the worst good case 31


def start_xvfb():
    """On a display number that Xvfb finds free itself: other runs start servers too."""
    read, write = os.pipe()
    p = subprocess.Popen(["Xvfb", "-displayfd", str(write), "-noreset", "-screen", "0", f"{SCREEN}x24", "-nolisten", "tcp"],
                         pass_fds=[write], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    os.close(write)
    with os.fdopen(read) as number:
        display = number.readline().strip()   # empty when Xvfb ends
    if not display: sys.exit("compare.py: could not start Xvfb")
    return p, f":{display}"


def serve(results):
    """Serves cases/ on localhost; harness.js posts each browser's geometry back."""
    class Handler(http.server.SimpleHTTPRequestHandler):
        def log_message(self, *a): pass
        def do_POST(self):
            body = self.rfile.read(int(self.headers.get("Content-Length", 0))).decode("utf-8", "replace")
            results[self.path.lstrip("/")] = json.loads(body)
            self.send_response(204); self.end_headers()
    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), functools.partial(Handler, directory=str(CASES)))
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    return srv


def run_zepra(binary, url, shot, display, log):
    """In a window on `display`, or without one when that is None."""
    with tempfile.TemporaryDirectory(prefix="render-compat-") as home:
        env = {k: v for k, v in os.environ.items() if k not in ("DISPLAY", "WAYLAND_DISPLAY", "ZEPRA_OFFSCREEN")}
        env.update({"DISPLAY": display} if display else {"ZEPRA_OFFSCREEN": SCREEN})
        env.update(HOME=home, XDG_CONFIG_HOME=home + "/c", XDG_DATA_HOME=home + "/d",
                   XDG_CACHE_HOME=home + "/k", ZEPRA_CAPTURE=str(shot), ZEPRA_CAPTURE_MS="4000")
        with open(log, "wb") as f:
            p = subprocess.Popen([binary, url], env=env, stdout=f, stderr=subprocess.STDOUT)
            for _ in range(200):
                if p.poll() is not None:
                    break
                if b"[Capture] wrote" in Path(log).read_bytes():
                    break
                time.sleep(0.1)
            died = p.poll()
            if died is None:
                p.send_signal(signal.SIGTERM)
                try: p.wait(5)
                except subprocess.TimeoutExpired: p.kill(); p.wait()
            return died


def run_chrome(chrome, url, shot):
    with tempfile.TemporaryDirectory(prefix="render-compat-") as prof:
        subprocess.run([chrome, "--headless=new", f"--user-data-dir={prof}", "--hide-scrollbars", "--no-first-run",
                        "--force-device-scale-factor=1", "--window-size=1420,1000", "--virtual-time-budget=3000",
                        "--enable-unsafe-swiftshader",   # WebGL without a graphics card
                        f"--screenshot={shot}", url], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=60)


def origin(img):
    """The page's top-left corner, from the bottom right corner of the 6x6 magenta marker:
    the window rounds the page's own corner, which cuts the marker's top left away."""
    px = img.load()
    for y in range(min(img.height, 400)):
        for x in range(min(img.width, 400)):
            if px[x, y] == (255, 0, 255):
                while px[x + 1, y] == (255, 0, 255): x += 1
                while px[x, y + 1] == (255, 0, 255): y += 1
                return x - 5, y - 5
    return None


def stray_pixels(a, b):
    """A mask of what one frame shows and the other has nowhere near: pixels
    whose colour, in slightly blurred frames, isn't within STRAY_REACH px of
    the same place in the other. Glyphs rasterised differently leave next to none; a bullet, a
    shadow or a line that is missing, or is another colour, leaves its shape."""
    a, b = (im.filter(ImageFilter.GaussianBlur(STRAY_BLUR)) for im in (a, b))
    mask = Image.new("L", a.size, 0)
    for one, other in ((a, b), (b, a)):
        nearest = Image.new("L", a.size, 255)
        for dx in range(-STRAY_REACH, STRAY_REACH + 1):
            for dy in range(-STRAY_REACH, STRAY_REACH + 1):
                off = functools.reduce(ImageChops.lighter, ImageChops.difference(one, ImageChops.offset(other, dx, dy)).split())
                nearest = ImageChops.darker(nearest, off)
        mask = ImageChops.lighter(mask, nearest.point(lambda v: 255 if v > STRAY_DELTA else 0))
    return mask


def geometry_diff(z, c, tol):
    out = []
    if len(z["m"]) != len(c["m"]):
        return [f"{len(z['m'])} measured elements, Chrome has {len(c['m'])}"]
    for i, (a, b) in enumerate(zip(z["m"], c["m"])):
        if any(abs(p - q) > tol for p, q in zip(a, b)):
            out.append(f"#{i} {a} want {b}")
    return out


def off_by(a, b):
    """A mask of the pixels where two frames differ at all."""
    return functools.reduce(ImageChops.lighter, ImageChops.difference(a, b).split()).point(lambda v: 255 if v else 0)


def compare_offscreen(binary, out, only, case):
    """The window against no window. Both draw with llvmpipe and the same GL state, so nothing
    is a rounding difference: the whole frame must be equal, the browser's own interface too."""
    results, rows, bad = {}, [], 0
    srv = serve(results); base = f"http://127.0.0.1:{srv.server_port}"
    xvfb, display = start_xvfb()
    try:
        for page in sorted(CASES.glob("*.html")):
            area = page.stem
            if only not in area: continue
            shots, reports = {}, {}
            for kind in ("window", "offscreen"):   # one after the other: the address bar shows the URL, so it is the same
                shot = shots[kind] = out / f"{area}-{kind}.bmp"
                shot.unlink(missing_ok=True)
                died = run_zepra(binary, f"{base}/{page.name}?{area}", shot, display if kind == "window" else None,
                                 out / f"{area}-{kind}.log")
                if died is not None: print(f"{area}: Zepra ({kind}) exited early (status {died})")
                reports[kind] = results.pop(area, None)
            w, o = reports["window"], reports["offscreen"]
            images = [Image.open(shots[k]).convert("RGB") if shots[k].exists() else None for k in ("window", "offscreen")]
            corner = origin(images[0]) if images[0] else None
            why = []
            if not w or not o: why.append("no geometry reported")
            if not all(images): why.append("no frame captured")
            elif not corner: why.append("the page is not in the frame")
            elif images[0].size != images[1].size: why.append(f"frame of {images[1].size}, the window's is {images[0].size}")
            if why:
                rows.append((area, why, "")); bad += 1; continue
            mask = off_by(*images)
            count = mask.histogram()[255]
            if count:
                for kind, im in zip(("window", "offscreen", "difference"), (*images, mask)): im.save(out / f"{area}-{kind}.png")
            # Named by case where possible; the row of the page counts everything
            if not case:
                rows.append((area, [f"differs in {mask.getbbox()}"] if count else [], count)); bad += bool(count)
            for name, wr in w.items():
                if case not in name: continue
                x, y = corner[0] + int(wr["at"][0]), corner[1] + int(wr["at"][1])
                count = mask.crop((x, y, x + CASE_W, y + CASE_H)).histogram()[255]
                why = [f"{count} pixels differ"] if count else []
                if o.get(name) != wr: why.append(f"geometry {o.get(name)} want {wr}")
                rows.append((f"{area}.{name}", why, count)); bad += bool(why)
    finally:
        xvfb.terminate(); xvfb.wait(); srv.shutdown()
    if not rows: sys.exit("compare.py: no such case")
    lines = [f"# Zepra without a window compared with its window: {len(rows) - bad} of {len(rows)} equal", "",
             "| Page or case | Result | Pixels off |", "| :-- | :-- | --: |"]
    lines += [f"| {name} | {'equal' if not why else '; '.join(why)[:400]} | {count} |" for name, why, count in rows]
    (out / "report.md").write_text("\n".join(lines) + "\n")
    print(f"{len(rows) - bad}/{len(rows)} pages and cases are equal; report: {out}/report.md")
    for name, why, _ in rows:
        if why: print(f"  {name}: {'; '.join(why)[:260]}")
    return 1 if bad else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=str(HERE.parent.parent / "build_ninja/bin/zepra_browser"))
    ap.add_argument("--chrome", default=shutil.which("google-chrome") or shutil.which("chromium"))
    ap.add_argument("--out"); ap.add_argument("--only", default=""); ap.add_argument("--case", default="")
    ap.add_argument("--update-baseline", action="store_true")
    ap.add_argument("--offscreen", action="store_true", help="compare Zepra's window with Zepra without one, not with Chrome")
    a = ap.parse_args()
    if a.offscreen and a.update_baseline: sys.exit("compare.py: --offscreen has no baseline: everything must be equal")
    if not a.offscreen and not a.chrome: sys.exit("compare.py: no Chrome or Chromium found (--chrome PATH)")
    if not os.access(a.bin, os.X_OK): sys.exit(f"compare.py: no browser at {a.bin}")
    out = Path(a.out or tempfile.mkdtemp(prefix="render-compat-out-")); out.mkdir(parents=True, exist_ok=True)
    if a.offscreen: return compare_offscreen(a.bin, out, a.only, a.case)

    results, rows, strays = {}, [], {}
    srv = serve(results); base = f"http://127.0.0.1:{srv.server_port}"
    xvfb, display = start_xvfb()
    try:
        for page in sorted(CASES.glob("*.html")):
            area = page.stem
            if a.only and a.only not in area: continue
            zs, cs = out / f"{area}-zepra.bmp", out / f"{area}-chrome.png"
            died = run_zepra(a.bin, f"{base}/{page.name}?zepra-{area}", zs, display, out / f"{area}.log")
            run_chrome(a.chrome, f"{base}/{page.name}?chrome-{area}", cs)
            z, c = results.get(f"zepra-{area}"), results.get(f"chrome-{area}")
            if not c: sys.exit(f"compare.py: Chrome reported nothing for {area}")
            if died is not None: print(f"{area}: Zepra exited early (status {died})")
            zi = Image.open(zs).convert("RGB") if zs.exists() else None
            ci = Image.open(cs).convert("RGB")
            zo, co = origin(zi) if zi else None, origin(ci)
            text = area.startswith("text")
            for name, cr in c.items():
                if a.case and a.case not in name: continue
                why = []
                zr = (z or {}).get(name)
                if not zr: why.append("no geometry reported")
                else: why += geometry_diff(zr, cr, TEXT_TOLERANCE if text else GEOMETRY_TOLERANCE)
                share = 1.0
                if zo and co:
                    x, y = (int(v) for v in cr["at"])
                    za = zi.crop((zo[0] + x, zo[1] + y, zo[0] + x + CASE_W, zo[1] + y + CASE_H))
                    ca = ci.crop((co[0] + x, co[1] + y, co[0] + x + CASE_W, co[1] + y + CASE_H))
                    diff = ImageChops.difference(za, ca)
                    mask = functools.reduce(ImageChops.lighter, diff.split()).point(lambda v: 255 if v > PIXEL_DELTA else 0)
                    share = mask.histogram()[255] / (CASE_W * CASE_H)
                    if share > (TEXT_PIXEL_SHARE if text else PIXEL_SHARE):
                        why.append(f"{share:.1%} of pixels differ")
                    if text:
                        stray = stray_pixels(za, ca)
                        count = stray.histogram()[255]
                        strays[f"{area}.{name}"] = count
                        if count > STRAY_PIXELS:
                            why.append(f"{count} px of something only one of them paints")
                            mask = Image.merge("RGB", (mask, ImageChops.subtract(mask, stray), ImageChops.subtract(mask, stray)))
                    if why:
                        strip = Image.new("RGB", (CASE_W * 3 + 20, CASE_H), "#888")
                        for k, im in enumerate((za, ca, mask.convert("RGB"))): strip.paste(im, (k * (CASE_W + 10), 0))
                        strip.save(out / f"{area}.{name}.png")
                else: why.append("no frame captured")
                rows.append((area, name, why, share))
    finally:
        xvfb.terminate(); xvfb.wait(); srv.shutdown()

    good = {f"{r[0]}.{r[1]}" for r in rows if not r[2]}
    want = set(BASELINE.read_text().split()) if BASELINE.exists() else set()
    seen = {f"{r[0]}.{r[1]}" for r in rows}
    lost = sorted((want & seen) - good)
    lines = [f"# Render comparison with Chrome: {len(good)} of {len(rows)} cases match", "",
             "| Case | Result | Pixels off | Stray px |", "| :-- | :-- | --: | --: |"]
    for area, name, why, share in rows:
        lines.append(f"| {area}.{name} | {'match' if not why else '; '.join(why)[:400]} | {share:.1%} | "
                     f"{strays.get(f'{area}.{name}', '')} |")
    (out / "report.md").write_text("\n".join(lines) + "\n")
    if a.update_baseline and not (a.only or a.case): BASELINE.write_text("\n".join(sorted(good)) + "\n")
    print(f"{len(good)}/{len(rows)} cases match; report: {out}/report.md")
    for area, name, why, _ in rows:
        if why: print(f"  {area}.{name}: {'; '.join(why)[:260]}")
    if lost and not a.update_baseline:
        print("REGRESSED (listed in baseline.txt):", " ".join(lost)); return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
