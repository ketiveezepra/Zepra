// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * box_transform.cpp - CSS transforms of layout boxes (see box_transform.h)
 */

#include "box_transform.h"

#include "layout_engine.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <unordered_map>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace ZepraBrowser {

namespace {

const float kPi = 3.14159265358979f;

// The viewport vw/vh resolve against (setTransformViewport)
float s_viewW = 1920, s_viewH = 1080;

std::string lowered(std::string s) {
    for (char& ch : s) ch = (char)std::tolower((unsigned char)ch);
    return s;
}

std::string trimmed(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace((unsigned char)s[a])) a++;
    while (b > a && std::isspace((unsigned char)s[b - 1])) b--;
    return s.substr(a, b - a);
}

// The arguments of a function or the parts of a value, split at top-level
// commas (or white space when `spaces`); nested parentheses stay together
std::vector<std::string> splitTop(const std::string& s, bool spaces) {
    std::vector<std::string> parts;
    std::string current;
    int depth = 0;
    auto flush = [&]() {
        std::string t = trimmed(current);
        if (!t.empty()) parts.push_back(t);
        current.clear();
    };
    for (char ch : s) {
        if (ch == '(') depth++;
        else if (ch == ')') depth = std::max(0, depth - 1);
        if (depth == 0 && (ch == ',' || (spaces && std::isspace((unsigned char)ch)))) {
            flush();
            continue;
        }
        current += ch;
    }
    flush();
    return parts;
}

// A number with an optional unit at s[pos...]; advances pos
bool readNumber(const std::string& s, size_t& pos, float& value, std::string& unit) {
    const char* start = s.c_str() + pos;
    char* end = nullptr;
    double v = std::strtod(start, &end);
    if (end == start || !std::isfinite(v)) return false;
    pos += (size_t)(end - start);
    size_t u = pos;
    while (u < s.size() && (std::isalpha((unsigned char)s[u]) || s[u] == '%')) u++;
    unit = s.substr(pos, u - pos);
    pos = u;
    value = (float)v;
    return true;
}

// A calc() value: pixels, a percentage and a plain number (the factor of
// a product), so "calc(1 / 2 * 100%) * -1" works out
struct CalcValue {
    float px = 0, percent = 0, number = 0;
    bool isNumber = false;
};

struct CalcParser {
    const std::string& s;
    float fontSize;
    size_t pos = 0;
    bool ok = true;
    int depth = 0;

    void skip() {
        while (pos < s.size() && std::isspace((unsigned char)s[pos])) pos++;
    }

    CalcValue primary() {
        skip();
        CalcValue v;
        if (pos >= s.size()) { ok = false; return v; }
        if (s[pos] == '(') {
            // (a page may nest them until the stack runs out)
            if (++depth > 32) { ok = false; return v; }
            pos++;
            v = sum();
            depth--;
            skip();
            if (pos < s.size() && s[pos] == ')') pos++;
            else ok = false;
            return v;
        }
        if (s.compare(pos, 5, "calc(") == 0) {
            pos += 4;   // (at the bracket)
            return primary();
        }
        float n = 0;
        std::string unit;
        if (!readNumber(s, pos, n, unit)) { ok = false; return v; }
        if (unit.empty()) {
            v.number = n;
            v.isNumber = true;
        } else if (unit == "%") {
            v.percent = n;
        } else {
            float viewW = s_viewW, viewH = s_viewH;
            if (unit == "px") v.px = n;
            else if (unit == "em") v.px = n * fontSize;
            else if (unit == "rem") v.px = n * 16.0f;
            else if (unit == "vw") v.px = n * viewW / 100.0f;
            else if (unit == "vh") v.px = n * viewH / 100.0f;
            else if (unit == "vmin") v.px = n * std::min(viewW, viewH) / 100.0f;
            else if (unit == "vmax") v.px = n * std::max(viewW, viewH) / 100.0f;
            else if (unit == "pt") v.px = n * 96.0f / 72.0f;
            else if (unit == "ch" || unit == "ex") v.px = n * fontSize * 0.5f;
            else if (unit == "cap") v.px = n * fontSize * 0.7f;
            else if (unit == "ic") v.px = n * fontSize;
            else if (unit == "lh") v.px = n * fontSize * 1.2f;
            else if (unit == "rlh") v.px = n * 19.2f;
            else if (unit == "in") v.px = n * 96.0f;
            else if (unit == "pc") v.px = n * 16.0f;
            else if (unit == "cm") v.px = n * 96.0f / 2.54f;
            else if (unit == "mm") v.px = n * 96.0f / 25.4f;
            else if (unit == "q") v.px = n * 96.0f / 101.6f;
            else {
                // The small, large and dynamic viewports are one here, and
                // container units are of the viewport (no container is known)
                std::string of = unit;
                if (of.size() > 2 && (of.compare(0, 2, "cq") == 0)) of = "v" + of.substr(2);
                else if (of.size() > 2 && of[1] == 'v' && (of[0] == 's' || of[0] == 'l' || of[0] == 'd')) of = of.substr(1);
                if (of == "vw" || of == "vi") v.px = n * viewW / 100.0f;
                else if (of == "vh" || of == "vb") v.px = n * viewH / 100.0f;
                else if (of == "vmin") v.px = n * std::min(viewW, viewH) / 100.0f;
                else if (of == "vmax") v.px = n * std::max(viewW, viewH) / 100.0f;
                else ok = false;
            }
        }
        return v;
    }

