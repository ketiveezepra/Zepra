// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#include "page_selection.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>

namespace ZepraBrowser::Selection {

static bool isBlockLike(LayoutType t) {
    return t != LayoutType::Inline && t != LayoutType::Text;
}

static size_t nextBoundary(const std::string& s, size_t i) {
    if (i >= s.size()) return s.size();
    unsigned char lead = (unsigned char)s[i];
    size_t n = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
    return std::min(s.size(), i + n);
}

// `newlines`: the preserved ones since the last run
static void collect(const LayoutBox& box, const LayoutBox* block, const WidthFn& width, std::vector<Run>& out,
                    int& newlines) {
    if (box.type == LayoutType::None || box.opacity <= 0.001f) return;
    if (isBlockLike(box.type)) block = &box;
    bool paintsText = !box.text.empty() && !box.isMarker && !box.isInput && !box.isSelect && !box.visibilityHidden &&
                      !box.textFillTransparent && box.colorAlpha > 0 &&
                      (box.type == LayoutType::Text || box.type == LayoutType::Inline ||
                       box.type == LayoutType::Block || box.type == LayoutType::InlineBlock ||
                       box.type == LayoutType::FlexItem);
    if (paintsText) {
        float lineH = box.lineBoxHeight();
        if (!box.textLines.empty()) {
            size_t from = 0;
            auto countTo = [&](size_t end) {
                for (; from < end && from < box.text.size(); from++) newlines += box.text[from] == '\n';
            };
            for (const auto& tl : box.textLines) {
                if (tl.length == 0 || tl.start >= box.text.size()) continue;
                Run r;
                r.spaceBefore = from > 0 && box.text.find(' ', from) < tl.start;
                countTo(tl.start);
                from = tl.start + tl.length;
                r.newlines = newlines;
                newlines = 0;
                r.box = &box;
                r.block = block;
                r.text = box.text.substr(tl.start, tl.length);
                r.x = box.screenX + tl.x;
                r.y = box.screenY + tl.y;
                r.w = tl.width;
                r.wordSpacing = tl.wordSpacing;
                r.h = lineH;
                r.fontSize = box.fontSize;
                out.push_back(std::move(r));
            }
            countTo(box.text.size());
        } else {
            // One line at the box's content edge (as the painter places it)
            Run r;
            r.newlines = newlines;
            newlines = 0;
            r.box = &box;
            r.block = block;
            r.text = box.text;
            r.w = width ? width(box.text, box.fontSize, &box) : box.text.size() * box.fontSize * 0.5f;
            r.x = box.screenX + box.paddingLeft;
            if (box.textAlign == 1) r.x = box.screenX + (box.width - r.w) / 2.0f;
            else if (box.textAlign == 2) r.x = box.screenX + box.width - box.paddingRight - r.w;
            r.y = box.screenY + box.paddingTop;
            r.h = lineH;
            r.fontSize = box.fontSize;
            out.push_back(std::move(r));
        }
    }
    for (const auto& child : box.children) collect(child, block, width, out, newlines);
}

std::vector<Run> collectRuns(const LayoutBox& root, const WidthFn& width) {
    std::vector<Run> runs;
    int newlines = 0;
    collect(root, &root, width, runs, newlines);
    return runs;
}

static float measure(const Run& run, size_t n, const WidthFn& width) {
    if (n == 0) return 0;
    std::string prefix = run.text.substr(0, n);
    float spaces = run.wordSpacing > 0 ? run.wordSpacing * std::count(prefix.begin(), prefix.end(), ' ') : 0;
    return spaces + (width ? width(prefix, run.fontSize, run.box) : prefix.size() * run.fontSize * 0.5f);
}

float xAtOffset(const Run& run, size_t offset, const WidthFn& width) {
    return run.x + measure(run, std::min(offset, run.text.size()), width);
}

size_t offsetAtX(const Run& run, float x, const WidthFn& width) {
    if (x <= run.x) return 0;
    float prev = 0;
    size_t i = 0;
    while (i < run.text.size()) {
        size_t next = nextBoundary(run.text, i);
        float w = measure(run, next, width);
        if (run.x + w >= x) return (x - (run.x + prev) < (run.x + w) - x) ? i : next;
        prev = w;
        i = next;
    }
    return run.text.size();
}

Point hitTest(const std::vector<Run>& runs, float x, float y, const WidthFn& width) {
    if (runs.empty()) return {};
    // A line that holds y: the run on it nearest to x
    int best = -1;
    float bestDx = std::numeric_limits<float>::max();
    for (size_t i = 0; i < runs.size(); i++) {
        const Run& r = runs[i];
        if (y < r.y || y >= r.y + r.h) continue;
        float dx = x < r.x ? r.x - x : x > r.x + r.w ? x - (r.x + r.w) : 0;
        if (dx < bestDx) {
            bestDx = dx;
            best = (int)i;
        }
    }
    if (best >= 0) return {best, offsetAtX(runs[best], x, width)};
    // Between lines: the nearest line by height; below it means its end,
    // above it means its start
    float bestDy = std::numeric_limits<float>::max();
    for (size_t i = 0; i < runs.size(); i++) {
        const Run& r = runs[i];
        float dy = y < r.y ? r.y - y : y - (r.y + r.h);
        float dx = x < r.x ? r.x - x : x > r.x + r.w ? x - (r.x + r.w) : 0;
        float score = dy * 4 + dx;   // lines first, then the nearest along the line
        if (score < bestDy) {
            bestDy = score;
            best = (int)i;
        }
    }
    const Run& r = runs[best];
    return {best, y < r.y ? 0 : r.text.size()};
}

static bool isWordByte(unsigned char c) { return c >= 0x80 || std::isalnum(c) || c == '_'; }

std::pair<size_t, size_t> wordAt(const std::string& text, size_t offset) {
    offset = std::min(offset, text.size());
    size_t start = offset, end = offset;
    bool on = end < text.size() && isWordByte((unsigned char)text[end]);
    bool after = start > 0 && isWordByte((unsigned char)text[start - 1]);
    if (!on && !after) return {offset, nextBoundary(text, offset)};   // a space or a mark: just it
    while (start > 0 && isWordByte((unsigned char)text[start - 1])) start--;
    while (end < text.size() && isWordByte((unsigned char)text[end])) end++;
    return {start, end};
}

std::pair<size_t, size_t> lineAt(const std::string& text, size_t offset) {
    offset = std::min(offset, text.size());
    size_t before = offset > 0 ? text.rfind('\n', offset - 1) : std::string::npos;
    size_t start = before == std::string::npos ? 0 : before + 1;
    return {start, std::min(text.find('\n', offset), text.size())};
}

std::string textBetween(const std::vector<Run>& runs, Point a, Point b) {
    if (!a.valid() || !b.valid()) return "";
    if (b < a) std::swap(a, b);
    std::string out;
    for (int i = a.run; i <= b.run && i < (int)runs.size(); i++) {
        const Run& r = runs[i];
        size_t from = i == a.run ? std::min(a.offset, r.text.size()) : 0;
        size_t to = i == b.run ? std::min(b.offset, r.text.size()) : r.text.size();
        if (i > a.run) {
            const Run& prev = runs[i - 1];
            bool sameLine = std::fabs(r.y - prev.y) < std::min(r.h, prev.h) * 0.5f;
            if (!sameLine && (r.block != prev.block || r.newlines > 0)) {
                while (!out.empty() && out.back() == ' ') out.pop_back();
                out.append(static_cast<size_t>(r.block == prev.block ? r.newlines : 1), '\n');
            } else if (!out.empty() && out.back() != ' ' && out.back() != '\n' && from < to &&
                       r.text[from] != ' ' && (!sameLine || r.spaceBefore || r.x > prev.x + prev.w + 0.5f)) {
                out += ' ';   // a wrapped line, or a gap between boxes on one line
            }
        }
        if (to > from) out += r.text.substr(from, to - from);
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '\n')) out.pop_back();
    return out;
}

std::vector<Rect> highlightRects(const std::vector<Run>& runs, Point a, Point b, const WidthFn& width) {
    std::vector<Rect> rects;
    if (!a.valid() || !b.valid() || a == b) return rects;
    if (b < a) std::swap(a, b);
    for (int i = a.run; i <= b.run && i < (int)runs.size(); i++) {
        const Run& r = runs[i];
        size_t from = i == a.run ? a.offset : 0;
        size_t to = i == b.run ? b.offset : r.text.size();
        if (to <= from) continue;
        float x1 = xAtOffset(r, from, width), x2 = xAtOffset(r, to, width);
        rects.push_back({x1, r.y, x2 - x1, r.h});
    }
    return rects;
}

Point startOf(const std::vector<Run>& runs) { return runs.empty() ? Point{} : Point{0, 0}; }

Point endOf(const std::vector<Run>& runs) {
    return runs.empty() ? Point{} : Point{(int)runs.size() - 1, runs.back().text.size()};
}

}  // namespace ZepraBrowser::Selection
