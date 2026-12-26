// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * text_decoration.cpp - text-decoration geometry (see text_decoration.h)
 */

#include "text_decoration.h"

#include <algorithm>
#include <cmath>

namespace ZepraBrowser {

std::vector<DecorationStroke> decorationStrokes(const TextDecorationLines& d, uint8_t line, float ascent) {
    const float raw = std::max(1.0f, d.thickness), t = std::floor(raw);
    const bool wavy = d.style == TextDecorationLines::Wavy, twice = d.style == TextDecorationLines::Double;
    std::vector<DecorationStroke> out;
    if (line == TextDecorationLines::Underline) {
        const float y = d.hasOffset ? std::round(d.offset) : std::max(1.0f, std::ceil(raw / 2));
        if (wavy) return {{y + raw + 1.5f, raw}};
        out.push_back({y, t});
        if (twice) out.push_back({y + std::round(raw + 1), t});
    } else if (line == TextDecorationLines::Overline) {
        // It grows away from the text
        if (wavy) return {{-ascent - raw - 1.5f, raw}};
        out.push_back({1 - ascent - t, t});
        if (twice) out.push_back({1 - ascent - t - std::round(raw + 1), t});
    } else {
        const float y = std::round(-ascent / 3 - t / 2);
        if (wavy) return {{y + t / 2, raw}};
        out.push_back({y, t});
        if (twice) out.push_back({y + std::floor(raw + 1), t});
    }
    return out;
}

std::vector<std::pair<float, float>> decorationMarks(uint8_t style, float t, float length) {
    std::vector<std::pair<float, float>> marks;
    if (length <= 0 || t <= 0) return marks;
    const bool dotted = style == TextDecorationLines::Dotted;
    const float mark = dotted ? t : t < 3 ? 3 * t : 2 * t;
    const float gap = dotted ? t : t < 3 ? 2 * t : t;
    // The number of marks whose gaps come closest to the wanted one
    const int few = std::max(1, (int)std::floor((length + gap) / (mark + gap)));
    auto gapFor = [&](int n) { return (length - (float)n * mark) / (float)(n - 1); };
    int count = few;
    if (few > 1) {
        const float wide = gapFor(few), narrow = gapFor(few + 1);
        if (narrow > 0 && std::fabs(narrow - gap) < std::fabs(wide - gap)) count = few + 1;
    }
    const float used = count > 1 ? gapFor(count) : 0;
    for (int i = 0; i < count; i++) {
        const float from = (float)i * (mark + used);
        marks.emplace_back(from, std::min(length, from + mark));
    }
    return marks;
}

// A wave is cubic Bézier curves, one per wavelength of 2 * step, with both
// control points at the middle of it, `reach` under and over the axis
static float waveReach(float t) { return 0.5f + std::floor(3 * t + 0.5f); }
static float waveStep(float t) { return 0.5f + std::floor(2 * t + 0.5f); }

float waveExtent(float t) { return waveReach(t) * std::sqrt(3.0f) / 6.0f + t / 2; }

bool rasterizeWave(float t, uint32_t color, uint8_t alpha, int width, int height, std::vector<uint8_t>& rgba) {
    if (width <= 0 || height <= 0 || t <= 0) return false;
    const float step = waveStep(t), reach = waveReach(t), middle = (float)height / 2;
    // One wavelength and a little on both sides, as points close together
    std::vector<std::pair<float, float>> curve;
    for (int wave = -1; wave <= 1; wave++) {
        for (int i = 0; i < 48; i++) {
            const float s = (float)i / 48, u = 1 - s;
            curve.emplace_back(2 * step * (float)wave + 3 * u * u * s * step + 3 * u * s * s * step + 2 * step * s * s * s,
                               3 * u * u * s * reach - 3 * u * s * s * reach);
        }
    }
    const int period = std::max(1, (int)std::lround(2 * step));
    std::vector<uint8_t> tile((size_t)period * height);
    for (int y = 0; y < height; y++) {
        for (int x = 0; x < period; x++) {
            const float px = (float)x + 0.5f, py = (float)y + 0.5f - middle;
            float nearest = 1e9f;
            for (size_t i = 0; i + 1 < curve.size(); i++) {
                const float ax = curve[i].first, ay = curve[i].second;
                const float dx = curve[i + 1].first - ax, dy = curve[i + 1].second - ay;
                const float along = std::clamp(((px - ax) * dx + (py - ay) * dy) / (dx * dx + dy * dy), 0.0f, 1.0f);
                nearest = std::min(nearest, std::hypot(px - ax - along * dx, py - ay - along * dy));
            }
            tile[(size_t)y * period + x] =
                (uint8_t)std::lround(std::clamp(t / 2 - nearest + 0.5f, 0.0f, 1.0f) * alpha);
        }
    }
    rgba.resize((size_t)width * height * 4);
    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x++) {
            uint8_t* o = &rgba[((size_t)y * width + x) * 4];
            o[0] = (uint8_t)(color >> 16);
            o[1] = (uint8_t)(color >> 8);
            o[2] = (uint8_t)color;
            o[3] = tile[(size_t)y * period + x % period];
        }
    }
    return true;
}

}  // namespace ZepraBrowser
