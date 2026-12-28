// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * clip_path.cpp - see clip_path.h
 */

#include "clip_path.h"
#include "box_transform.h"
#include "svg_geometry.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>

namespace ZepraBrowser {

namespace {

// Words of a shape's arguments: white space splits them, "," and "/" are
// words of their own, what is in parentheses stays together
std::vector<std::string> words(const std::string& text) {
    std::vector<std::string> out;
    std::string word;
    int depth = 0;
    auto flush = [&] { if (!word.empty()) out.push_back(std::move(word)); word.clear(); };
    for (char c : text) {
        if (c == '(') depth++;
        else if (c == ')') depth--;
        if (depth == 0 && std::isspace(static_cast<unsigned char>(c))) { flush(); continue; }
        if (depth == 0 && (c == ',' || c == '/')) { flush(); out.emplace_back(1, c); continue; }
        word += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    flush();
    return out;
}

// Lengths past this are cut to it: products of them stay finite, so the scan
// lines below always sort, and a count of steps or cells fits an int
constexpr float kFarthest = 1e7f;

struct Reader {
    float width, height, fontSize;

    bool length(const std::string& word, float reference, float& out) const {
        TransformLength l;
        if (!parseTransformLength(word, fontSize, l)) return false;
        const float px = l.resolve(reference);
        if (std::isnan(px)) return false;
        out = std::clamp(px, -kFarthest, kFarthest);
        return true;
    }

    // <position>: one or two of the keywords and lengths, or keywords each
    // with an offset ("right 10px top 5px")
    bool position(const std::vector<std::string>& w, float& x, float& y) const {
        x = width / 2;
        y = height / 2;
        if (w.empty() || w.size() == 3 || w.size() > 4) return false;
        if (w.size() == 4) {
            for (size_t i = 0; i < 4; i += 2) {
                const bool horizontal = w[i] == "left" || w[i] == "right";
                if (!horizontal && w[i] != "top" && w[i] != "bottom") return false;
                float offset;
                const float side = horizontal ? width : height;
                if (!length(w[i + 1], side, offset)) return false;
                (horizontal ? x : y) = w[i] == "right" || w[i] == "bottom" ? side - offset : offset;
            }
            return true;
        }
        std::string first = w[0], second = w.size() > 1 ? w[1] : "center";
        if (first == "top" || first == "bottom" || second == "left" || second == "right") std::swap(first, second);
        auto part = [&](const std::string& word, const char* start, const char* end, float side, float& at) {
            if (word == "center") at = side / 2;
            else if (word == start) at = 0;
            else if (word == end) at = side;
            else return length(word, side, at);
            return true;
        };
        return part(first, "left", "right", width, x) && part(second, "top", "bottom", height, y);
    }
};

void setBounds(ClipShape& shape) {
    shape.x0 = shape.y0 = 1e9f;
    shape.x1 = shape.y1 = -1e9f;
    for (const auto& [x, y] : shape.points) {
        shape.x0 = std::min(shape.x0, x);
        shape.y0 = std::min(shape.y0, y);
        shape.x1 = std::max(shape.x1, x);
        shape.y1 = std::max(shape.y1, y);
    }
}

void arc(ClipShape& shape, float cx, float cy, float rx, float ry, float from, float to) {
    const float turn = std::fabs(to - from);
    const int steps = static_cast<int>(std::clamp(std::sqrt(std::max(rx, ry)) * turn * 1.5f, 4.0f, 2400.0f));
    for (int i = 0; i <= steps; i++) {
        const float a = from + (to - from) * static_cast<float>(i) / static_cast<float>(steps);
        shape.points.push_back({cx + rx * std::cos(a), cy + ry * std::sin(a)});
    }
}

// A rectangle with the radii of "round ..." (the words after it)
bool roundedRect(const Reader& in, float x0, float y0, float x1, float y1, const std::vector<std::string>& round,
                 ClipShape& out) {
    out.rectangle = true;
    out.x0 = x0;
    out.y0 = y0;
    out.x1 = std::max(x0, x1);
    out.y1 = std::max(y0, y1);
    if (round.empty()) return true;
    // Up to four radii, and after a "/" the vertical ones
    float radii[2][4] = {};
    size_t count[2] = {0, 0};
    int axis = 0;
    for (const std::string& word : round) {
        if (word == "/") {
            if (axis || !count[0]) return false;
            axis = 1;
            continue;
        }
        if (count[axis] == 4) return false;
        // (percentages are of the box, whichever the axis)
        if (axis == 0 && !in.length(word, in.height, radii[1][count[0]])) return false;
        if (!in.length(word, axis ? in.height : in.width, radii[axis][count[axis]])) return false;
        if (radii[axis][count[axis]++] < 0) return false;
    }
    if (axis && !count[1]) return false;
    for (int a = 0; a < 2; a++) {
        const size_t n = a && axis ? count[1] : count[0];
        float* r = radii[a];
        if (n < 2) r[1] = r[0];
        if (n < 3) r[2] = r[0];
        if (n < 4) r[3] = r[1];
    }
    const float w = out.x1 - out.x0, h = out.y1 - out.y0;
    float scale = 1;
    auto fit = [&](float sum, float side) { if (sum > side) scale = std::min(scale, side / sum); };
    fit(radii[0][0] + radii[0][1], w);
    fit(radii[0][3] + radii[0][2], w);
    fit(radii[1][0] + radii[1][3], h);
    fit(radii[1][1] + radii[1][2], h);
    bool square = true;
    for (auto& side : radii)
        for (float& r : side) {
            r *= scale;
            square = square && r < 0.05f;
        }
    if (square) return true;
    out.rectangle = false;
    const float pi = 3.14159265f, *rx = radii[0], *ry = radii[1];
    arc(out, out.x0 + rx[0], out.y0 + ry[0], rx[0], ry[0], pi, 1.5f * pi);
    arc(out, out.x1 - rx[1], out.y0 + ry[1], rx[1], ry[1], 1.5f * pi, 2 * pi);
    arc(out, out.x1 - rx[2], out.y1 - ry[2], rx[2], ry[2], 0, 0.5f * pi);
    arc(out, out.x0 + rx[3], out.y1 - ry[3], rx[3], ry[3], 0.5f * pi, pi);
    return true;
}

// path([<fill-rule>,]? "<path data>") (CSS Shapes 2 §3.4); `unitX`, `unitY`:
// what one of its units is in px
bool pathShape(const std::string& args, float unitX, float unitY, ClipShape& out) {
    const size_t open = args.find_first_of("\"'");
    if (open == std::string::npos) return false;
    const size_t close = args.find(args[open], open + 1);
    if (close == std::string::npos) return false;
    out.evenOdd = args.substr(0, open).find("evenodd") != std::string::npos;
    const auto outline = Zepra::WebCore::SvgGeometry::parsePath(args.substr(open + 1, close - open - 1));
    if (outline.empty()) return false;
    auto add = [&](double x, double y) {
        auto px = [](double v) { return std::isfinite(v) ? static_cast<float>(std::clamp(v, -1.0 * kFarthest, 1.0 * kFarthest)) : 0.0f; };
        out.points.push_back({px(x * unitX), px(y * unitY)});
    };
    constexpr size_t kMaxPoints = 20000;
    double lastX = 0, lastY = 0;
    for (size_t i = 0; i < outline.size() && out.points.size() < kMaxPoints; i++) {
        const auto& s = outline[i];
        if (i == 0 || s.from.x != lastX || s.from.y != lastY) {
            if (i) out.starts.push_back(out.points.size());
            add(s.from.x, s.from.y);
        }
        if (!s.line) {
            const double size = (std::fabs(s.control1.x - s.from.x) + std::fabs(s.control2.x - s.control1.x) +
                                 std::fabs(s.to.x - s.control2.x)) * unitX +
                                (std::fabs(s.control1.y - s.from.y) + std::fabs(s.control2.y - s.control1.y) +
                                 std::fabs(s.to.y - s.control2.y)) * unitY;
            // (coordinates past what a double holds make it infinite or NaN)
            const int steps = std::isfinite(size) ? static_cast<int>(std::clamp(std::sqrt(size) * 1.2, 4.0, 64.0)) : 4;
            for (int k = 1; k < steps; k++) {
                const double t = static_cast<double>(k) / steps, u = 1 - t;
                add(u * u * u * s.from.x + 3 * u * u * t * s.control1.x + 3 * u * t * t * s.control2.x + t * t * t * s.to.x,
                    u * u * u * s.from.y + 3 * u * u * t * s.control1.y + 3 * u * t * t * s.control2.y + t * t * t * s.to.y);
            }
        }
        add(s.to.x, s.to.y);
        lastX = s.to.x;
        lastY = s.to.y;
    }
    return true;
}

// Calls f(from, to) for each side of the shape's outlines
template <typename F>
void eachSide(const ClipShape& shape, F f) {
    size_t from = 0;
    for (size_t part = 0; part <= shape.starts.size(); part++) {
        const size_t end = part < shape.starts.size() ? shape.starts[part] : shape.points.size();
        for (size_t i = from; i < end; i++) f(shape.points[i], shape.points[i + 1 < end ? i + 1 : from]);
        from = end;
    }
}

}  // namespace

bool parseClipPath(const std::string& value, float width, float height, float fontSize, ClipShape& out) {
    out = ClipShape();
    const size_t open = value.find('(');
    if (open == std::string::npos) return false;
    size_t close = open;
    for (int depth = 0; close < value.size(); close++) {
        if (value[close] == '(') depth++;
        else if (value[close] == ')' && --depth == 0) break;
    }
    if (close >= value.size()) return false;
    std::vector<std::string> name = words(value.substr(0, open));
    // (the reference box is the border box; another one named is not read)
    if (name.size() != 1 || !(width >= 0) || !(height >= 0) || !std::isfinite(width) || !std::isfinite(height)) return false;
    std::vector<std::string> args = words(value.substr(open + 1, close - open - 1));
    const Reader in{width, height, fontSize};

    if (name[0] == "path" || name[0] == "box-path") {
        const bool fractions = name[0] == "box-path";
        if (!pathShape(value.substr(open + 1, close - open - 1), fractions ? width : 1, fractions ? height : 1, out))
            return false;
        setBounds(out);
        return true;
    }
    if (name[0] == "polygon") {
        size_t i = 0;
        if (!args.empty() && (args[0] == "evenodd" || args[0] == "nonzero")) {
            out.evenOdd = args[0] == "evenodd";
            i = 1;
            if (i < args.size() && args[i] == ",") i++;
        }
        for (;; i += 3) {
            float x, y;
            if (i + 1 >= args.size() || !in.length(args[i], width, x) || !in.length(args[i + 1], height, y)) return false;
            out.points.push_back({x, y});
            if (i + 2 >= args.size()) break;
            if (args[i + 2] != ",") return false;
        }
        setBounds(out);
        return true;
    }
    if (name[0] == "inset" || name[0] == "xywh" || name[0] == "rect") {
        const auto at = std::find(args.begin(), args.end(), "round");
        const std::vector<std::string> round(at == args.end() ? at : at + 1, args.end());
        if (at != args.end() && round.empty()) return false;
        args.erase(at, args.end());
        if (args.empty() || args.size() > 4 || (name[0] != "inset" && args.size() != 4)) return false;
        float v[4];
        const bool across = name[0] == "xywh";   // x y w h, else top right bottom left
        for (size_t i = 0; i < args.size(); i++) {
            const bool horizontal = across ? i % 2 == 0 : i % 2 == 1;
            if (name[0] == "rect" && args[i] == "auto") v[i] = i == 1 ? width : i == 2 ? height : 0;
            else if (!in.length(args[i], horizontal ? width : height, v[i])) return false;
        }
        if (across) return roundedRect(in, v[0], v[1], v[0] + v[2], v[1] + v[3], round, out);
        if (name[0] == "rect") return roundedRect(in, v[3], v[0], v[1], v[2], round, out);
        if (args.size() < 2 && !in.length(args[0], width, v[1])) return false;
        if (args.size() < 3) v[2] = v[0];
        if (args.size() < 3 && !in.length(args[0], height, v[2])) return false;
        if (args.size() < 4) v[3] = v[1];
        return roundedRect(in, v[3], v[0], width - v[1], height - v[2], round, out);
    }
    if (name[0] == "circle" || name[0] == "ellipse") {
        const auto at = std::find(args.begin(), args.end(), "at");
        float cx = width / 2, cy = height / 2;
        if (at != args.end() && !in.position(std::vector<std::string>(at + 1, args.end()), cx, cy)) return false;
        args.erase(at, args.end());
        const bool circle = name[0] == "circle";
        if (args.size() > (circle ? 1u : 2u) || (!circle && args.size() == 1)) return false;
        const float left = std::fabs(cx), right = std::fabs(width - cx), top = std::fabs(cy), bottom = std::fabs(height - cy);
        float r[2];
        for (size_t i = 0; i < 2; i++) {
            const std::string word = args.empty() ? "closest-side" : args[circle ? 0 : i];
            if (word == "closest-side" || word == "farthest-side") {
                const bool closest = word[0] == 'c';
                const float x = closest ? std::min(left, right) : std::max(left, right);
                const float y = closest ? std::min(top, bottom) : std::max(top, bottom);
                r[i] = circle ? (closest ? std::min(x, y) : std::max(x, y)) : i ? y : x;
            } else {
                // A circle's percentage is of the diagonal over the root of 2
                const float reference = circle ? std::sqrt((width * width + height * height) / 2) : i ? height : width;
                if (!in.length(word, reference, r[i]) || r[i] < 0) return false;
            }
        }
        if (circle) r[1] = r[0];
        arc(out, cx, cy, r[0], r[1], 0, 2 * 3.14159265f);
        setBounds(out);
        return true;
    }
    return false;
}

std::vector<uint8_t> clipShapeCoverage(const ClipShape& shape, int columns, int rows) {
    if (columns <= 0 || rows <= 0) return {};
    std::vector<uint8_t> out(static_cast<size_t>(columns) * rows, shape.rectangle ? 255 : 0);
    const float w = shape.x1 - shape.x0, h = shape.y1 - shape.y0;
    if (shape.rectangle || shape.points.size() < 3 || !(w > 0) || !(h > 0)) return out;
    // Scan lines, four to a row; along one the covered lengths are exact
    constexpr int kLines = 4;
    std::vector<float> row(columns);
    std::vector<std::pair<float, int>> crossings;
    for (int y = 0; y < rows; y++) {
        std::fill(row.begin(), row.end(), 0.0f);
        for (int line = 0; line < kLines; line++) {
            const float at = shape.y0 + (static_cast<float>(y) + (static_cast<float>(line) + 0.5f) / kLines) / rows * h;
            crossings.clear();
            eachSide(shape, [&](const std::pair<float, float>& a, const std::pair<float, float>& b) {
                if ((a.second <= at) == (b.second <= at)) return;
                const float x = a.first + (at - a.second) / (b.second - a.second) * (b.first - a.first);
                crossings.push_back({(x - shape.x0) / w * static_cast<float>(columns), a.second <= at ? 1 : -1});
            });
            std::sort(crossings.begin(), crossings.end());
            int winding = 0;
            for (size_t i = 0; i + 1 < crossings.size(); i++) {
                winding += crossings[i].second;
                if (shape.evenOdd ? i % 2 != 0 : winding == 0) continue;
                const float from = std::clamp(crossings[i].first, 0.0f, static_cast<float>(columns));
                const float to = std::min(static_cast<float>(columns), crossings[i + 1].first);
                for (int x = static_cast<int>(from); x < columns && static_cast<float>(x) < to; x++) {
                    row[x] += std::max(0.0f, std::min(to, static_cast<float>(x + 1)) - std::max(from, static_cast<float>(x)));
                }
            }
        }
        for (int x = 0; x < columns; x++) {
            out[static_cast<size_t>(y) * columns + x] =
                static_cast<uint8_t>(std::lround(std::min(1.0f, row[x] / kLines) * 255.0f));
        }
    }
    return out;
}

bool clipShapeContains(const ClipShape& shape, float x, float y) {
    if (!(x >= shape.x0 && x < shape.x1 && y >= shape.y0 && y < shape.y1)) return false;
    if (shape.rectangle) return true;
    int winding = 0, crossed = 0;
    eachSide(shape, [&](const std::pair<float, float>& a, const std::pair<float, float>& b) {
        if ((a.second <= y) == (b.second <= y) ||
            a.first + (y - a.second) / (b.second - a.second) * (b.first - a.first) > x)
            return;
        winding += a.second <= y ? 1 : -1;
        crossed++;
    });
    return shape.evenOdd ? crossed % 2 != 0 : winding != 0;
}

namespace {

// A clip-path function's name and the words of its arguments; what follows
// it (a reference box) in `after`
bool splitShape(const std::string& value, std::string& name, std::vector<std::string>& args, std::string& after) {
    const size_t open = value.find('('), close = value.rfind(')');
    if (open == std::string::npos || close == std::string::npos || close < open) return false;
    const std::vector<std::string> head = words(value.substr(0, open));
    if (head.size() != 1) return false;
    name = head[0];
    args = words(value.substr(open + 1, close - open - 1));
    after = value.substr(close + 1);
    // A length of 0 goes with any unit
    for (std::string& arg : args) {
        char* end = nullptr;
        if (std::strtod(arg.c_str(), &end) == 0 && end != arg.c_str() && arg.find('(') == std::string::npos) arg = "0";
    }
    return true;
}

// One to four values as four (top, right, bottom, left and the corners)
void fourValues(std::vector<std::string>& v) {
    if (v.size() == 1) v.push_back(v[0]);
    if (v.size() == 2) v.push_back(v[0]);
    if (v.size() == 3) v.push_back(v[1]);
}

std::string joined(const std::vector<std::string>& v) {
    std::string out;
    for (const std::string& word : v) out += (out.empty() ? "" : " ") + word;
    return out;
}

struct Insets {
    std::vector<std::string> edges, across, down;  // down: the radii after a "/"
};

bool readInsets(const std::vector<std::string>& args, Insets& out) {
    std::vector<std::string>* to = &out.edges;
    for (const std::string& word : args) {
        if (word == "round" && to == &out.edges) to = &out.across;
        else if (word == "/" && to == &out.across) to = &out.down;
        else to->push_back(word);
    }
    if (out.edges.empty() || out.edges.size() > 4 || out.across.size() > 4 || out.down.size() > 4) return false;
    fourValues(out.edges);
    if (!out.across.empty()) fourValues(out.across);
    if (!out.down.empty()) fourValues(out.down);
    return true;
}

// circle(r at x y) and ellipse(rx ry at x y) with what was left out
bool readRound(const std::vector<std::string>& args, size_t radii, std::string& out) {
    const auto at = std::find(args.begin(), args.end(), "at");
    std::vector<std::string> r(args.begin(), at), place(at == args.end() ? at : at + 1, args.end());
    if (r.empty()) r.assign(radii, "closest-side");
    if (r.size() != radii || place.size() > 2) return false;
    if (place.empty()) place = {"50%", "50%"};
    if (place.size() == 1) place.push_back("center");
    if (place[0] == "top" || place[0] == "bottom" || place[1] == "left" || place[1] == "right") std::swap(place[0], place[1]);
    for (std::string& p : place) {
        if (p == "center") p = "50%";
        else if (p == "left" || p == "top") p = "0";
        else if (p == "right" || p == "bottom") p = "100%";
    }
    out = joined(r) + " at " + joined(place);
    return true;
}

}  // namespace

bool matchClipPaths(std::string& a, std::string& b) {
    std::string nameA, nameB, afterA, afterB;
    std::vector<std::string> argsA, argsB;
    if (!splitShape(a, nameA, argsA, afterA) || !splitShape(b, nameB, argsB, afterB) || nameA != nameB) return false;
    if (nameA == "circle" || nameA == "ellipse") {
        const size_t radii = nameA == "circle" ? 1 : 2;
        std::string textA, textB;
        if (!readRound(argsA, radii, textA) || !readRound(argsB, radii, textB)) return false;
        a = nameA + "(" + textA + ")" + afterA;
        b = nameB + "(" + textB + ")" + afterB;
        return true;
    }
    if (nameA != "inset") return false;
    Insets ia, ib;
    if (!readInsets(argsA, ia) || !readInsets(argsB, ib)) return false;
    const bool round = !ia.across.empty() || !ib.across.empty(), slash = !ia.down.empty() || !ib.down.empty();
    auto text = [&](Insets& i) {
        std::string out = "inset(" + joined(i.edges);
        if (round) {
            if (i.across.empty()) i.across.assign(4, "0");
            out += " round " + joined(i.across);
            if (slash) out += " / " + joined(i.down.empty() ? i.across : i.down);
        }
        return out + ")";
    };
    a = text(ia) + afterA;
    b = text(ib) + afterB;
    return true;
}

}  // namespace ZepraBrowser
