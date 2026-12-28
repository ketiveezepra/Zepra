// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file border_raster.cpp
 * @brief Borders drawn on the CPU (border_raster.h)
 */

#include "browser/border_raster.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>

namespace ZepraBrowser {

namespace {

constexpr float kPi = 3.14159265f;

// Whether (x, y) is in the box with those corners, inset by `inset` on each side
bool insideRounded(const BorderSpec& s, const float inset[4], float x, float y) {
    const float left = inset[3], top = inset[0], right = s.width - inset[1], bottom = s.height - inset[2];
    if (x < left || y < top || x >= right || y >= bottom) return false;
    auto corner = [](float dx, float dy, float rx, float ry) {
        // dx, dy: from the corner's vertex into the box
        if (rx <= 0 || ry <= 0 || dx >= rx || dy >= ry) return true;
        const float u = (rx - dx) / rx, v = (ry - dy) / ry;
        return u * u + v * v <= 1.0f;
    };
    return corner(x - left, y - top, s.radiusX[0] - inset[3], s.radiusY[0] - inset[0]) &&
           corner(right - x, y - top, s.radiusX[1] - inset[1], s.radiusY[1] - inset[0]) &&
           corner(right - x, bottom - y, s.radiusX[2] - inset[1], s.radiusY[2] - inset[2]) &&
           corner(x - left, bottom - y, s.radiusX[3] - inset[3], s.radiusY[3] - inset[2]);
}

// The side a point of the border belongs to; -1 when no side has a width
int sideOf(const BorderSpec& s, float x, float y) {
    const float depth[4] = {y, s.width - x, s.height - y, x};
    int side = -1;
    float least = std::numeric_limits<float>::max();
    for (int i = 0; i < 4; i++) {
        if (s.widths[i] <= 0) continue;
        const float ratio = depth[i] / s.widths[i];
        if (ratio < least) {
            least = ratio;
            side = i;
        }
    }
    return side;
}

int styleOf(const BorderSpec& s, int side) {
    const int style = s.styles[side];
    const float width = s.widths[side];
    // Too thin for their lines
    if (style == BorderSpec::Double && width < 3) return BorderSpec::Solid;
    if ((style == BorderSpec::Groove || style == BorderSpec::Ridge) && width <= 1)
        return style == BorderSpec::Groove ? BorderSpec::Inset : BorderSpec::Outset;
    return style < BorderSpec::Solid || style > BorderSpec::Outset ? static_cast<int>(BorderSpec::Solid) : style;
}

// Where the space between the two lines of a double border starts and ends
void doubleStripes(float width, float& outer, float& inner) {
    outer = std::floor(width / 3);
    inner = std::floor(width * 2 / 3);
    const int whole = static_cast<int>(width);
    if (whole % 3 == 2) outer += 1;
    if (whole % 3 == 1) inner += 1;
}

// The colour of a side's outer (or only) and inner half
uint32_t sideColor(const BorderSpec& s, int side, int style, bool innerHalf) {
    const bool topLeft = side == 0 || side == 3;
    switch (style) {
        case BorderSpec::Inset: return borderShade(s.colors[side], topLeft);
        case BorderSpec::Outset: return borderShade(s.colors[side], !topLeft);
        case BorderSpec::Groove: return borderShade(s.colors[side], topLeft != innerHalf);
        case BorderSpec::Ridge: return borderShade(s.colors[side], topLeft == innerHalf);
        default: return s.colors[side];
    }
}

// The middle line of the border, clockwise from the lower end of the left
// side, with the distance along it: what dashes and dots are laid out on
struct CentreLine {
    float inset[4];
    float radiusX[4], radiusY[4];   // of the line's corners
    float start[4];                 // where each straight side starts, in side order
    float arcStart[4];              // where each corner's arc starts
    std::vector<float> arc[4];      // length along the arc per step of its angle
    float total = 0;

    static constexpr int kSteps = 32;