    CalcValue product() {
        CalcValue left = primary();
        for (;;) {
            skip();
            if (pos >= s.size() || (s[pos] != '*' && s[pos] != '/')) return left;
            char op = s[pos++];
            CalcValue right = primary();
            if (op == '*') {
                // One side of a product is a plain number
                if (!left.isNumber && !right.isNumber) { ok = false; return left; }
                if (left.isNumber && right.isNumber) {
                    left.number *= right.number;
                } else {
                    float k = left.isNumber ? left.number : right.number;
                    const CalcValue& len = left.isNumber ? right : left;
                    left = {len.px * k, len.percent * k, 0, false};
                }
            } else {
                if (!right.isNumber || right.number == 0) { ok = false; return left; }
                left.px /= right.number;
                left.percent /= right.number;
                left.number /= right.number;
            }
        }
    }

    CalcValue sum() {
        CalcValue left = product();
        for (;;) {
            skip();
            if (pos >= s.size() || (s[pos] != '+' && s[pos] != '-')) return left;
            float sign = s[pos++] == '+' ? 1.0f : -1.0f;
            CalcValue right = product();
            if (left.isNumber != right.isNumber) { ok = false; return left; }
            left.px += sign * right.px;
            left.percent += sign * right.percent;
            left.number += sign * right.number;
        }
    }
};

bool parseAngle(const std::string& token, float& radians) {
    std::string t = lowered(trimmed(token));
    size_t pos = 0;
    float n = 0;
    std::string unit;
    if (!readNumber(t, pos, n, unit) || pos != t.size()) return false;
    if (unit == "deg") radians = n * kPi / 180.0f;
    else if (unit == "rad") radians = n;
    else if (unit == "grad") radians = n * kPi / 200.0f;
    else if (unit == "turn") radians = n * 2.0f * kPi;
    else if (unit.empty() && n == 0) radians = 0;
    else return false;
    return true;
}

// A scale factor: a number or a percentage (scale: 105%)
bool parseFactor(const std::string& token, float& factor) {
    std::string t = lowered(trimmed(token));
    size_t pos = 0;
    float n = 0;
    std::string unit;
    if (!readNumber(t, pos, n, unit) || pos != t.size()) return false;
    if (unit.empty()) factor = n;
    else if (unit == "%") factor = n / 100.0f;
    else return false;
    return true;
}

bool parseNumbers(const std::vector<std::string>& args, std::vector<float>& out) {
    for (const std::string& arg : args) {
        float v = 0;
        if (!parseFactor(arg, v)) return false;
        out.push_back(v);
    }
    return true;
}

}  // namespace

void setTransformViewport(float width, float height) {
    if (width > 0) s_viewW = width;
    if (height > 0) s_viewH = height;
}

Affine Affine::rotation(float radians) {
    float c = std::cos(radians), s = std::sin(radians);
    return {c, s, -s, c, 0, 0};
}

bool Affine::isIdentity() const {
    return a == 1 && b == 0 && c == 0 && d == 1 && e == 0 && f == 0 && !isProjective();
}

bool Affine::isTranslation() const { return a == 1 && b == 0 && c == 0 && d == 1 && !isProjective(); }

