#!/usr/bin/env python3
"""Draws the start screen's wallpapers (resources/start/wallpapers).

They are made here, so they are ours to ship. Needs Pillow. Each picture is
drawn small and smooth, enlarged, then given a little grain so its gradients
show no bands; the shapes (hills, dunes, stars) are drawn on top.

Usage: python3 tools/make_wallpapers.py
"""
import math
import os
import random

from PIL import Image, ImageChops, ImageDraw, ImageFilter

W, H = 1920, 1200
OUT = os.path.join(os.path.dirname(__file__), "..", "resources", "start", "wallpapers")


def rgb(text):
    return tuple(int(text[i:i + 2], 16) for i in (1, 3, 5))


def gradient(*colors):
    """Top to bottom through the colours."""
    strip = Image.new("RGB", (1, len(colors)))
    for i, c in enumerate(colors):
        strip.putpixel((0, i), rgb(c))
    # (through a taller strip, so that the ends keep their colours)
    tall = Image.new("RGB", (1, 256))
    for y in range(256):
        at = y / 255 * (len(colors) - 1)
        i = min(int(at), len(colors) - 2)
        a, b = rgb(colors[i]), rgb(colors[i + 1])
        tall.putpixel((0, y), tuple(round(a[k] + (b[k] - a[k]) * (at - i)) for k in range(3)))
    return tall.resize((W, H), Image.BICUBIC)