    explicit CentreLine(const BorderSpec& s) {
        for (int i = 0; i < 4; i++) inset[i] = s.widths[i] / 2;
        const int across[4] = {3, 1, 1, 3}, down[4] = {0, 0, 2, 2};
        for (int i = 0; i < 4; i++) {
            radiusX[i] = std::max(0.0f, s.radiusX[i] - inset[across[i]]);
            radiusY[i] = std::max(0.0f, s.radiusY[i] - inset[down[i]]);
            if (radiusX[i] <= 0 || radiusY[i] <= 0) radiusX[i] = radiusY[i] = 0;
            arc[i].assign(kSteps + 1, 0.0f);
            for (int k = 1; k <= kSteps; k++) {
                const float a = kPi / 2 * (k - 1) / kSteps, b = kPi / 2 * k / kSteps;
                // (the ends of an arc follow each other clockwise: at the
                // top-left and bottom-right corners it starts on a vertical side)
                const float rx = i % 2 == 0 ? radiusX[i] : radiusY[i], ry = i % 2 == 0 ? radiusY[i] : radiusX[i];
                arc[i][k] = arc[i][k - 1] + std::hypot(rx * (std::cos(b) - std::cos(a)), ry * (std::sin(b) - std::sin(a)));
            }
        }
        const float w = s.width - inset[1] - inset[3], h = s.height - inset[0] - inset[2];
        float at = 0;
        start[3] = at;
        at += std::max(0.0f, h - radiusY[3] - radiusY[0]);
        arcStart[0] = at;
        at += arc[0][kSteps];
        start[0] = at;
        at += std::max(0.0f, w - radiusX[0] - radiusX[1]);
        arcStart[1] = at;
        at += arc[1][kSteps];
        start[1] = at;
        at += std::max(0.0f, h - radiusY[1] - radiusY[2]);
        arcStart[2] = at;
        at += arc[2][kSteps];
        start[2] = at;
        at += std::max(0.0f, w - radiusX[2] - radiusX[3]);
        arcStart[3] = at;
        at += arc[3][kSteps];
        total = at;
    }