Affine Affine::operator*(const Affine& m) const {
    if (!isProjective() && !m.isProjective())
        return {a * m.a + c * m.b, b * m.a + d * m.b, a * m.c + c * m.d, b * m.c + d * m.d,
                a * m.e + c * m.f + e, b * m.e + d * m.f + f};
    auto cell = [](double p, double q, double r, float x, float y, float w) {
        return static_cast<float>(p * x + q * y + r * w);
    };
    return {cell(a, c, e, m.a, m.b, m.g), cell(b, d, f, m.a, m.b, m.g),
            cell(a, c, e, m.c, m.d, m.h), cell(b, d, f, m.c, m.d, m.h),
            cell(a, c, e, m.e, m.f, m.i), cell(b, d, f, m.e, m.f, m.i),
            cell(g, h, i, m.a, m.b, m.g), cell(g, h, i, m.c, m.d, m.h), cell(g, h, i, m.e, m.f, m.i)};
}

float Affine::scaleAt(float x, float y) const {
    if (!isProjective()) return std::sqrt(std::fabs(a * d - b * c));
    const double w = std::max(1e-5, (double)g * x + (double)h * y + i);
    const double det = (double)a * ((double)d * i - (double)f * h) - (double)c * ((double)b * i - (double)f * g) +
                       (double)e * ((double)b * h - (double)d * g);
    return static_cast<float>(std::sqrt(std::fabs(det) / (w * w * w)));
}

bool Affine::invert(Affine& out) const {
    if (isProjective()) {
        const double A = (double)d * i - (double)f * h, B = (double)f * g - (double)b * i,
                     C = (double)b * h - (double)d * g;
        const double det = a * A + c * B + e * C;
        if (!(std::fabs(det) > 1e-9)) return false;
        auto cell = [det](double v) { return static_cast<float>(v / det); };
        const Affine m = *this;
        out.a = cell(A);
        out.b = cell(B);
        out.g = cell(C);
        out.c = cell((double)m.e * m.h - (double)m.c * m.i);
        out.d = cell((double)m.a * m.i - (double)m.e * m.g);
        out.h = cell((double)m.c * m.g - (double)m.a * m.h);
        out.e = cell((double)m.c * m.f - (double)m.e * m.d);
        out.f = cell((double)m.e * m.b - (double)m.a * m.f);
        out.i = cell((double)m.a * m.d - (double)m.b * m.c);
        return true;
    }
    out.g = out.h = 0;
    out.i = 1;
    float det = a * d - b * c;
    if (std::fabs(det) < 1e-9f) return false;
    out.a = d / det;
    out.b = -b / det;
    out.c = -c / det;
    out.d = a / det;
    out.e = (c * f - d * e) / det;
    out.f = (b * e - a * f) / det;
    return true;
}

void Affine::map(float& x, float& y) const {
    float nx = a * x + c * y + e, ny = b * x + d * y + f;
    if (isProjective()) {
        const float w = std::max(1e-5f, g * x + h * y + i);
        nx /= w;
        ny /= w;
    }
    x = nx;
    y = ny;
}

void Affine::mapRect(float& x, float& y, float& w, float& h) const {
    if (isProjective()) {
        // The part in front of the viewer: the corners there, and where the
        // sides pass the plane w = kNear
        constexpr double kNear = 1e-3;
        const double px[4] = {x, x + w, x + w, x}, py[4] = {y, y, y + h, y + h};
        double X[4], Y[4], W[4];
        for (int k = 0; k < 4; k++) {
            X[k] = a * px[k] + c * py[k] + e;
            Y[k] = b * px[k] + d * py[k] + f;
            W[k] = g * px[k] + this->h * py[k] + i;
        }
        double x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        bool any = false;
        auto add = [&](double hx, double hy, double hw) {
            const double sx = std::clamp(hx / hw, -1e6, 1e6), sy = std::clamp(hy / hw, -1e6, 1e6);
            x0 = any ? std::min(x0, sx) : sx;
            y0 = any ? std::min(y0, sy) : sy;
            x1 = any ? std::max(x1, sx) : sx;
            y1 = any ? std::max(y1, sy) : sy;
            any = true;
        };
        for (int k = 0; k < 4; k++) {
            const int n = (k + 1) % 4;
            if (W[k] >= kNear) add(X[k], Y[k], W[k]);
            if ((W[k] >= kNear) != (W[n] >= kNear)) {
                const double t = (kNear - W[k]) / (W[n] - W[k]);
                add(X[k] + t * (X[n] - X[k]), Y[k] + t * (Y[n] - Y[k]), kNear);
            }
        }
        x = static_cast<float>(x0);
        y = static_cast<float>(y0);
        w = static_cast<float>(x1 - x0);
        h = static_cast<float>(y1 - y0);
        return;
    }
    float xs[4] = {x, x + w, x, x + w}, ys[4] = {y, y, y + h, y + h};
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    for (int i = 0; i < 4; i++) {
        map(xs[i], ys[i]);
        if (i == 0 || xs[i] < x0) x0 = xs[i];
        if (i == 0 || xs[i] > x1) x1 = xs[i];
        if (i == 0 || ys[i] < y0) y0 = ys[i];
        if (i == 0 || ys[i] > y1) y1 = ys[i];
    }
    x = x0;
    y = y0;
    w = x1 - x0;
    h = y1 - y0;
}

