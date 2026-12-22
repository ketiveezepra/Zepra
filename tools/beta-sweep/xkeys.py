"""Sends key presses to the browser window on an X display through XTest (no xdotool needed).

    python3 -I xkeys.py --display :81 key ctrl+t
    python3 -I xkeys.py --display :81 type https://example.org/
    python3 -I xkeys.py --display :81 key Return
    python3 -I xkeys.py --display :81 check      (exits 0 once the display takes connections)

The display has no window manager: the largest mapped top-level window gets the focus first.
"""

import argparse
import ctypes
import ctypes.util
import sys
import time

PUNCTUATION = {
    " ": "space", "!": "exclam", '"': "quotedbl", "#": "numbersign", "$": "dollar", "%": "percent",
    "&": "ampersand", "'": "apostrophe", "(": "parenleft", ")": "parenright", "*": "asterisk",
    "+": "plus", ",": "comma", "-": "minus", ".": "period", "/": "slash", ":": "colon",
    ";": "semicolon", "<": "less", "=": "equal", ">": "greater", "?": "question", "@": "at",
    "[": "bracketleft", "\\": "backslash", "]": "bracketright", "^": "asciicircum",
    "_": "underscore", "`": "grave", "{": "braceleft", "|": "bar", "}": "braceright", "~": "asciitilde",
}
MODIFIERS = {"ctrl": "Control_L", "shift": "Shift_L", "alt": "Alt_L", "super": "Super_L"}


class XWindowAttributes(ctypes.Structure):
    _fields_ = [("x", ctypes.c_int), ("y", ctypes.c_int), ("width", ctypes.c_int), ("height", ctypes.c_int),
                ("border_width", ctypes.c_int), ("depth", ctypes.c_int), ("visual", ctypes.c_void_p),
                ("root", ctypes.c_ulong), ("class_", ctypes.c_int), ("bit_gravity", ctypes.c_int),
                ("win_gravity", ctypes.c_int), ("backing_store", ctypes.c_int),
                ("backing_planes", ctypes.c_ulong), ("backing_pixel", ctypes.c_ulong),
                ("save_under", ctypes.c_int), ("colormap", ctypes.c_ulong),
                ("map_installed", ctypes.c_int), ("map_state", ctypes.c_int),
                ("all_event_masks", ctypes.c_long), ("your_event_mask", ctypes.c_long),
                ("do_not_propagate_mask", ctypes.c_long), ("override_redirect", ctypes.c_int),
                ("screen", ctypes.c_void_p)]


