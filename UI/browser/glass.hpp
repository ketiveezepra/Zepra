#pragma once

// The browser's glass: frosted panels over the page, the soft backdrop the
// top bar and the sidebar share, and the glides that let a highlight move and
// change shape instead of jumping. Included once into zepra_browser.cpp,
// after the gfx helpers.
//
// A frosted surface reads the pixels under it, averages them into cells that
// lie on a grid fixed to the window, blurs those few cells and draws them
// back scaled up. The grid keeps the frost still while a panel slides over
// it, and the small size keeps it cheap: no full-size blur on any frame.
//
// Settings > Appearance turns both off: "Glass effects" (panels become solid)
// and "Smooth motion" (every glide lands at once).

namespace Glass {

// -- Colours ------------------------------------------------------------------------

static constexpr uint32_t kInk = 0x2A2233;        // text and icons on the backdrop
static constexpr uint32_t kInkSoft = 0x5E5168;    // secondary text there
static constexpr uint32_t kInkOff = 0xA798B0;     // a button that does nothing now
static constexpr uint32_t kGold = 0xD69A00;       // a bookmarked page's star

// The rest are the user's choice (Customize, or a pack's theme): setColors()
static uint32_t kAccent = 0x7C4DEB;
static uint32_t g_stops[3] = {0xF9EAF3, 0xF1EBFC, 0xE6EEFE};   // the backdrop: top left, middle, bottom right
static uint32_t g_solid = 0xF0EBFB;       // the bar and sidebar without glass effects
static uint8_t g_panelTint = 186;         // how much of a panel's white covers its frost
static float g_frostLift = 0.34f;         // how far frost itself is lightened
static std::string g_colorKey = "0";      // names these colours in the texture cache

static void setColors(uint32_t accent, const uint32_t stops[3], uint8_t panelTint, float frostLift) {
    namespace Look = ZepraBrowser::Appearance;
    kAccent = accent;
    for (int i = 0; i < 3; i++) g_stops[i] = stops[i];
    g_solid = Look::mix(Look::mix(stops[0], stops[2], 0.5f), stops[1], 0.5f);
    g_panelTint = panelTint;
    g_frostLift = frostLift;
    g_colorKey = Look::colorText(stops[0]) + Look::colorText(stops[1]) + Look::colorText(stops[2]);
}

// A little of the page's own colour in the bar, as Safari does
static bool g_pageTinted = false;
static uint32_t g_pageTint = 0;
static constexpr float kPageTintAmount = 0.2f;   // (over a black page the bar's text still reads)

static void setPageTint(bool on, uint32_t color) {
    // Steps of 8 a channel: pages of nearly one colour share a backdrop
    g_pageTinted = on;
    g_pageTint = on ? color & 0xF8F8F8 : 0;
}

/// Names the backdrop's colours for the texture cache
static std::string backdropKey() {
    return g_colorKey + (g_pageTinted ? "+" + ZepraBrowser::Appearance::colorText(g_pageTint) : std::string());
}

// -- Motion ------------------------------------------------------------------------

struct GlideValue {
    float from = 0, to = 0;
    double startMs = 0;
    float ms = 0;
    uint64_t seen = 0;   // the frame it was last asked for in
};
static std::unordered_map<std::string, GlideValue> g_glides;
static uint64_t g_frame = 1;
static double g_nowMs = 0;          // one time for the whole frame, so parts of a shape move together
static double g_movingUntilMs = 0;  // when the last glide under way lands
static int g_lastWidth = 0, g_lastHeight = 0;
static bool g_snap = false;         // this frame's targets are taken at once (the window was resized)

/// Where this frame's floating panels, menus and lists are
static std::vector<NXRender::Rect> g_panels;

/// A floating panel, menu or list of the browser covers the point
static bool overPanel(float x, float y) {
    for (const auto& r : g_panels)
        if (x >= r.x && x < r.x + r.width && y >= r.y && y < r.y + r.height) return true;
    return false;
}

/// Once a frame, before anything of the browser's own UI is laid out
static void beginFrame() {
    g_frame++;
    g_panels.clear();
    g_nowMs = steadyMs();
    g_snap = g_width != g_lastWidth || g_height != g_lastHeight;
    g_lastWidth = g_width;
    g_lastHeight = g_height;
    // Values nobody asked for lately belong to closed tabs and hidden rows
    if (g_frame % 256 == 0) {
        for (auto it = g_glides.begin(); it != g_glides.end();) {
            if (it->second.seen + 2 < g_frame) it = g_glides.erase(it);
            else ++it;
        }
    }
}

static float glideAt(const GlideValue& v, double now) {
    if (v.ms <= 0) return v.to;
    double t = (now - v.startMs) / v.ms;
    if (t >= 1) return v.to;
    if (t <= 0) return v.from;
    double rest = 1 - t;
    return v.from + (v.to - v.from) * (float)(1 - rest * rest * rest);   // fast, then settling
}

/// Puts `key` at a value at once (a tab under the pointer that drags it)
static void place(const std::string& key, float value) { g_glides[key] = {value, value, g_nowMs, 0, g_frame}; }

/// The value of `key` on its way to `target`. One not shown in the last frame
/// starts at `start` (NAN: at the target). Asking again with the same target
/// changes nothing, so layout and hit tests may both ask.
static float glide(const std::string& key, float target, float ms = 200, float start = NAN) {
    GlideValue& v = g_glides[key];
    const bool fresh = v.seen + 1 < g_frame;
    v.seen = g_frame;
    if (!g_settings.smoothMotion || g_snap) {
        place(key, target);
        return target;
    }
    if (fresh) {
        const float from = std::isnan(start) ? target : start;
        v.from = from;
        v.to = target;
        v.startMs = steadyMs();   // (an event between two frames may be the first to ask)
        v.ms = from == target ? 0 : ms;
    } else if (v.to != target) {
        v.from = glideAt(v, g_nowMs);
        v.to = target;
        v.startMs = steadyMs();
        v.ms = ms;
    }
    if (v.ms > 0) g_movingUntilMs = std::max(g_movingUntilMs, v.startMs + v.ms);
    return glideAt(v, g_nowMs);
}

struct Span {
    float at = 0, size = 0;
};

/// A highlight that moves between things and changes shape on the way: the
/// edge in front runs ahead of the one behind, so it stretches and settles.
/// `owner` is what it is on; while that stays the same both edges move alike
/// (the thing itself is moving).
static Span morph(const std::string& key, int owner, float at, float size) {
    static std::unordered_map<std::string, int> owners;
    int& last = owners[key];
    float lead = 200, trail = 200;
    if (last != owner) {
        lead = 170;
        trail = 290;
    }
    last = owner;
    auto before = g_glides.find(key + "|a");
    const bool forward = before != g_glides.end() && at > before->second.to;
    const float a = glide(key + "|a", at, forward ? trail : lead);
    const float b = glide(key + "|b", at + size, forward ? lead : trail);
    return {a, std::max(0.0f, b - a)};
}

static void placeSpan(const std::string& key, float at, float size) {
    place(key + "|a", at);
    place(key + "|b", at + size);
}

/// A glide is still under way: another frame is due
static bool moving() { return g_nowMs < g_movingUntilMs; }

// -- Shapes ------------------------------------------------------------------------

/// A one-pixel (or thicker) outline just inside a rounded box
static void outline(float x, float y, float w, float h, float r, uint32_t color, uint8_t alpha = 255, float thick = 1) {
    const float in = thick / 2;
    g_nxGpu.strokeRoundedRect(NXRender::Rect(x + in, y + in, w - thick, h - thick),
                              NXRender::Color(color).withAlpha(alpha), std::max(0.0f, std::min({r, w / 2, h / 2}) - in),
                              thick);
}

static void fade(float x, float y, float w, float h, uint32_t color, uint8_t top, uint8_t bottom) {
    g_nxGpu.fillRectGradient(NXRender::Rect(x, y, w, h), NXRender::Color(color).withAlpha(top),
                             NXRender::Color(color).withAlpha(bottom), false);
}

static void shadow(float x, float y, float w, float h, float r, float blur, float dy, uint8_t alpha) {
    ZepraBrowser::ShadowBox box;
    box.width = std::round(w);
    box.height = std::round(h);
    box.radius = r;
    ZepraBrowser::BoxShadow s;
    s.offsetY = dy;
    s.blur = blur;
    s.r = 0x35; s.g = 0x1E; s.b = 0x55;   // a violet shadow sits better on the backdrop than black
    s.a = alpha;
    gfx::boxShadow(x, y, box, s);
}

/// A piece of clear glass on the backdrop: a tab, a button, the address field.
/// `strength` 0..1 is how solid it is.
static void pane(float x, float y, float w, float h, float r, float strength) {
    if (strength <= 0.01f || w <= 0 || h <= 0) return;
    strength = std::min(1.0f, strength);
    if (!g_settings.glassEffects) {
        gfx::rrect(x, y, w, h, r, 0xFFFFFF, (uint8_t)(255 * strength));
        return;
    }
    // A thin shade under it, the clear fill, light on its upper half, a bright rim
    if (h >= 20) gfx::rrect(x, y + 1.5f, w, h, r, 0x4A2F66, (uint8_t)(20 * strength));
    gfx::rrect(x, y, w, h, r, 0xFFFFFF, (uint8_t)(176 * strength));
    if (h >= 20) gfx::rrect(x + 1, y + 1, w - 2, h * 0.5f, std::max(0.0f, r - 1), 0xFFFFFF, (uint8_t)(84 * strength));
    outline(x, y, w, h, r, 0xFFFFFF, (uint8_t)(240 * strength));
}

// -- Frost -------------------------------------------------------------------------

struct Frost {
    uint32_t texture = 0;
    int cols = 0, rows = 0;
    float lift = 0;
    std::vector<uint8_t> cells;   // the averages the texture was made from
};
static std::unordered_map<std::string, Frost> g_frost;   // one per kind of surface

/// Three passes of a small box blur over an RGB grid
static void blurCells(std::vector<float>& a, int cols, int rows) {
    static std::vector<float> b;
    b.resize(a.size());
    auto pass = [&](const std::vector<float>& in, std::vector<float>& out, int n, int lines, int step, int lineStep) {
        for (int l = 0; l < lines; l++) {
            for (int k = 0; k < n; k++) {
                for (int c = 0; c < 3; c++) {
                    float sum = 0;
                    for (int d = -2; d <= 2; d++) sum += in[(size_t)(l * lineStep + std::clamp(k + d, 0, n - 1) * step) * 3 + c];
                    out[(size_t)(l * lineStep + k * step) * 3 + c] = sum / 5;
                }
            }
        }
    };
    for (int i = 0; i < 2; i++) {
        pass(a, b, cols, rows, 1, cols);
        pass(b, a, rows, cols, cols, 1);
    }
}

/// Draws what is under the box back, frosted. False when it could not be read.
static bool frost(const std::string& key, float x, float y, float w, float h) {
    const float scale = g_width > 0 ? (float)g_nxGpu.width() / (float)g_width : 1.0f;
    const int fbw = g_nxGpu.width(), fbh = g_nxGpu.height();
    const int cell = std::max(4, (int)std::lround(8 * scale));
    // Whole cells of the window's grid, with some around the box so its edges blur too
    int c0 = std::max(0, (int)std::floor(x * scale / cell) - 3), r0 = std::max(0, (int)std::floor(y * scale / cell) - 3);
    int c1 = std::min((fbw + cell - 1) / cell, (int)std::ceil((x + w) * scale / cell) + 3);
    int r1 = std::min((fbh + cell - 1) / cell, (int)std::ceil((y + h) * scale / cell) + 3);
    const int cols = c1 - c0, rows = r1 - r0;
    if (cols <= 0 || rows <= 0) return false;
    const int px = c0 * cell, py = r0 * cell;
    const int pw = std::min(fbw, c1 * cell) - px, ph = std::min(fbh, r1 * cell) - py;
    static std::vector<uint8_t> under;
    if (pw <= 0 || ph <= 0 || !g_nxGpu.readPixels(px, fbh - py - ph, pw, ph, under)) return false;

    // The average of each cell (every other pixel of every other row is plenty)
    static std::vector<uint8_t> cells;
    cells.assign((size_t)cols * rows * 3, 0);
    for (int r = 0; r < rows; r++) {
        for (int c = 0; c < cols; c++) {
            uint32_t sum[3] = {0, 0, 0}, n = 0;
            for (int j = r * cell; j < std::min(ph, (r + 1) * cell); j += 2) {
                const uint8_t* row = &under[(size_t)(ph - 1 - j) * pw * 3];   // rows run bottom-up
                for (int i = c * cell; i < std::min(pw, (c + 1) * cell); i += 2, n++) {
                    sum[0] += row[i * 3];
                    sum[1] += row[i * 3 + 1];
                    sum[2] += row[i * 3 + 2];
                }
            }
            for (int k = 0; k < 3 && n; k++) cells[((size_t)r * cols + c) * 3 + k] = (uint8_t)(sum[k] / n);
        }
    }

    // Blurred and uploaded only when something under the box changed
    Frost& f = g_frost[key];
    if (!f.texture || f.cols != cols || f.rows != rows || f.lift != g_frostLift || f.cells != cells) {
        std::vector<float> a(cells.begin(), cells.end());
        blurCells(a, cols, rows);
        std::vector<uint8_t> rgba((size_t)cols * rows * 4, 255);
        for (size_t i = 0; i < (size_t)cols * rows; i++) {
            // A little more colour than the average has: frost looks dull without it
            const float grey = (a[i * 3] + a[i * 3 + 1] + a[i * 3 + 2]) / 3;
            // (then lightened, so a panel over a dark page is still light)
            for (int k = 0; k < 3; k++) {
                const float c = std::clamp(grey + (a[i * 3 + k] - grey) * 1.45f, 0.0f, 255.0f);
                rgba[i * 4 + k] = (uint8_t)(c + (255 - c) * g_frostLift);
            }
        }
        if (!f.texture) f.texture = g_nxGpu.createTexture(cols, rows, rgba.data());
        g_nxGpu.updateTexture(f.texture, cols, rows, rgba.data());   // (this one clamps at the edges)
        f.cols = cols;
        f.rows = rows;
        f.lift = g_frostLift;
        f.cells = cells;
    }
    if (!f.texture) return false;
    g_nxGpu.pushClip(NXRender::Rect(x, y, w, h));
    g_nxGpu.drawTexture(f.texture, NXRender::Rect(px / scale, py / scale, cols * cell / scale, rows * cell / scale));
    g_nxGpu.popClip();
    return true;
}

/// A frosted panel floating over the page. `tint` is how much of `color`
/// covers the frost (1..255; 0: as the user chose): enough that text on it
/// reads over any page.
static void panel(const std::string& key, float x, float y, float w, float h, float r, uint32_t color = 0xFDFBFF,
                  uint8_t tint = 0, bool withShadow = true) {
    if (tint == 0) tint = g_panelTint;
    x = std::round(x); y = std::round(y); w = std::round(w); h = std::round(h);
    if (w <= 0 || h <= 0) return;
    if (key != "tooltip") g_panels.push_back({x, y, w, h});   // a hint takes no clicks
    if (withShadow) {
        shadow(x, y, w, h, r, 40, 14, 54);
        shadow(x, y, w, h, r, 5, 1, 36);
    }
    if (g_settings.glassEffects) {
        const int corners = gfx::saveCorners(x, y, w, h, r);
        if (frost(key, x, y, w, h)) {
            gfx::rect(x, y, w, h, color, tint);
            fade(x, y, w, std::min(h, 96.0f), 0xFFFFFF, 120, 0);   // light falling in from above
            if (h > 80) fade(x, y + h - 40, w, 40, 0xFFFFFF, 0, 46);   // and a little back from below
            gfx::restoreCorners(corners);
        } else {
            gfx::restoreCorners(corners);
            gfx::rrect(x, y, w, h, r, color);
        }
    } else {
        gfx::rrect(x, y, w, h, r, color);
    }
    outline(x + 1, y + 1, w - 2, h - 2, std::max(0.0f, r - 1), 0xFFFFFF, 80);   // the glass's thickness
    outline(x, y, w, h, r, 0xFFFFFF, 225);
    outline(x - 1, y - 1, w + 2, h + 2, r + 1, 0x4A2F66, 26);
}

// -- The backdrop ------------------------------------------------------------------

/// The browser's own background at a point of the window: the three colours
/// from the top left to the bottom right, with two soft lights in it
static void backdropAt(float x, float y, float out[3]) {
    const float w = std::max(1.0f, (float)g_width), h = std::max(1.0f, (float)g_height);
    const float t = std::clamp(0.62f * x / w + 0.55f * y / h, 0.0f, 1.0f);
    auto part = [](uint32_t rgb, int k) { return (float)((rgb >> (16 - 8 * k)) & 0xFF); };
    const float s = t * 2;
    const int i = std::min(1, (int)s);
    const float f = s - i;
    for (int k = 0; k < 3; k++) out[k] = part(g_stops[i], k) + (part(g_stops[i + 1], k) - part(g_stops[i], k)) * f;
    auto light = [&](float cx, float cy, float radius, float r, float g, float b, float amount) {
        float d = std::hypot(x - cx, y - cy) / radius;
        if (d >= 1) return;
        float a = (1 - d) * (1 - d) * amount;
        out[0] += (r - out[0]) * a;
        out[1] += (g - out[1]) * a;
        out[2] += (b - out[2]) * a;
    };
    light(w * 0.34f, -30, 460, 255, 255, 255, 0.8f);
    light(0, h * 0.62f, 380, part(g_stops[2], 0) * 0.94f, part(g_stops[2], 1) * 0.94f, part(g_stops[2], 2), 0.7f);
    if (g_pageTinted) {
        for (int k = 0; k < 3; k++) out[k] += (part(g_pageTint, k) - out[k]) * kPageTintAmount;
    }
}

static uint32_t backdropColor(float x, float y) {
    float c[3];
    backdropAt(x, y, c);
    return ((uint32_t)c[0] << 16) | ((uint32_t)c[1] << 8) | (uint32_t)c[2];
}

/// The backdrop over part of the window. Bar and sidebar draw theirs from the
/// same picture, so they meet without a seam.
static void backdrop(const std::string& name, float x, float y, float w, float h) {
    if (w <= 0 || h <= 0) return;
    if (!g_settings.glassEffects) {
        gfx::rect(x, y, w, h, g_solid);
        return;
    }
    const int step = 8;
    const int pw = std::max(2, (int)std::ceil(w / step)), ph = std::max(2, (int)std::ceil(h / step));
    const std::string key = "backdrop|" + name + "|" + std::to_string(g_width) + "x" + std::to_string(g_height) + "|" +
                            std::to_string((int)w) + "x" + std::to_string((int)h) + "|" + backdropKey();
    // Texel centres sit half a texel in, where a linear filter samples them
    gfx::cachedRaster(key, pw, ph, NXRender::Rect(x, y, w, h), [&](std::vector<uint8_t>& rgba) {
        rgba.assign((size_t)pw * ph * 4, 255);
        for (int j = 0; j < ph; j++) {
            for (int i = 0; i < pw; i++) {
                float c[3];
                backdropAt(x + (i + 0.5f) * w / pw, y + (j + 0.5f) * h / ph, c);
                for (int k = 0; k < 3; k++) rgba[((size_t)j * pw + i) * 4 + k] = (uint8_t)std::clamp(c[k], 0.0f, 255.0f);
            }
        }
        return true;
    });
}

/// Rounds the page's top left corner: the backdrop over what lies outside the
/// curve whose square starts at (x, y)
static void pageCorner(float x, float y, float r) {
    const int n = (int)std::ceil(r);
    const std::string key = "corner|" + std::to_string((int)x) + "," + std::to_string((int)y) + "|" + std::to_string(n) +
                            "|" + std::to_string(g_width) + "x" + std::to_string(g_height) + (g_settings.glassEffects ? "g|" + backdropKey() : "s|" + g_colorKey);
    gfx::cachedRaster(key, n, n, NXRender::Rect(x, y, (float)n, (float)n), [&](std::vector<uint8_t>& rgba) {
        rgba.assign((size_t)n * n * 4, 0);
        for (int j = 0; j < n; j++) {
            for (int i = 0; i < n; i++) {
                const uint32_t c = g_settings.glassEffects ? backdropColor(x + i + 0.5f, y + j + 0.5f) : g_solid;
                uint8_t* p = &rgba[((size_t)j * n + i) * 4];
                p[0] = (c >> 16) & 0xFF;
                p[1] = (c >> 8) & 0xFF;
                p[2] = c & 0xFF;
                p[3] = (uint8_t)std::lround(std::clamp(std::hypot(r - i - 0.5f, r - j - 0.5f) - r + 0.5f, 0.0f, 1.0f) * 255);
            }
        }
        return true;
    });
}

} // namespace Glass