bool parseTransformLength(const std::string& token, float fontSize, TransformLength& out) {
    std::string t = lowered(trimmed(token));
    if (t.empty()) return false;
    CalcParser parser{t, fontSize};
    CalcValue v = parser.sum();
    parser.skip();
    if (!parser.ok || parser.pos != t.size()) return false;
    // A bare number is a length only when it is 0
    if (v.isNumber && v.number != 0) return false;
    out.px = v.px;
    out.percent = v.percent;
    return true;
}

Matrix4 Matrix4::operator*(const Matrix4& inner) const {
    Matrix4 out;
    for (int column = 0; column < 4; column++) {
        for (int row = 0; row < 4; row++) {
            double sum = 0;
            for (int k = 0; k < 4; k++) sum += m[k * 4 + row] * inner.m[column * 4 + k];
            out.m[column * 4 + row] = sum;
        }
    }
    return out;
}

bool Matrix4::is2D() const {
    auto zero = [](double v) { return std::fabs(v) < 1e-9; };
    return zero(m[2]) && zero(m[3]) && zero(m[6]) && zero(m[7]) && zero(m[8]) && zero(m[9]) && zero(m[10] - 1) &&
           zero(m[11]) && zero(m[14]) && zero(m[15] - 1);
}

Affine Matrix4::flatten() const {
    // (scaled so that w is 1 at the origin, where that is in front of the viewer)
    const double s = m[15] > 1e-6 ? 1 / m[15] : 1;
    return {(float)(m[0] * s), (float)(m[1] * s), (float)(m[4] * s), (float)(m[5] * s), (float)(m[12] * s),
            (float)(m[13] * s), (float)(m[3] * s), (float)(m[7] * s), (float)(m[15] * s)};
}

bool Matrix4::showsBack() const {
    // The sign of the z of the plane's normal: (inverse of M)[2][2] < 0.
    // det3 is of the rows r0, r1, r2 of three columns.
    auto det3 = [this](int c0, int c1, int c2, int r0, int r1, int r2) {
        auto at = [this](int column, int row) { return m[column * 4 + row]; };
        return at(c0, r0) * (at(c1, r1) * at(c2, r2) - at(c1, r2) * at(c2, r1)) -
               at(c1, r0) * (at(c0, r1) * at(c2, r2) - at(c0, r2) * at(c2, r1)) +
               at(c2, r0) * (at(c0, r1) * at(c1, r2) - at(c0, r2) * at(c1, r1));
    };
    const double plane = det3(0, 1, 3, 0, 1, 3);
    const double det = m[3] * -det3(1, 2, 3, 0, 1, 2) + m[7] * det3(0, 2, 3, 0, 1, 2) -
                       m[11] * det3(0, 1, 3, 0, 1, 2) + m[15] * det3(0, 1, 2, 0, 1, 2);
    return plane * det < -1e-12;
}

namespace {

Matrix4 planar(const Affine& a) {
    Matrix4 out;
    out.m[0] = a.a;
    out.m[1] = a.b;
    out.m[4] = a.c;
    out.m[5] = a.d;
    out.m[12] = a.e;
    out.m[13] = a.f;
    return out;
}

Matrix4 translation3d(double x, double y, double z) {
    Matrix4 out;
    out.m[12] = x;
    out.m[13] = y;
    out.m[14] = z;
    return out;
}

Matrix4 scaling3d(double x, double y, double z) {
    Matrix4 out;
    out.m[0] = x;
    out.m[5] = y;
    out.m[10] = z;
    return out;
}

// CSS Transforms 2 §12 rotate3d(); an axis of no length turns nothing
Matrix4 rotation3d(double x, double y, double z, double angle) {
    Matrix4 out;
    const double length = std::sqrt(x * x + y * y + z * z);
    if (length <= 0) return out;
    x /= length;
    y /= length;
    z /= length;
    double cs = std::cos(angle), sn = std::sin(angle);
    // Quarter turns are exact (cos(90deg) is 0)
    if (std::fabs(cs) < 1e-7) cs = 0;
    if (std::fabs(sn) < 1e-7) sn = 0;
    const double t = 1 - cs;
    const double r[9] = {t * x * x + cs, t * x * y + sn * z, t * x * z - sn * y,
                         t * x * y - sn * z, t * y * y + cs, t * y * z + sn * x,
                         t * x * z + sn * y, t * y * z - sn * x, t * z * z + cs};
    for (int column = 0; column < 3; column++)
        for (int row = 0; row < 3; row++) out.m[column * 4 + row] = r[column * 3 + row];
    return out;
}

}  // namespace