class X:
    def __init__(self, display):
        self.x11 = ctypes.CDLL(ctypes.util.find_library("X11") or "libX11.so.6")
        self.xtst = ctypes.CDLL(ctypes.util.find_library("Xtst") or "libXtst.so.6")
        self.x11.XOpenDisplay.restype = ctypes.c_void_p
        self.x11.XOpenDisplay.argtypes = [ctypes.c_char_p]
        self.x11.XDefaultRootWindow.restype = ctypes.c_ulong
        self.x11.XDefaultRootWindow.argtypes = [ctypes.c_void_p]
        self.x11.XStringToKeysym.restype = ctypes.c_ulong
        self.x11.XStringToKeysym.argtypes = [ctypes.c_char_p]
        self.x11.XKeysymToKeycode.restype = ctypes.c_ubyte
        self.x11.XKeysymToKeycode.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
        self.x11.XKeycodeToKeysym.restype = ctypes.c_ulong
        self.x11.XKeycodeToKeysym.argtypes = [ctypes.c_void_p, ctypes.c_ubyte, ctypes.c_int]
        self.x11.XQueryTree.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.POINTER(ctypes.c_ulong),
                                        ctypes.POINTER(ctypes.c_ulong),
                                        ctypes.POINTER(ctypes.POINTER(ctypes.c_ulong)),
                                        ctypes.POINTER(ctypes.c_uint)]
        self.x11.XGetWindowAttributes.argtypes = [ctypes.c_void_p, ctypes.c_ulong,
                                                  ctypes.POINTER(XWindowAttributes)]
        self.x11.XSetInputFocus.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_int, ctypes.c_ulong]
        self.x11.XFlush.argtypes = [ctypes.c_void_p]
        self.x11.XSync.argtypes = [ctypes.c_void_p, ctypes.c_int]
        self.x11.XFree.argtypes = [ctypes.c_void_p]
        self.xtst.XTestFakeKeyEvent.argtypes = [ctypes.c_void_p, ctypes.c_uint, ctypes.c_int, ctypes.c_ulong]
        self.dpy = self.x11.XOpenDisplay(display.encode())
        if not self.dpy:
            sys.exit(f"xkeys: cannot open display {display}")

    def focus_browser(self):
        root = self.x11.XDefaultRootWindow(self.dpy)
        root_ret, parent = ctypes.c_ulong(), ctypes.c_ulong()
        children = ctypes.POINTER(ctypes.c_ulong)()
        count = ctypes.c_uint()
        if not self.x11.XQueryTree(self.dpy, root, ctypes.byref(root_ret), ctypes.byref(parent),
                                   ctypes.byref(children), ctypes.byref(count)):
            return
        best, best_area = 0, 0
        for i in range(count.value):
            attrs = XWindowAttributes()
            if self.x11.XGetWindowAttributes(self.dpy, children[i], ctypes.byref(attrs)) and attrs.map_state == 2:
                area = attrs.width * attrs.height
                if area > best_area:
                    best, best_area = children[i], area
        if children:
            self.x11.XFree(children)
        if best:
            self.x11.XSetInputFocus(self.dpy, best, 2, 0)  # RevertToParent, CurrentTime
            self.x11.XSync(self.dpy, 0)

    def keycode(self, name):
        keysym = self.x11.XStringToKeysym(name.encode())
        if not keysym:
            sys.exit(f"xkeys: unknown key {name!r}")
        code = self.x11.XKeysymToKeycode(self.dpy, keysym)
        if not code:
            sys.exit(f"xkeys: key {name!r} is not on the keyboard map")
        shifted = self.x11.XKeycodeToKeysym(self.dpy, code, 0) != keysym
        return code, shifted

    def press(self, codes):
        for code in codes:
            self.xtst.XTestFakeKeyEvent(self.dpy, code, 1, 0)
            self.x11.XFlush(self.dpy)
            time.sleep(0.01)
        for code in reversed(codes):
            self.xtst.XTestFakeKeyEvent(self.dpy, code, 0, 0)
            self.x11.XFlush(self.dpy)
            time.sleep(0.01)
        time.sleep(0.03)

    def combo(self, spec):
        parts = spec.split("+")
        codes = [self.keycode(MODIFIERS.get(p.lower(), p))[0] for p in parts[:-1]]
        code, shifted = self.keycode(parts[-1])
        if shifted:
            codes.append(self.keycode("Shift_L")[0])
        self.press(codes + [code])

    def click(self, x, y, button=1):
        self.xtst.XTestFakeMotionEvent(self.dpy, -1, x, y, 0)
        self.x11.XFlush(self.dpy)
        time.sleep(0.05)
        if button:
            for down in (1, 0):
                self.xtst.XTestFakeButtonEvent(self.dpy, button, down, 0)
                self.x11.XFlush(self.dpy)
                time.sleep(0.03)

    def drag(self, x1, y1, x2, y2):
        self.click(x1, y1, 0)
        self.xtst.XTestFakeButtonEvent(self.dpy, 1, 1, 0)
        for i in range(1, 11):
            self.xtst.XTestFakeMotionEvent(self.dpy, -1, x1 + (x2 - x1) * i // 10, y1 + (y2 - y1) * i // 10, 0)
            self.x11.XFlush(self.dpy)
            time.sleep(0.03)
        self.xtst.XTestFakeButtonEvent(self.dpy, 1, 0, 0)
        self.x11.XFlush(self.dpy)
        time.sleep(0.05)

    def type(self, text):
        for ch in text:
            if ch.isascii() and ch.isalnum():
                name = ch
            elif ch in PUNCTUATION:
                name = PUNCTUATION[ch]
            else:
                sys.exit(f"xkeys: cannot type {ch!r}; use an ASCII (percent-encoded) URL")
            code, shifted = self.keycode(name)
            self.press(([self.keycode("Shift_L")[0]] if shifted else []) + [code])


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--display", required=True)
    parser.add_argument("action", choices=["key", "type", "check", "click", "move", "drag"])
    parser.add_argument("value", nargs="?", default="")
    args = parser.parse_args()
    x = X(args.display)
    if args.action == "check":
        return
    x.focus_browser()
    if args.action == "drag":              # "X1,Y1,X2,Y2"
        x.drag(*[int(n) for n in args.value.split(",")])
    elif args.action in ("click", "move"):   # "X,Y" on the screen, or "X,Y,BUTTON"
        at = [int(n) for n in args.value.split(",")]
        x.click(at[0], at[1], 0 if args.action == "move" else (at[2] if len(at) > 2 else 1))
    elif args.action == "key":
        x.combo(args.value)
    else:
        x.type(args.value)
    x.x11.XSync(x.dpy, 0)


if __name__ == "__main__":
    main()
