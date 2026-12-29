#!/usr/bin/env python3
"""Compare Zepra's rendering with Chrome's, case by case.

    tools/render-compat/compare.py [--bin PATH] [--out DIR] [--only AREA] [--case NAME]

Each cases/*.html page holds up to 16 cases. Both browsers load it; harness.js reports each
marked element's geometry (compared within GEOMETRY_TOLERANCE px) and both frames are
captured (each case's area compared pixel by pixel). Writes report.md and, for every
failing case, NAME.png (Zepra | Chrome | difference). Exits 1 when a case listed as passing
in baseline.txt fails. Needs Xvfb, google-chrome (or --chrome PATH) and Pillow.
"""
import argparse, functools, http.server, json, os, re, shutil, signal, subprocess, sys
import tempfile, threading, time
from pathlib import Path
from PIL import Image, ImageChops, ImageFilter

HERE = Path(__file__).resolve().parent
CASES = HERE / "cases"
BASELINE = HERE / "baseline.txt"
CASE_W, CASE_H = 340, 180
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
    for n in range(121, 160):
        if os.path.exists(f"/tmp/.X{n}-lock"):
            continue
        p = subprocess.Popen(["Xvfb", f":{n}", "-noreset", "-screen", "0", "1900x1080x24", "-nolisten", "tcp"],
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        for _ in range(50):
            if os.path.exists(f"/tmp/.X11-unix/X{n}"):
                time.sleep(0.3)
                return p, f":{n}"
            if p.poll() is not None:
                break
            time.sleep(0.1)
    sys.exit("compare.py: could not start Xvfb")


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
    with tempfile.TemporaryDirectory(prefix="render-compat-") as home:
        env = dict(os.environ, DISPLAY=display, HOME=home, XDG_CONFIG_HOME=home + "/c", XDG_DATA_HOME=home + "/d",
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


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=str(HERE.parent.parent / "build_ninja/bin/zepra_browser"))
    ap.add_argument("--chrome", default=shutil.which("google-chrome") or shutil.which("chromium"))
    ap.add_argument("--out"); ap.add_argument("--only", default=""); ap.add_argument("--case", default="")
    ap.add_argument("--update-baseline", action="store_true")
    a = ap.parse_args()
    if not a.chrome: sys.exit("compare.py: no Chrome or Chromium found (--chrome PATH)")
    if not os.access(a.bin, os.X_OK): sys.exit(f"compare.py: no browser at {a.bin}")
    out = Path(a.out or tempfile.mkdtemp(prefix="render-compat-out-")); out.mkdir(parents=True, exist_ok=True)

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