bool parseTransformList(const std::string& css, float width, float height, float fontSize, Affine& out) {
    out = Affine();
    Matrix4 matrix;
    if (!parseTransformList(css, width, height, fontSize, matrix)) return false;
    out = matrix.flatten();
    return true;
}

bool parseTransformList(const std::string& css, float width, float height, float fontSize, Matrix4& out) {
    out = Matrix4();
    std::string text = trimmed(css);
    if (text.empty() || lowered(text) == "none") return true;
    size_t pos = 0;
    while (pos < text.size()) {
        while (pos < text.size() && std::isspace((unsigned char)text[pos])) pos++;
        if (pos >= text.size()) break;
        size_t open = text.find('(', pos);
        if (open == std::string::npos) return false;
        std::string name = lowered(trimmed(text.substr(pos, open - pos)));
        int depth = 1;
        size_t close = open + 1;
        for (; close < text.size() && depth > 0; close++) {
            if (text[close] == '(') depth++;
            else if (text[close] == ')') depth--;
        }
        if (depth != 0) return false;
        std::vector<std::string> args = splitTop(text.substr(open + 1, close - open - 2), false);
        pos = close;
        // No function takes more arguments than these
        static const std::unordered_map<std::string, size_t> kMost = {
            {"translate", 2}, {"scale", 2}, {"skew", 2}, {"translate3d", 3}, {"scale3d", 3}, {"rotate3d", 4},
            {"matrix", 6}, {"matrix3d", 16}};
        const auto most = kMost.find(name);
        if (args.size() > (most == kMost.end() ? 1 : most->second)) return false;
        if (name == "translate3d" && args.size() != 3) return false;
        if (name == "scale3d" && args.size() != 3) return false;
        // (splitTop leaves empty arguments out: "scale(1,)" is not valid)
        size_t commas = 0;
        for (size_t i = open + 1, inside = 0; i + 1 < close; i++) {
            if (text[i] == '(') inside++;
            else if (text[i] == ')') inside--;
            else if (text[i] == ',' && inside == 0) commas++;
        }
        if (commas + 1 != std::max<size_t>(1, args.size())) return false;

        auto length = [&](size_t i, float reference, float& px) {
            TransformLength len;
            if (i >= args.size() || !parseTransformLength(args[i], fontSize, len)) return false;
            px = len.resolve(reference);
            return true;
        };
        Matrix4 m;
        if (name == "translate" || name == "translate3d") {
            float x = 0, y = 0, z = 0;
            if (!length(0, width, x)) return false;
            if (args.size() > 1 && !length(1, height, y)) return false;
            if (args.size() > 2 && !length(2, 0, z)) return false;
            m = translation3d(x, y, z);
        } else if (name == "translatex") {
            float x = 0;
            if (!length(0, width, x)) return false;
            m = translation3d(x, 0, 0);
        } else if (name == "translatey") {
            float y = 0;
            if (!length(0, height, y)) return false;
            m = translation3d(0, y, 0);
        } else if (name == "translatez") {
            float z = 0;
            if (!length(0, 0, z)) return false;
            m = translation3d(0, 0, z);
        } else if (name == "perspective") {
            // (none is allowed, and does nothing; less than 1px counts as 1px)
            float distance = 0;
            if (args.size() == 1 && lowered(trimmed(args[0])) == "none") continue;
            if (!length(0, 0, distance) || distance < 0) return false;
            m.m[11] = -1.0 / std::max(1.0f, distance);
        } else if (name == "scale" || name == "scale3d") {
            float sx = 1, sy = 1, sz = 1;
            if (args.empty() || !parseFactor(args[0], sx)) return false;
            sy = sx;
            if (args.size() > 1 && !parseFactor(args[1], sy)) return false;
            if (args.size() > 2 && !parseFactor(args[2], sz)) return false;
            m = scaling3d(sx, sy, sz);
        } else if (name == "scalex" || name == "scaley") {
            float s = 1;
            if (args.empty() || !parseFactor(args[0], s)) return false;
            m = name == "scalex" ? scaling3d(s, 1, 1) : scaling3d(1, s, 1);
        } else if (name == "scalez") {
            float s = 1;
            if (args.empty() || !parseFactor(args[0], s)) return false;
            m = scaling3d(1, 1, s);
        } else if (name == "rotate" || name == "rotatez") {
            float angle = 0;
            if (args.empty() || !parseAngle(args[0], angle)) return false;
            m = rotation3d(0, 0, 1, angle);
        } else if (name == "rotatex" || name == "rotatey") {
            float angle = 0;
            if (args.empty() || !parseAngle(args[0], angle)) return false;
            m = name == "rotatex" ? rotation3d(1, 0, 0, angle) : rotation3d(0, 1, 0, angle);
        } else if (name == "rotate3d") {
            std::vector<float> axis;
            float angle = 0;
            if (args.size() != 4 || !parseNumbers({args[0], args[1], args[2]}, axis) || !parseAngle(args[3], angle))
                return false;
            m = rotation3d(axis[0], axis[1], axis[2], angle);
        } else if (name == "skew" || name == "skewx" || name == "skewy") {
            float ax = 0, ay = 0;
            if (args.empty()) return false;
            if (name == "skewy") {
                if (!parseAngle(args[0], ay)) return false;
            } else {
                if (!parseAngle(args[0], ax)) return false;
                if (name == "skew" && args.size() > 1 && !parseAngle(args[1], ay)) return false;
            }
            m = planar({1, std::tan(ay), std::tan(ax), 1, 0, 0});
        } else if (name == "matrix") {
            std::vector<float> v;
            if (args.size() != 6 || !parseNumbers(args, v)) return false;
            m = planar({v[0], v[1], v[2], v[3], v[4], v[5]});
        } else if (name == "matrix3d") {
            std::vector<float> v;
            if (args.size() != 16 || !parseNumbers(args, v)) return false;
            for (size_t i = 0; i < 16; i++) m.m[i] = v[i];
        } else {
            return false;
        }
        out = out * m;
    }
    return true;
}

