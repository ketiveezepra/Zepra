#!/usr/bin/env python3
# Copyright (c) 2026 KetiveeAI. All rights reserved.
# Licensed under KPL-2.0. See LICENSE file for details.
"""Starts Zepra on Windows or macOS as a person would, and looks at what happens.

Usage: start_check.py <program> <output folder> [--only NAME[,NAME...]] [--env NAME=VALUE]...

Each check starts the browser anew, takes a picture of its own frame (ZEPRA_CAPTURE)
and one of the whole screen, and closes the window. Every check runs even when one
before it failed; the exit status is 1 if any failed. Pictures and logs are in the
output folder, and a table goes to the job's summary on GitHub.

The checks of installer/linux/test-packages.sh do the same for the Linux packages.
"""
import argparse
import ctypes
import http.server
import os
import shutil
import subprocess
import sys
import threading
import time
import urllib.parse
from pathlib import Path

SITE = Path(__file__).resolve().parent / "site"
WINDOWS, MAC = sys.platform == "win32", sys.platform == "darwin"


# ---- The site the browser opens: files of site/, and a list of what was asked for ----

class Site(http.server.ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self):
        super().__init__(("127.0.0.1", 0), Handler)
        self.asked = []
        threading.Thread(target=self.serve_forever, daemon=True).start()

    def url(self, path):
        return f"http://127.0.0.1:{self.server_address[1]}{path}"

    def wait(self, path, seconds, run):
        """The query of the first request for `path`, or None if none came before the time or the browser ended."""
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            over = run.process.poll() is not None
            for asked in list(self.asked):
                parts = urllib.parse.urlsplit(asked)
                if parts.path == path:
                    return dict(urllib.parse.parse_qsl(parts.query, keep_blank_values=True))
            if over:
                return None
            time.sleep(0.2)
        return None


class Handler(http.server.SimpleHTTPRequestHandler):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, directory=str(SITE), **kwargs)

    def do_GET(self):
        self.server.asked.append(self.path)
        if self.path.startswith("/told/"):   # a page's script says something
            self.send_response(204)
            self.end_headers()
        else:
            super().do_GET()

    def log_message(self, *args):
        pass


# ---- What each system does its own way ----

def powershell(script, **kwargs):
    return subprocess.run(["powershell", "-NoProfile", "-Command", script], capture_output=True, text=True,
                          timeout=60, **kwargs)


def osascript(script, language="AppleScript"):
    result = subprocess.run(["osascript", "-l", language, "-e", script], capture_output=True, text=True, timeout=60)
    if result.returncode:
        raise OSError(result.stderr.strip() or f"osascript: status {result.returncode}")
    return result.stdout.strip()


def picture_of_screen(path: Path):
    if WINDOWS:
        powershell("Add-Type -AssemblyName System.Windows.Forms,System.Drawing;"
                   "$b=[System.Windows.Forms.SystemInformation]::VirtualScreen;"
                   "$i=New-Object System.Drawing.Bitmap $b.Width,$b.Height;"
                   "[System.Drawing.Graphics]::FromImage($i).CopyFromScreen($b.Location,[System.Drawing.Point]::Empty,$b.Size);"
                   f"$i.Save('{path}')")
    elif MAC:
        subprocess.run(["screencapture", "-x", str(path)], timeout=60)


def windows_window(pid):
    """The handle of the browser's visible window, or 0."""
    user = ctypes.windll.user32
    found = []
    callback = ctypes.WINFUNCTYPE(ctypes.c_bool, ctypes.c_void_p, ctypes.c_void_p)

    def look(handle, _):
        owner = ctypes.c_ulong()
        user.GetWindowThreadProcessId(ctypes.c_void_p(handle), ctypes.byref(owner))
        name = ctypes.create_unicode_buffer(64)
        user.GetClassNameW(ctypes.c_void_p(handle), name, 64)
        if owner.value == pid and name.value == "ZepraWGLWindow" and user.IsWindowVisible(ctypes.c_void_p(handle)):
            found.append(handle)
        return True

    user.EnumWindows(callback(look), None)
    return found[0] if found else 0


def of_mac_window(pid, what):
    return osascript(f'tell application "System Events" to tell (first process whose unix id is {pid}) to {what}')