def glow(image, x, y, rx, ry, color, strength):
    """A soft light; x, y and the radii are parts of the picture's size."""
    small = Image.new("L", (W // 8, H // 8))
    w, h = small.size
    ImageDraw.Draw(small).ellipse([(x - rx) * w, (y - ry) * h, (x + rx) * w, (y + ry) * h], fill=round(255 * strength))
    mask = small.filter(ImageFilter.GaussianBlur(min(rx * w, ry * h) * 0.55)).resize((W, H), Image.BICUBIC)
    image.paste(Image.new("RGB", (W, H), rgb(color)), (0, 0), mask)


def wave(base, *parts):
    """Heights of a ridge: (size, waves across the picture, shift) each."""
    return [H * (base + sum(a * math.sin(x / W * f * 2 * math.pi + s) for a, f, s in parts)) for x in range(0, W + 9, 8)]


def ridge(image, heights, top, bottom):
    """Everything under the ridge, shaded from its top colour down."""
    mask = Image.new("L", (W * 2, H * 2))
    points = [(i * 16, y * 2) for i, y in enumerate(heights)]
    ImageDraw.Draw(mask).polygon(points + [(W * 2, H * 2), (0, H * 2)], fill=255)
    first = max(0, int(min(heights)))
    shade = Image.new("RGB", (W, H), rgb(bottom))
    shade.paste(gradient(top, bottom).resize((W, H - first)), (0, first))
    image.paste(shade, (0, 0), mask.resize((W, H), Image.LANCZOS))


def grain(image):
    noise = Image.effect_noise((W, H), 5).convert("RGB")
    return ImageChops.add(image, noise, 1, -128)


def stars(image, count, lowest):
    d = ImageDraw.Draw(image, "RGBA")
    for _ in range(count):
        x, y = random.uniform(0, W), random.uniform(0, H * lowest)
        r = random.choice([0.6, 0.8, 0.8, 1.1, 1.6])
        d.ellipse([x - r, y - r, x + r, y + r], fill=(255, 255, 255, random.randint(90, 230)))


def aurora():
    im = gradient("#0B1733", "#12305A", "#1C5468", "#0E2A3A")
    glow(im, 0.25, 0.42, 0.34, 0.16, "#46E0B0", 0.62)
    glow(im, 0.62, 0.34, 0.36, 0.13, "#3FC6D8", 0.55)
    glow(im, 0.85, 0.46, 0.24, 0.16, "#8E7BF0", 0.5)
    stars(im, 160, 0.6)
    ridge(im, wave(0.82, (0.03, 1.3, 0.4), (0.012, 4.1, 1.2)), "#0C2230", "#081722")
    return im


def lagoon():
    im = gradient("#CDEDF6", "#A9DFEA", "#C6ECE4", "#F6EFD9")
    glow(im, 0.72, 0.2, 0.22, 0.2, "#FFFFFF", 0.8)
    ridge(im, wave(0.6, (0.012, 1.1, 0.0)), "#7FCFDB", "#A8E2DD")
    ridge(im, wave(0.72, (0.02, 0.9, 1.6)), "#A6E1DC", "#CDEFE3")
    ridge(im, wave(0.86, (0.025, 0.8, 0.7)), "#F7EFD8", "#EFE2C0")
    return im


def dunes():
    im = gradient("#FDEBDD", "#FBD9BF", "#F6C3A0")
    glow(im, 0.7, 0.3, 0.09, 0.14, "#FFF8EE", 0.95)
    ridge(im, wave(0.6, (0.05, 0.8, 0.3), (0.01, 2.6, 1.0)), "#EDB08A", "#E19C74")
    ridge(im, wave(0.72, (0.06, 0.7, 2.4)), "#E2986E", "#CF8058")
    ridge(im, wave(0.86, (0.05, 0.9, 4.4)), "#D28760", "#B96B47")
    return im


def hills():
    im = gradient("#D7ECF7", "#E9F4F2", "#F6F5E6")
    glow(im, 0.24, 0.24, 0.16, 0.2, "#FFFDF0", 0.9)
    ridge(im, wave(0.56, (0.04, 1.4, 0.5), (0.012, 3.7, 0.0)), "#B9D8D2", "#A9CDC2")
    ridge(im, wave(0.66, (0.05, 1.1, 2.1), (0.01, 4.3, 1.0)), "#94C1AE", "#7FB19B")
    ridge(im, wave(0.8, (0.05, 0.9, 4.0)), "#6FA68C", "#548A70")
    return im


def dusk():
    im = gradient("#2C2256", "#5B3A7E", "#A9517F", "#E9857B", "#F7B58A")
    glow(im, 0.5, 0.78, 0.4, 0.14, "#FFD3A0", 0.7)
    stars(im, 70, 0.35)
    ridge(im, wave(0.76, (0.03, 1.2, 1.1), (0.012, 3.9, 0.3)), "#5A2F63", "#45264F")
    ridge(im, wave(0.87, (0.035, 0.8, 3.6)), "#3A2148", "#241533")
    return im


def night():
    im = gradient("#090D22", "#111A3C", "#1E2A5C", "#2B3468")
    glow(im, 0.78, 0.24, 0.3, 0.3, "#3A4A94", 0.5)
    stars(im, 420, 0.95)
    d = ImageDraw.Draw(im)
    d.ellipse([W * 0.76, H * 0.17, W * 0.76 + 110, H * 0.17 + 110], fill=rgb("#F1EEDC"))
    return im


def silk():
    im = gradient("#FBF3FA", "#EEE6FA", "#DEE6FC")
    for x, y, rx, ry, c, s in [(0.15, 0.75, 0.4, 0.25, "#F6D3E6", 0.7), (0.8, 0.2, 0.4, 0.25, "#CFDDFB", 0.75),
                               (0.55, 0.55, 0.35, 0.16, "#E2D0F8", 0.6), (0.4, 0.15, 0.3, 0.16, "#FFFFFF", 0.8)]:
        glow(im, x, y, rx, ry, c, s)
    ridge_mask = [(0.44, "#FFFFFF"), (0.6, "#FFFFFF"), (0.76, "#FFFFFF")]
    for i, (base, color) in enumerate(ridge_mask):   # folds: thin veils of light
        veil = Image.new("L", (W, H))
        heights = wave(base, (0.09, 0.7, i * 1.7), (0.02, 1.9, i))
        points = [(k * 8, y) for k, y in enumerate(heights)]
        ImageDraw.Draw(veil).polygon(points + [(W, points[-1][1] + 150), (0, points[0][1] + 150)], fill=70)
        im.paste(Image.new("RGB", (W, H), rgb(color)), (0, 0), veil.filter(ImageFilter.GaussianBlur(26)))
    return im


def main():
    os.makedirs(os.path.join(OUT, "small"), exist_ok=True)
    for draw in (aurora, lagoon, dunes, hills, dusk, night, silk):
        random.seed(draw.__name__)
        picture = grain(draw())
        name = draw.__name__ + ".jpg"
        picture.save(os.path.join(OUT, name), quality=86, optimize=True)
        picture.resize((288, 180), Image.LANCZOS).save(os.path.join(OUT, "small", name), quality=85, optimize=True)
        print(name)


if __name__ == "__main__":
    main()