std::string individualTransformFunctions(const std::string& translate, const std::string& rotate,
                                         const std::string& scale) {
    std::string out;
    auto none = [](const std::string& v) {
        std::string t = lowered(trimmed(v));
        return t.empty() || t == "none";
    };
    auto add = [&](const char* name, const std::vector<std::string>& args, size_t count) {
        if (!out.empty()) out += ' ';
        out += name;
        out += '(';
        for (size_t i = 0; i < count && i < args.size(); i++) {
            if (i) out += ", ";
            out += args[i];
        }
        out += ')';
    };
    // (a third part is the depth)
    auto addTriple = [&](const char* flat, const char* deep, const std::vector<std::string>& parts) {
        add(parts.size() == 3 ? deep : flat, parts, 3);
    };
    if (!none(translate)) addTriple("translate", "translate3d", splitTop(translate, true));
    if (!none(rotate)) {
        // "45deg", "z 45deg" or "0 0 1 45deg": the angle is the last part
        std::vector<std::string> parts = splitTop(rotate, true);
        std::string axis = parts.size() > 1 ? lowered(parts[0]) : "z";
        if (parts.size() == 4) add("rotate3d", parts, 4);
        else if (axis == "x") add("rotateX", {parts.back()}, 1);
        else if (axis == "y") add("rotateY", {parts.back()}, 1);
        else add("rotate", {parts.back()}, 1);
    }
    if (!none(scale)) addTriple("scale", "scale3d", splitTop(scale, true));
    return out;
}

std::string resolvedTransformValue(const std::string& css, float width, float height, float fontSize) {
    std::string t = lowered(trimmed(css));
    Matrix4 matrix;
    if (t.empty() || t == "none" || !parseTransformList(css, width, height, fontSize, matrix)) return "none";
    auto num = [](double v) {
        if (std::fabs(v) < 5e-7) v = 0;
        char buf[32];
        std::snprintf(buf, sizeof buf, "%.6g", v);
        return std::string(buf);
    };
    if (!matrix.is2D()) {
        std::string out = "matrix3d(";
        for (int i = 0; i < 16; i++) out += (i ? ", " : "") + num(matrix.m[i]);
        return out + ")";
    }
    const Affine m = matrix.flatten();
    return "matrix(" + num(m.a) + ", " + num(m.b) + ", " + num(m.c) + ", " + num(m.d) + ", " + num(m.e) + ", " +
           num(m.f) + ")";
}