    // The distance along the line of the point nearest to (x, y), and how
    // far the point is off the line
    float along(const BorderSpec& s, float x, float y, float& off) const {
        const float l = inset[3], t = inset[0], r = s.width - inset[1], b = s.height - inset[2];
        const float cx[4] = {l + radiusX[0], r - radiusX[1], r - radiusX[2], l + radiusX[3]};
        const float cy[4] = {t + radiusY[0], t + radiusY[1], b - radiusY[2], b - radiusY[3]};
        const float sx[4] = {-1, 1, 1, -1}, sy[4] = {-1, -1, 1, 1};
        for (int i = 0; i < 4; i++) {
            const float dx = (x - cx[i]) * sx[i], dy = (y - cy[i]) * sy[i];
            if (dx < 0 || dy < 0 || radiusX[i] <= 0) continue;
            // The angle from where the arc starts
            const float a = std::atan2(dy / radiusY[i], dx / radiusX[i]);
            const float turn = i % 2 == 0 ? a : kPi / 2 - a;
            const float step = std::clamp(turn / (kPi / 2), 0.0f, 1.0f) * kSteps;
            const int k = std::min(kSteps - 1, static_cast<int>(step));
            const float px = radiusX[i] * std::cos(a), py = radiusY[i] * std::sin(a);
            off = std::hypot(dx - px, dy - py);
            return arcStart[i] + arc[i][k] + (arc[i][k + 1] - arc[i][k]) * (step - k);
        }
        const float toLeft = std::fabs(x - l), toTop = std::fabs(y - t), toRight = std::fabs(x - r), toBottom = std::fabs(y - b);
        const float least = std::min({toLeft, toTop, toRight, toBottom});
        off = least;
        if (least == toTop) return start[0] + (x - cx[0]);
        if (least == toRight) return start[1] + (y - cy[1]);
        if (least == toBottom) return start[2] + (cx[2] - x);
        return start[3] + (cy[3] - y);
    }
};

}  // namespace

bool BorderSpec::rounded() const {
    for (int i = 0; i < 4; i++) {
        if (radiusX[i] > 0 && radiusY[i] > 0) return true;
    }
    return false;
}

uint32_t borderShade(uint32_t color, bool dark) {
    auto scaled = [](uint32_t c, float by) {
        const float r = ((c >> 16) & 0xFF) / 255.0f, g = ((c >> 8) & 0xFF) / 255.0f, b = (c & 0xFF) / 255.0f;
        const float most = std::max({r, g, b});
        if (most <= 0) return by > 0 ? 0x545454u : 0u;
        const float k = std::clamp(most + by, 0.0f, 1.0f) / most;
        auto part = [k](float v) { return static_cast<uint32_t>(std::lrint(std::clamp(v * k, 0.0f, 1.0f) * 255)); };   // (half to even)
        return part(r) << 16 | part(g) << 8 | part(b);
    };
    auto distance = [](uint32_t c, uint32_t from) {
        const int r = static_cast<int>((c >> 16) & 0xFF) - static_cast<int>((from >> 16) & 0xFF);
        const int g = static_cast<int>((c >> 8) & 0xFF) - static_cast<int>((from >> 8) & 0xFF);
        const int b = static_cast<int>(c & 0xFF) - static_cast<int>(from & 0xFF);
        return r * r + g * g + b * b;
    };
    // A colour with no room to get darker is made lighter instead, on both
    // sides; one nearly white stays as the light side
    if (distance(color, 0) <= distance(0x202020, 0)) {
        const uint32_t lighter = scaled(color, 0.33f);
        return dark ? lighter : scaled(lighter, 0.33f);
    }
    if (dark) return scaled(color, -0.33f);
    return distance(color, 0xFFFFFF) > distance(0xEBEBEB, 0xFFFFFF) ? scaled(color, 0.33f) : color;
}

void dashLengths(float thickness, float& dash, float& gap) {
    dash = thickness * (thickness >= 3 ? 2.0f : 3.0f);
    gap = thickness * (thickness >= 3 ? 1.0f : 2.0f);
}

void fitDashes(float length, bool closed, float dash, float& gap) {
    if (!(dash + gap > 0) || !(length > 0)) return;
    const float available = closed ? length : length + gap;
    const float fewest = std::floor(available / (dash + gap)), most = fewest + 1;
    const float fewGaps = closed ? fewest : fewest - 1, moreGaps = closed ? most : most - 1;
    const float wide = fewGaps > 0 ? (length - fewest * dash) / fewGaps : 0;
    const float narrow = moreGaps > 0 ? (length - most * dash) / moreGaps : 0;
    if (narrow <= 0 && wide <= 0) return;  // one dash
    gap = narrow <= 0 || (wide > 0 && std::fabs(wide - gap) < std::fabs(narrow - gap)) ? wide : narrow;
}

void borderBands(const BorderSpec& spec, int side, float from, float to, std::vector<BorderBand>& out) {
    const float width = spec.widths[side];
    if (width <= 0 || to <= from || spec.alphas[side] == 0) return;
    const int style = styleOf(spec, side);
    auto band = [&](float begin, float end, uint32_t color) {
        if (end <= begin) return;
        BorderBand b;
        b.color = color;
        b.alpha = spec.alphas[side];
        if (side == 0 || side == 2) {
            b.x = from;
            b.width = to - from;
            b.y = side == 0 ? begin : spec.height - end;
            b.height = end - begin;
        } else {
            b.y = from;
            b.height = to - from;
            b.x = side == 3 ? begin : spec.width - end;
            b.width = end - begin;
        }
        out.push_back(b);
    };
    if (style == BorderSpec::Double) {
        float outer, inner;
        doubleStripes(width, outer, inner);
        band(0, outer, spec.colors[side]);
        band(inner, width, spec.colors[side]);
    } else if (style == BorderSpec::Groove || style == BorderSpec::Ridge) {
        const float half = std::ceil(width / 2);
        band(0, half, sideColor(spec, side, style, false));
        band(half, width, sideColor(spec, side, style, true));
    } else if (style != BorderSpec::Dashed && style != BorderSpec::Dotted) {
        band(0, width, sideColor(spec, side, style, false));
    }
}

bool rasterizeBorder(const BorderSpec& spec, int x0, int y0, int width, int height, float opacity,
                     std::vector<uint8_t>& rgba) {
    if (width <= 0 || height <= 0 || spec.width <= 0 || spec.height <= 0) return false;
    // Each side: its style, its lines (double, and the halves of groove and
    // ridge, as insets of the border box) and dashes
    int style[4];
    float outerLine[4], innerLine[4], half[4];
    float dash[4] = {0, 0, 0, 0}, gap[4] = {0, 0, 0, 0};
    bool lines = false, halves = false, dashes = false;
    const CentreLine centre(spec);
    for (int i = 0; i < 4; i++) {
        style[i] = styleOf(spec, i);
        doubleStripes(spec.widths[i], outerLine[i], innerLine[i]);
        half[i] = std::ceil(spec.widths[i] / 2);
        if (spec.widths[i] <= 0) continue;
        lines = lines || style[i] == BorderSpec::Double;
        halves = halves || style[i] == BorderSpec::Groove || style[i] == BorderSpec::Ridge;
        if (style[i] == BorderSpec::Dashed) {
            dashLengths(spec.widths[i], dash[i], gap[i]);
            fitDashes(centre.total, true, dash[i], gap[i]);
            dashes = true;
        } else if (style[i] == BorderSpec::Dotted) {
            dash[i] = gap[i] = spec.widths[i];
            fitDashes(centre.total, true, dash[i], gap[i]);
            dashes = true;
        }
    }
    const float none[4] = {0, 0, 0, 0};
    // Where the padding box is along a line across it, at height y in it: no
    // border reaches there
    const float clearTop = spec.widths[0], clearBottom = spec.height - spec.widths[2];
    auto clearSpan = [&](float y, float& from, float& to) {
        auto cut = [](float dy, float rx, float ry) {   // dy: from the corner's vertex
            if (rx <= 0 || ry <= 0 || dy >= ry) return 0.0f;
            const float v = (ry - dy) / ry;
            return rx * (1 - std::sqrt(std::max(0.0f, 1 - v * v)));
        };
        const float down = y - clearTop, up = clearBottom - y;
        from = spec.widths[3] + std::max(cut(down, spec.radiusX[0] - spec.widths[3], spec.radiusY[0] - spec.widths[0]),
                                         cut(up, spec.radiusX[3] - spec.widths[3], spec.radiusY[3] - spec.widths[2]));
        to = spec.width - spec.widths[1] - std::max(cut(down, spec.radiusX[1] - spec.widths[1], spec.radiusY[1] - spec.widths[0]),
                                                    cut(up, spec.radiusX[2] - spec.widths[1], spec.radiusY[2] - spec.widths[2]));
    };

    constexpr int kSub = 4;
    rgba.assign(static_cast<size_t>(width) * height * 4, 0);
    bool any = false;
    for (int j = 0; j < height; j++) {
        const float top = static_cast<float>(y0 + j);
        // (the padding box is convex: a pixel with its corners in it is in it)
        float clearLeft = 0, clearRight = -1;
        if (top >= clearTop && top + 1 <= clearBottom) {
            float from, to;
            clearSpan(top, clearLeft, clearRight);
            clearSpan(top + 1, from, to);
            clearLeft = std::max(clearLeft, from) + 0.001f;
            clearRight = std::min(clearRight, to) - 0.001f;
        }
        for (int i = 0; i < width; i++) {
            const float left = static_cast<float>(x0 + i);
            if (left >= clearLeft && left + 1 <= clearRight) {
                // On to where the right side starts
                i = std::max(i, static_cast<int>(clearRight) - x0 - 1);
                continue;
            }
            float r = 0, g = 0, b = 0, a = 0;  // premultiplied
            for (int sample = 0; sample < kSub * kSub; sample++) {
                const float x = left + (sample % kSub + 0.5f) / kSub, y = top + (sample / kSub + 0.5f) / kSub;
                if (!insideRounded(spec, none, x, y) || insideRounded(spec, spec.widths, x, y)) continue;
                const int side = sideOf(spec, x, y);
                if (side < 0 || spec.alphas[side] == 0) continue;
                bool innerHalf = false;
                if (lines && style[side] == BorderSpec::Double) {
                    if (insideRounded(spec, outerLine, x, y) && !insideRounded(spec, innerLine, x, y)) continue;
                } else if (halves && (style[side] == BorderSpec::Groove || style[side] == BorderSpec::Ridge)) {
                    innerHalf = insideRounded(spec, half, x, y);
                } else if (dashes && dash[side] > 0) {
                    float off = 0;
                    const float at = centre.along(spec, x, y, off), period = dash[side] + gap[side];
                    if (style[side] == BorderSpec::Dashed) {
                        if (at - std::floor(at / period) * period >= dash[side]) continue;
                    } else {
                        const float from = at - std::round(at / period) * period, radius = spec.widths[side] / 2;
                        if (from * from + off * off > radius * radius) continue;
                    }
                }
                const uint32_t color = sideColor(spec, side, style[side], innerHalf);
                const float alpha = spec.alphas[side] / 255.0f;
                r += ((color >> 16) & 0xFF) * alpha;
                g += ((color >> 8) & 0xFF) * alpha;
                b += (color & 0xFF) * alpha;
                a += alpha;
            }
            if (a <= 0) continue;
            uint8_t* p = &rgba[(static_cast<size_t>(j) * width + i) * 4];
            p[0] = static_cast<uint8_t>(std::lround(r / a));
            p[1] = static_cast<uint8_t>(std::lround(g / a));
            p[2] = static_cast<uint8_t>(std::lround(b / a));
            p[3] = static_cast<uint8_t>(std::lround(a / (kSub * kSub) * std::clamp(opacity, 0.0f, 1.0f) * 255));
            any = true;
        }
    }
    return any;
}

std::string borderKey(const BorderSpec& s, int x, int y, int width, int height, float opacity) {
    // Where the tile is matters by the edge it is measured from: tiles of
    // the same corner of boxes of other sizes are alike
    bool dashed = false;
    for (int i = 0; i < 4; i++)
        dashed = dashed || (s.widths[i] > 0 && (s.styles[i] == BorderSpec::Dashed || s.styles[i] == BorderSpec::Dotted));
    const bool whole = dashed || (x == 0 && y == 0 && width >= s.width && height >= s.height);
    char part[160];
    if (whole) {
        std::snprintf(part, sizeof part, "border|%d,%d,%dx%d|%.2fx%.2f|%.3f", x, y, width, height, s.width, s.height, opacity);
    } else {
        std::snprintf(part, sizeof part, "border|%c%d%c%d,%dx%d|%.3f", x == 0 ? 'l' : 'r',
                      x == 0 ? 0 : static_cast<int>(std::lround(s.width)) - x, y == 0 ? 't' : 'b',
                      y == 0 ? 0 : static_cast<int>(std::lround(s.height)) - y, width, height, opacity);
    }
    std::string key = part;
    for (int i = 0; i < 4; i++) {
        std::snprintf(part, sizeof part, "|%.2f,%d,%06x%02x,%.2f,%.2f", s.widths[i], s.styles[i], s.colors[i], s.alphas[i],
                      s.radiusX[i], s.radiusY[i]);
        key += part;
    }
    return key;
}

float roundedRectCoverage(float x, float y, float width, float height, const float radiusX[4], const float radiusY[4],
                          float scale) {
    // How far inside the nearest edge the point is
    float depth = std::min({x, y, width - x, height - y});
    int corner = -1;
    float dx = 0, dy = 0;
    if (x < radiusX[0] && y < radiusY[0]) { corner = 0; dx = radiusX[0] - x; dy = radiusY[0] - y; }
    else if (x > width - radiusX[1] && y < radiusY[1]) { corner = 1; dx = x - width + radiusX[1]; dy = radiusY[1] - y; }
    else if (x > width - radiusX[2] && y > height - radiusY[2]) { corner = 2; dx = x - width + radiusX[2]; dy = y - height + radiusY[2]; }
    else if (x < radiusX[3] && y > height - radiusY[3]) { corner = 3; dx = radiusX[3] - x; dy = y - height + radiusY[3]; }
    if (corner >= 0 && radiusX[corner] > 0 && radiusY[corner] > 0) {
        // The distance to the ellipse, to first order (exact for a circle)
        const float rx = radiusX[corner], ry = radiusY[corner];
        const float k = std::hypot(dx / rx, dy / ry), slope = std::hypot(dx / (rx * rx), dy / (ry * ry));
        depth = slope > 0 ? (1 - k) * k / slope : std::min(rx, ry);
    }
    return std::clamp(depth * scale + 0.5f, 0.0f, 1.0f);
}

} // namespace ZepraBrowser