class Keyboard:
    """A mouse and a keyboard for the window of the process `pid`, through the system's own input."""

    def __init__(self, pid):
        self.pid = pid
        if WINDOWS:
            self.user = ctypes.windll.user32
            self.window = ctypes.c_void_p(windows_window(pid))
            self.user.SetForegroundWindow(self.window)
        else:
            of_mac_window(pid, "set frontmost to true")
        time.sleep(1)

    def click_middle(self):
        """Clicks the middle of the page, lower than the middle of the window."""
        if WINDOWS:
            rect = (ctypes.c_long * 4)()
            self.user.GetWindowRect(self.window, rect)
            width, height = self.user.GetSystemMetrics(0), self.user.GetSystemMetrics(1)
            # Of the part that is on the screen
            x, y = (max(rect[0], 0) + min(rect[2], width)) // 2, (max(rect[1], 0) + min(rect[3], height)) * 55 // 100
            self.user.SetCursorPos(x, y)
            time.sleep(0.3)
            self.user.mouse_event(2, 0, 0, 0, 0)
            time.sleep(0.05)
            self.user.mouse_event(4, 0, 0, 0, 0)
        else:
            place = of_mac_window(self.pid, "get {position, size} of window 1")
            left, top, wide, high = (int(n) for n in place.replace(",", " ").split())
            x, y = left + wide // 2, top + high * 55 // 100
            osascript("ObjC.import('CoreGraphics');"
                      f"for (const kind of [5, 1, 2]) {{ const e = $.CGEventCreateMouseEvent($(), kind, {{x:{x}, y:{y}}}, 0);"
                      " $.CGEventPost(0, e); delay(0.1); }", "JavaScript")
        time.sleep(0.5)

    def _key(self, code, shift=False, control=False):
        held = ([0x11] if control else []) + ([0x10] if shift else [])
        for k in held:
            self.user.keybd_event(k, 0, 0, 0)
        self.user.keybd_event(code, self.user.MapVirtualKeyW(code, 0), 0, 0)
        self.user.keybd_event(code, self.user.MapVirtualKeyW(code, 0), 2, 0)
        for k in reversed(held):
            self.user.keybd_event(k, 0, 2, 0)
        time.sleep(0.04)

    def go_to(self, address):
        """Ctrl+L (Command+L), the address, Enter."""
        if WINDOWS:
            self._key(ord("L"), control=True)
            time.sleep(0.5)
            for c in address:
                code = self.user.VkKeyScanW(ctypes.c_wchar(c))
                self._key(code & 0xFF, shift=bool(code & 0x100))
            self._key(0x0D)
        else:
            osascript('tell application "System Events"\nkeystroke "l" using command down\ndelay 0.5\n'
                      f'keystroke "{address}"\ndelay 0.3\nkey code 36\nend tell')


def close_window(pid):
    """What the window's close button does."""
    if WINDOWS:
        ctypes.windll.user32.PostMessageW(ctypes.c_void_p(windows_window(pid)), 0x0010, None, None)   # WM_CLOSE
    else:
        of_mac_window(pid, "click (first button of window 1 whose subrole is \"AXCloseButton\")")


# ---- One run of the browser ----

class Run:
    def __init__(self, options, name, *arguments, capture_ms=10000):
        self.name, self.out = name, options.out
        self.log, self.bmp = options.out / f"{name}.log", options.out / f"{name}.bmp"
        env = dict(os.environ)
        # Nothing of the machine's build tools: only what every computer with this system has
        env["PATH"] = r"C:\Windows\System32;C:\Windows" if WINDOWS else "/usr/bin:/bin:/usr/sbin:/sbin"
        env.update(ZEPRA_CAPTURE=str(self.bmp), ZEPRA_CAPTURE_MS=str(capture_ms), ZEPRA_LOG="all", ZEPRA_JS_STACKS="1")
        # A profile of its own (the first start uses the real place)
        if name != "first-start":
            env["ZEPRA_PROFILE_DIR"] = str(options.out / "profiles" / name)
        env.update(options.env)
        self.started = time.monotonic()
        with open(self.log, "wb") as log:
            self.process = subprocess.Popen([str(options.program), *arguments], stdin=subprocess.DEVNULL, stdout=log,
                                            stderr=subprocess.STDOUT, env=env, cwd=options.out)

    def text(self):
        return self.log.read_text(encoding="utf-8", errors="replace")

    def wait_for(self, seconds, condition):
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            if condition():
                return True
            if self.process.poll() is not None:
                return bool(condition())
            time.sleep(0.25)
        return False

    def picture(self, seconds=90):
        """The browser's own frame, once it is written; and the whole screen."""
        written = self.wait_for(seconds, lambda: "[Capture] wrote" in self.text())
        picture_of_screen(self.out / f"{self.name}-screen.png")
        return written

    def ended(self):
        """How the process ended by itself, in words; "" while it runs."""
        status = self.process.poll()
        if status is None:
            return ""
        if WINDOWS and status > 0xFFFF:
            known = {0xC0000005: "access violation", 0xC0000135: "a DLL is missing", 0xC0000139: "a DLL lacks a function",
                     0xC0000409: "fail-fast", 0xC00000FD: "stack overflow", 0xC0000374: "heap corruption"}
            return f"ended with status 0x{status:08X} ({known.get(status, 'see Windows NTSTATUS')})"
        return f"ended by signal {-status}" if status < 0 else f"ended with status {status}"

    def close(self):
        """Closes the window; "" if the browser then ended normally, or what went wrong."""
        if self.ended():
            return self.ended() + " by itself"
        problem = ""
        try:
            close_window(self.process.pid)
        except (OSError, subprocess.TimeoutExpired) as error:
            problem = f"could not press the close button: {error}"
        if not problem:
            try:
                self.process.wait(25)
            except subprocess.TimeoutExpired:
                problem = "still running 25 s after its window was closed"
        if problem:
            self.process.kill()
            self.process.wait(10)
            return problem
        return "" if self.process.returncode == 0 else self.ended() + " after its window was closed"

    def stop(self):
        if self.process.poll() is None:
            self.process.kill()
            self.process.wait(10)