void parseTransformOrigin(const std::string& css, float width, float height, float fontSize, float& x, float& y) {
    x = width / 2.0f;
    y = height / 2.0f;
    std::vector<std::string> parts = splitTop(lowered(css), true);
    if (parts.empty()) return;
    // Keywords name their axis; a length or percentage takes the first
    // free one (x, then y). A third part is the z offset.
    bool haveX = false, haveY = false;
    for (size_t i = 0; i < parts.size() && i < 2; i++) {
        const std::string& p = parts[i];
        if (p == "left") { x = 0; haveX = true; }
        else if (p == "right") { x = width; haveX = true; }
        else if (p == "top") { y = 0; haveY = true; }
        else if (p == "bottom") { y = height; haveY = true; }
        else if (p == "center") {
            if (i == 0 && parts.size() > 1 && (parts[1] == "left" || parts[1] == "right")) haveY = true;
            else if (!haveX) haveX = true;
            else haveY = true;
        } else {
            TransformLength len;
            if (!parseTransformLength(p, fontSize, len)) continue;
            if (!haveX) { x = len.resolve(width); haveX = true; }
            else { y = len.resolve(height); haveY = true; }
        }
    }
}

namespace {

// The box's own transform about its origin, both in the coordinates (x, y)
// is given in; false when it has none
bool ownMatrix(const LayoutBox& box, float x, float y, Matrix4& matrix) {
    if (box.transform.empty()) return false;
    if (!parseTransformList(box.transform, box.width, box.height, box.fontSize, matrix)) return false;
    float ox = 0, oy = 0;
    parseTransformOrigin(box.transformOrigin, box.width, box.height, box.fontSize, ox, oy);
    // A part of the origin past the box is its depth
    float oz = 0;
    if (!box.transformOrigin.empty()) {
        const std::vector<std::string> origin = splitTop(lowered(box.transformOrigin), true);
        TransformLength depth;
        if (origin.size() == 3 && parseTransformLength(origin[2], box.fontSize, depth)) oz = depth.px;
    }
    // (an identity stays one: no rounding of the origin)
    static const Matrix4 kIdentity;
    if (std::equal(matrix.m, matrix.m + 16, kIdentity.m)) return true;
    matrix = translation3d((double)x + ox, (double)y + oy, oz) * matrix *
             translation3d(-((double)x + ox), -((double)y + oy), -oz);
    return true;
}

}  // namespace

bool boxTransform(const LayoutBox& box, float x, float y, Affine& out) {
    Matrix4 matrix;
    if (!ownMatrix(box, x, y, matrix)) return false;
    const Affine m = matrix.flatten();
    if (m.isIdentity()) return false;
    out = m;
    return true;
}

bool boxMatrix(const LayoutBox& box, float x, float y, const LayoutBox* parent, float parentX, float parentY,
               Matrix4& out) {
    out = Matrix4();
    const bool own = ownMatrix(box, x, y, out);
    if (!own) out = Matrix4();
    if (!parent || !(parent->perspective > 0)) return own;
    // Seen from `perspective` px in front of the parent's perspective-origin
    // (CSS Transforms 2 §4.2)
    float ox = 0, oy = 0;
    parseTransformOrigin(parent->perspectiveOrigin, parent->width, parent->height, parent->fontSize, ox, oy);
    Matrix4 view;
    view.m[11] = -1.0 / std::max(1.0f, parent->perspective);
    out = translation3d((double)parentX + ox, (double)parentY + oy, 0) * view *
          translation3d(-((double)parentX + ox), -((double)parentY + oy), 0) * out;
    return true;
}

ProjectedBox projectBox(const Matrix4& matrix, float x, float y, float width, float height) {
    ProjectedBox out;
    const double* m = matrix.m;
    const double px[4] = {x, (double)x + width, (double)x + width, x}, py[4] = {y, y, (double)y + height, (double)y + height};
    for (int k = 0; k < 4; k++) {
        double w = m[3] * px[k] + m[7] * py[k] + m[15];
        if (w < 1e-3) {
            w = 1e-3;
            out.whole = false;
        }
        out.x[k] = (m[0] * px[k] + m[4] * py[k] + m[12]) / w;
        out.y[k] = (m[1] * px[k] + m[5] * py[k] + m[13]) / w;
        out.z[k] = (m[2] * px[k] + m[6] * py[k] + m[14]) / w;
        if (!std::isfinite(out.x[k]) || !std::isfinite(out.y[k]) || !std::isfinite(out.z[k])) {
            out.x[k] = out.y[k] = out.z[k] = 0;   // (so that depths sort)
            out.whole = false;
        }
    }
    return out;
}