def share_of_colour(bmp: Path, colour, tolerance=6):
    """How much of a 24-bit BMP has this colour, 0 to 1."""
    data = bmp.read_bytes()
    width, height = int.from_bytes(data[18:22], "little"), int.from_bytes(data[22:26], "little")
    start, stride = int.from_bytes(data[10:14], "little"), (width * 3 + 3) & ~3
    r, g, b = colour
    same = total = 0
    for y in range(0, height, 4):
        for x in range(0, width, 4):
            at = start + y * stride + x * 3
            total += 1
            same += abs(data[at] - b) <= tolerance and abs(data[at + 1] - g) <= tolerance and abs(data[at + 2] - r) <= tolerance
    return same / max(total, 1)


def colours_in(bmp: Path):
    """The number of different colours in a coarse sample: very few means a blank window."""
    data = bmp.read_bytes()
    width, height = int.from_bytes(data[18:22], "little"), int.from_bytes(data[22:26], "little")
    start, stride = int.from_bytes(data[10:14], "little"), (width * 3 + 3) & ~3
    return len({data[at:at + 3] for y in range(0, height, 5) for at in range(start + y * stride, start + y * stride + width * 3, 15)})


# ---- The checks ----

class Checks:
    def __init__(self, options):
        self.options, self.rows, self.site = options, [], Site()

    def note(self, check, state, detail=""):
        self.rows.append((check, state, detail))
        print(f"  {state:<5} {check}{': ' + detail if detail else ''}", flush=True)

    def expect(self, check, passed, detail=""):
        self.note(check, "ok" if passed else "FAIL", detail)
        return passed

    def finish(self, run):
        problem = run.close()
        self.expect(f"{run.name}: the window closes and the browser ends", not problem, problem)
        if not problem:
            self.expect(f"{run.name}: the session is saved at the end", "[Session] Saved (clean exit)" in run.text())

    def shown(self, run):
        """The browser is up and has drawn something. False ends the check."""
        drawn = run.picture()
        if run.ended():
            return self.expect(f"{run.name}: starts", False, run.ended())
        if not self.expect(f"{run.name}: draws its window", drawn, "" if drawn else "no frame in 90 s"):
            return False
        colours = colours_in(run.bmp)
        return self.expect(f"{run.name}: the window is not blank", colours > 4, f"{colours} colours")

    def first_start(self):
        """No address and no profile: What's New from the app's own files."""
        run = Run(self.options, "first-start")
        try:
            if self.shown(run) or not run.ended():
                log = run.text()
                self.expect("first-start: finds its own files",
                            "Resources directory not found" not in log and "[Icons] missing icon" not in log,
                            next((l for l in log.splitlines() if "not found" in l or "missing icon" in l), "")[:200])
                self.expect("first-start: opens What's New", "whatsnew/index.html" in log.replace("\\", "/"))
                self.finish(run)
        finally:
            run.stop()

    def page(self):
        """HTML, CSS and JavaScript from a web server, on the screen."""
        run = Run(self.options, "page", self.site.url("/index.html"))
        try:
            script = self.site.wait("/told/script", 45, run)
            self.expect("page: its script runs", script == {"heading": "Start check"}, "" if script else run.ended() or "no word from it")
            if run.ended():
                self.expect("page: starts", False, run.ended())
            elif self.shown(run) or not run.ended():
                green = share_of_colour(run.bmp, (0, 200, 83)) if run.bmp.exists() else 0
                self.expect("page: its colour fills the page", green >= 0.4, f"{green:.0%} of the window")
                self.finish(run)
        finally:
            run.stop()

    def features(self):
        """Many things on one page, for a person to look at; and what the page's script finds."""
        run = Run(self.options, "features", self.site.url("/features.html"), capture_ms=15000)
        try:
            found = self.site.wait("/told/features", 60, run)
            if self.expect("features: the page's script finishes", found is not None, "" if found else run.ended()):
                must = {"webgl": "yes", "storage": "yes", "WebP picture": "yes", "time zone": "1 January 2027 at 00:00"}
                for name, value in found.items():
                    if name in must:
                        self.expect(f"features: {name}", value.startswith(must[name]), value)
                    else:
                        self.note(f"features: {name}", "info", value)
            if not run.ended() and self.shown(run):
                self.finish(run)
        finally:
            run.stop()

    def input(self):
        """A click on the page, and an address typed in the address bar."""
        run = Run(self.options, "input", self.site.url("/click.html"), capture_ms=25000)
        try:
            if self.site.wait("/told/click-ready", 45, run) is None:
                self.expect("input: the page opens", False, run.ended())
                return
            time.sleep(3)
            try:
                keyboard = Keyboard(run.process.pid)
                keyboard.click_middle()
                self.expect("input: a click reaches the page", self.site.wait("/told/clicked", 10, run) is not None)
                keyboard.go_to(self.site.url("/typed.html"))
                self.expect("input: an address can be typed and opened", self.site.wait("/told/typed", 15, run) is not None)
            except (OSError, ValueError, subprocess.TimeoutExpired) as error:
                self.note("input: mouse and keyboard", "skip", f"this machine does not allow it: {error}"[:300])
            run.picture()
        finally:
            run.stop()

    def website(self, name, address):
        """A site on the internet: for a person to look at, apart from a certificate error."""
        run = Run(self.options, name, address, capture_ms=25000)
        try:
            if self.shown(run):
                refused = next((l for l in run.text().splitlines() if "ertificate" in l and ("not " in l or "rror" in l or "fail" in l)), "")
                self.expect(f"{name}: its certificate is accepted", not refused, refused[:200])
                for line in dict.fromkeys(l for l in run.text().splitlines() if "[JS stack]" in l):
                    self.note(f"{name}: script error", "info", line[:300])
                for line in dict.fromkeys(l for l in run.text().splitlines() if "decode failed" in l):
                    self.note(f"{name}: picture not shown", "info", line[:200])
        finally:
            run.stop()

    def run_all(self):
        checks = {
            "first-start": self.first_start,
            "page": self.page,
            "features": self.features,
            "input": self.input,
            "example-com": lambda: self.website("example-com", "https://example.com/"),
            "zepra-site": lambda: self.website("zepra-site", "https://zepra.ketivee.com/"),
        }
        for name, check in checks.items():
            if self.options.only and name not in self.options.only:
                continue
            print(f"=== {name}", flush=True)
            try:
                check()
            except Exception as error:   # the next check still runs
                self.expect(f"{name}: the check itself", False, f"{type(error).__name__}: {error}")
        self.report()
        return any(state == "FAIL" for _, state, _ in self.rows)

    def report(self):
        clean = lambda text: text.replace("|", "\\|").replace("\n", " ")
        table = [f"### {self.options.title}", "", "| | Check | Detail |", "| :-- | :-- | :-- |"]
        table += [f"| {state} | {clean(check)} | {clean(detail)} |" for check, state, detail in self.rows]
        text = "\n".join(table) + "\n"
        (self.options.out / "summary.md").write_text(text, encoding="utf-8")
        if summary := os.environ.get("GITHUB_STEP_SUMMARY"):
            with open(summary, "a", encoding="utf-8") as file:
                file.write(text + "\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("program", type=lambda p: Path(p).resolve())
    parser.add_argument("out", type=lambda p: Path(p).resolve())
    parser.add_argument("--only", type=lambda names: names.split(","), default=[])
    parser.add_argument("--env", type=lambda pair: pair.split("=", 1), action="append", default=[])
    parser.add_argument("--title", default="Start check")
    options = parser.parse_args()
    options.env = dict(options.env)
    if not (WINDOWS or MAC):
        parser.error("for Windows and macOS; on Linux use installer/linux/test-packages.sh")
    if not options.program.is_file():
        parser.error(f"no such program: {options.program}")
    options.out.mkdir(parents=True, exist_ok=True)
    if WINDOWS:
        sys.stdout.reconfigure(encoding="utf-8")
    failed = Checks(options).run_all()
    shutil.rmtree(options.out / "profiles", ignore_errors=True)
    if MAC:   # crash reports, written a moment after a crash
        time.sleep(5)
        for report in (Path.home() / "Library/Logs/DiagnosticReports").glob("ZepraBrowser*"):
            shutil.copy2(report, options.out)
    print("FAIL" if failed else "PASS")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