namespace {

// Which side of the plane of `a` the box `b` is on: 1 nearer the viewer, -1
// further away, 0 in the plane, 2 both, or 3 when `a` is seen edge-on
int sideOfPlane(const ProjectedBox& a, const ProjectedBox& b) {
    // The normal from the diagonals: one side may have no length
    const double ux = a.x[2] - a.x[0], uy = a.y[2] - a.y[0], uz = a.z[2] - a.z[0];
    const double vx = a.x[3] - a.x[1], vy = a.y[3] - a.y[1], vz = a.z[3] - a.z[1];
    double nx = uy * vz - uz * vy, ny = uz * vx - ux * vz, nz = ux * vy - uy * vx;
    const double length = std::sqrt(nx * nx + ny * ny + nz * nz);
    if (!(length > 1e-9) || std::fabs(nz) < length * 1e-6) return 3;
    const double scale = (nz < 0 ? -1 : 1) / length;
    nx *= scale;
    ny *= scale;
    nz *= scale;
    constexpr double kNear = 0.02;  // px
    bool front = false, back = false;
    for (int k = 0; k < 4; k++) {
        const double d = (b.x[k] - a.x[0]) * nx + (b.y[k] - a.y[0]) * ny + (b.z[k] - a.z[0]) * nz;
        if (d > kNear) front = true;
        else if (d < -kNear) back = true;
    }
    return front && back ? 2 : front ? 1 : back ? -1 : 0;
}

double centreDepth(const ProjectedBox& b) { return (b.z[0] + b.z[1] + b.z[2] + b.z[3]) / 4; }

// 1: `b` paints after `a`, which comes first in the document, -1: before it,
// 0: either way
int paintsAfter(const ProjectedBox& a, const ProjectedBox& b) {
    if (a.whole && b.whole) {
        auto apart = [](const double* p, const double* q) {
            return std::max({p[0], p[1], p[2], p[3]}) <= std::min({q[0], q[1], q[2], q[3]}) ||
                   std::max({q[0], q[1], q[2], q[3]}) <= std::min({p[0], p[1], p[2], p[3]});
        };
        if (apart(a.x, b.x) || apart(a.y, b.y)) return 0;
        const int side = sideOfPlane(a, b);
        if (side >= -1 && side <= 1) return side < 0 ? -1 : 1;  // (in one plane: document order)
        const int other = sideOfPlane(b, a);
        if (other >= -1 && other <= 1) return other > 0 ? -1 : 1;
    }
    return centreDepth(b) < centreDepth(a) - 0.02 ? -1 : 1;
}

}  // namespace

std::vector<int> depthOrder(const std::vector<ProjectedBox>& boxes) {
    const size_t n = boxes.size();
    std::vector<int> order;
    order.reserve(n);
    auto nearer = [&](int a, int b) { return centreDepth(boxes[(size_t)a]) < centreDepth(boxes[(size_t)b]) - 0.02; };
    // Comparing every pair is for scenes of a page's size; past that only the
    // centres count
    constexpr size_t kPairs = 256;
    if (n > kPairs) {
        for (size_t i = 0; i < n; i++) order.push_back((int)i);
        std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
            return centreDepth(boxes[(size_t)a]) < centreDepth(boxes[(size_t)b]);
        });
        return order;
    }
    std::vector<std::vector<int>> over(n);  // the boxes that paint after each one
    std::vector<int> waiting(n, 0);         // how many must paint before it
    for (size_t i = 0; i < n; i++) {
        for (size_t j = i + 1; j < n; j++) {
            const int after = paintsAfter(boxes[i], boxes[j]);
            if (after > 0) {
                over[i].push_back((int)j);
                waiting[j]++;
            } else if (after < 0) {
                over[j].push_back((int)i);
                waiting[i]++;
            }
        }
    }
    std::vector<bool> done(n, false);
    while (order.size() < n) {
        int next = -1;
        for (size_t i = 0; i < n && next < 0; i++)
            if (!done[i] && waiting[i] <= 0) next = (int)i;
        if (next < 0) {
            // They cover each other in a ring: the furthest one goes first
            for (size_t i = 0; i < n; i++)
                if (!done[i] && (next < 0 || nearer((int)i, next))) next = (int)i;
        }
        done[(size_t)next] = true;
        order.push_back(next);
        for (int later : over[(size_t)next]) waiting[(size_t)later]--;
    }
    return order;
}

bool toBoxSpace(const LayoutBox& box, float& x, float& y) {
    Affine m, inverse;
    if (!boxTransform(box, box.screenX, box.screenY, m)) return true;
    return m.invert(inverse) && inverse.shows(x, y) && (inverse.map(x, y), true);
}

}  // namespace ZepraBrowser
