// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file canvas2d_bindings.cpp
 * @brief The 2D context for page scripts (HTML Living Standard, 4.12.5.1):
 *        CanvasRenderingContext2D and its OffscreenCanvas twin, Path2D,
 *        CanvasGradient, CanvasPattern and TextMetrics. The methods and
 *        attributes are on the interfaces' prototypes, where scripts look
 *        them up and patch them; the state is NXRender's.
 */

#include "scripting/canvas_objects.hpp"
#include "css/css_computed_style.hpp"

#include "builtins/typed_array.hpp"
#include "runtime/execution/vm.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace Zepra::WebCore {

using namespace CanvasObjects;
using Args = std::vector<Value>;
using Info = FunctionCallInfo;
namespace NX = NXRender;

namespace {

std::string lowerAscii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// rgb()/rgba()/hsl()/hsla() with comma or space syntax and an optional
// alpha (number or percentage), rounded as browsers round it
bool parseColorFunction(const std::string& s, NX::Color& out) {
    size_t open = s.find('('), close = s.rfind(')');
    if (open == std::string::npos || close == std::string::npos || close < open || close + 1 != s.size()) return false;
    std::string name = s.substr(0, open);
    bool hsl = name == "hsl" || name == "hsla";
    if (!hsl && name != "rgb" && name != "rgba") return false;
    std::string inner = s.substr(open + 1, close - open - 1);
    for (char& c : inner) {
        if (c == ',' || c == '/') c = ' ';
    }
    std::vector<std::pair<double, bool>> parts;  // value, is percentage
    const char* p = inner.c_str();
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        char* end = nullptr;
        double v = std::strtod(p, &end);
        if (end == p) return false;
        p = end;
        bool percent = false;
        if (*p == '%') { percent = true; p++; }
        else if (hsl && parts.empty() && std::strncmp(p, "deg", 3) == 0) p += 3;
        if (*p && *p != ' ') return false;
        parts.push_back({v, percent});
    }
    if (parts.size() != 3 && parts.size() != 4) return false;
    auto clamp01 = [](double v) { return std::clamp(v, 0.0, 1.0); };
    double alpha = parts.size() == 4 ? clamp01(parts[3].second ? parts[3].first / 100 : parts[3].first) : 1.0;
    double r, g, b;
    if (!hsl) {
        auto channel = [&](const std::pair<double, bool>& c) {
            return clamp01(c.second ? c.first / 100 : c.first / 255);
        };
        r = channel(parts[0]); g = channel(parts[1]); b = channel(parts[2]);
    } else {
        double h = std::fmod(parts[0].first, 360.0);
        if (h < 0) h += 360;
        double sat = clamp01(parts[1].first / 100), light = clamp01(parts[2].first / 100);
        auto f = [&](double n) {
            double k = std::fmod(n + h / 30, 12.0);
            double a = sat * std::min(light, 1 - light);
            return light - a * std::max(-1.0, std::min({k - 3, 9 - k, 1.0}));
        };
        r = f(0); g = f(8); b = f(4);
    }
    auto byte = [](double v) { return static_cast<uint8_t>(std::lround(v * 255)); };
    out = NX::Color(byte(r), byte(g), byte(b), byte(alpha));
    return true;
}

// A CSS colour, or false when the string isn't one
bool parseColor(const std::string& input, NX::Color& out) {
    std::string s = lowerAscii(input);
    s.erase(0, s.find_first_not_of(" \t\n\r\f"));
    s.erase(s.find_last_not_of(" \t\n\r\f") + 1);
    if (s.empty()) return false;
    if (s == "transparent") {
        out = NX::Color(0, 0, 0, 0);
        return true;
    }
    if (s == "currentcolor") {
        out = NX::Color(0, 0, 0);
        return true;
    }
    if (parseColorFunction(s, out)) return true;
    if (s[0] == '#') {
        size_t n = s.size() - 1;
        if ((n != 3 && n != 4 && n != 6 && n != 8) ||
            s.find_first_not_of("0123456789abcdef", 1) != std::string::npos) return false;
    }
    CSSColor c;
    if (!CSSColor::tryParse(s, c)) return false;
    out = NX::Color(c.r, c.g, c.b, c.a);
    return true;
}

// The canvas spec's serialization: #rrggbb when opaque, else rgba(r, g, b, a)
std::string serializeColor(const NX::Color& c) {
    char buf[64];
    if (c.a == 255) {
        std::snprintf(buf, sizeof buf, "#%02x%02x%02x", c.r, c.g, c.b);
        return buf;
    }
    // Shortest alpha that reads back as the same byte
    std::string alpha = "0";
    for (int digits = 1; digits <= 4; digits++) {
        char a[16];
        std::snprintf(a, sizeof a, "%.*f", digits, c.a / 255.0);
        if (static_cast<int>(std::lround(std::atof(a) * 255)) == c.a || digits == 4) {
            alpha = a;
            while (alpha.size() > 1 && alpha.back() == '0') alpha.pop_back();
            if (alpha.back() == '.') alpha.pop_back();
            break;
        }
    }
    std::snprintf(buf, sizeof buf, "rgba(%d, %d, %d, %s)", c.r, c.g, c.b, alpha.c_str());
    return buf;
}

struct Named { const char* name; int value; };

const Named kCompositeOps[] = {
    {"source-over", int(NX::CompositeOp::SourceOver)}, {"source-in", int(NX::CompositeOp::SourceIn)},
    {"source-out", int(NX::CompositeOp::SourceOut)}, {"source-atop", int(NX::CompositeOp::SourceAtop)},
    {"destination-over", int(NX::CompositeOp::DestinationOver)}, {"destination-in", int(NX::CompositeOp::DestinationIn)},
    {"destination-out", int(NX::CompositeOp::DestinationOut)}, {"destination-atop", int(NX::CompositeOp::DestinationAtop)},
    {"lighter", int(NX::CompositeOp::Lighter)}, {"copy", int(NX::CompositeOp::Copy)}, {"xor", int(NX::CompositeOp::Xor)},
    {"multiply", int(NX::CompositeOp::Multiply)}, {"screen", int(NX::CompositeOp::Screen)},
    {"overlay", int(NX::CompositeOp::Overlay)}, {"darken", int(NX::CompositeOp::Darken)},
    {"lighten", int(NX::CompositeOp::Lighten)}, {"color-dodge", int(NX::CompositeOp::ColorDodge)},
    {"color-burn", int(NX::CompositeOp::ColorBurn)}, {"hard-light", int(NX::CompositeOp::HardLight)},
    {"soft-light", int(NX::CompositeOp::SoftLight)}, {"difference", int(NX::CompositeOp::Difference)},
    {"exclusion", int(NX::CompositeOp::Exclusion)}, {"hue", int(NX::CompositeOp::Hue)},
    {"saturation", int(NX::CompositeOp::Saturation)}, {"color", int(NX::CompositeOp::ColorOp)},
    {"luminosity", int(NX::CompositeOp::Luminosity)},
};
const Named kLineCaps[] = {{"butt", int(NX::LineCap::Butt)}, {"round", int(NX::LineCap::Round)},
                           {"square", int(NX::LineCap::Square)}};
const Named kLineJoins[] = {{"miter", int(NX::LineJoin::Miter)}, {"round", int(NX::LineJoin::Round)},
                            {"bevel", int(NX::LineJoin::Bevel)}};
const Named kTextAligns[] = {{"start", int(NX::TextAlign2D::Start)}, {"end", int(NX::TextAlign2D::End)},
                             {"left", int(NX::TextAlign2D::Left)}, {"right", int(NX::TextAlign2D::Right)},
                             {"center", int(NX::TextAlign2D::Center)}};
const Named kBaselines[] = {{"top", int(NX::TextBaseline::Top)}, {"hanging", int(NX::TextBaseline::Hanging)},
                            {"middle", int(NX::TextBaseline::Middle)}, {"alphabetic", int(NX::TextBaseline::Alphabetic)},
                            {"ideographic", int(NX::TextBaseline::Ideographic)}, {"bottom", int(NX::TextBaseline::Bottom)}};

template <size_t N>
bool lookup(const Named (&table)[N], const std::string& name, int& out) {
    for (const auto& entry : table) {
        if (name == entry.name) {
            out = entry.value;
            return true;
        }
    }
    return false;
}

template <size_t N>
const char* nameOf(const Named (&table)[N], int value) {
    for (const auto& entry : table) {
        if (entry.value == value) return entry.name;
    }
    return table[0].name;
}

NX::FillRule fillRule(const Value& v) {
    if (v.isUndefined()) return NX::FillRule::NonZero;
    const std::string rule = v.toString();
    if (rule == "evenodd") return NX::FillRule::EvenOdd;
    if (rule == "nonzero") return NX::FillRule::NonZero;
    throw JSError("TypeError", "The provided value '" + rule + "' is not a valid enum value of type CanvasFillRule.");
}

/// A DOMMatrix, or a dictionary with its members (a or m11, b or m12, ...)
NX::CanvasMatrix matrixArgument(const Value& v) {
    if (!v.isObject()) return {};
    Object* m = v.asObject();
    auto field = [m](const char* name, const char* alias, float fallback) {
        Value value = m->get(name);
        if (value.isUndefined()) value = m->get(alias);
        return value.isUndefined() ? fallback : static_cast<float>(value.toNumber());
    };
    return {field("a", "m11", 1), field("b", "m12", 0), field("c", "m21", 0),
            field("d", "m22", 1), field("e", "m41", 0), field("f", "m42", 0)};
}

// ------------------------------------------------------------------
// Paths
// ------------------------------------------------------------------

NX::Path2D& pathOf(Path2DObject& object) { return object.path; }
NX::CanvasRenderingContext2D& pathOf(Context2DObject& object) { return *object.ctx; }

void checkRadius(const Value& v) {
    if (v.toNumber() < 0) throw JSError("IndexSizeError", "The radius provided (" + v.toString() + ") is negative.");
}

/// roundRect()'s radii: a number, a DOMPointInit or a list of one to four of them
void readRadii(const Value& v, float rx[4], float ry[4]) {
    std::vector<Value> list;
    if (v.isObject()) {
        Object* object = v.asObject();
        const bool listed = object->isArray() || !object->get("length").isUndefined();
        if (listed) {
            const size_t n = lengthOf(object);
            if (n < 1 || n > 4) throw JSError("RangeError", std::to_string(n) + " radii provided. Between one and four radii are necessary.");
            for (size_t i = 0; i < n; i++) list.push_back(object->get(static_cast<uint32_t>(i)));
        } else {
            list.push_back(v);
        }
    } else {
        list.push_back(v.isUndefined() ? Value::number(0) : v);
    }
    static constexpr int kOf[4][4] = {{0, 0, 0, 0}, {0, 1, 0, 1}, {0, 1, 2, 1}, {0, 1, 2, 3}};
    for (int corner = 0; corner < 4; corner++) {
        const Value& r = list[kOf[list.size() - 1][corner]];
        if (r.isObject()) {
            auto axis = [&r](const char* name) {
                const Value value = r.asObject()->get(name);
                return value.isUndefined() ? 0.0f : static_cast<float>(value.toNumber());
            };
            rx[corner] = axis("x");
            ry[corner] = axis("y");
        } else {
            rx[corner] = ry[corner] = static_cast<float>(r.toNumber());
        }
        if (rx[corner] < 0 || ry[corner] < 0) throw JSError("RangeError", "Radius value " + r.toString() + " is negative.");
    }
}

/// CanvasPath, which contexts and Path2D objects share
template <typename T>
void installPathMethods(Object* proto) {
    method<T>(proto, "closePath", 0, [](T& self, const Info&) {
        pathOf(self).closePath();
        return Value::undefined();
    });
    method<T>(proto, "moveTo", 2, [](T& self, const Info& info) {
        const Args& a = info.arguments();
        need(a, 2, "moveTo");
        pathOf(self).moveTo(num(a, 0), num(a, 1));
        return Value::undefined();
    });
    method<T>(proto, "lineTo", 2, [](T& self, const Info& info) {
        const Args& a = info.arguments();
        need(a, 2, "lineTo");
        pathOf(self).lineTo(num(a, 0), num(a, 1));
        return Value::undefined();
    });
    method<T>(proto, "quadraticCurveTo", 4, [](T& self, const Info& info) {
        const Args& a = info.arguments();
        need(a, 4, "quadraticCurveTo");
        pathOf(self).quadraticCurveTo(num(a, 0), num(a, 1), num(a, 2), num(a, 3));
        return Value::undefined();
    });
    method<T>(proto, "bezierCurveTo", 6, [](T& self, const Info& info) {
        const Args& a = info.arguments();
        need(a, 6, "bezierCurveTo");
        pathOf(self).bezierCurveTo(num(a, 0), num(a, 1), num(a, 2), num(a, 3), num(a, 4), num(a, 5));
        return Value::undefined();
    });
    method<T>(proto, "arcTo", 5, [](T& self, const Info& info) {
        const Args& a = info.arguments();
        need(a, 5, "arcTo");
        checkRadius(a[4]);
        pathOf(self).arcTo(num(a, 0), num(a, 1), num(a, 2), num(a, 3), num(a, 4));
        return Value::undefined();
    });
    method<T>(proto, "arc", 5, [](T& self, const Info& info) {
        const Args& a = info.arguments();
        need(a, 5, "arc");
        checkRadius(a[2]);
        pathOf(self).arc(num(a, 0), num(a, 1), num(a, 2), num(a, 3), num(a, 4), info.argument(5).toBoolean());
        return Value::undefined();
    });
    method<T>(proto, "ellipse", 7, [](T& self, const Info& info) {
        const Args& a = info.arguments();
        need(a, 7, "ellipse");
        checkRadius(a[2]);
        checkRadius(a[3]);
        pathOf(self).ellipse(num(a, 0), num(a, 1), num(a, 2), num(a, 3), num(a, 4), num(a, 5), num(a, 6),
                             info.argument(7).toBoolean());
        return Value::undefined();
    });
    method<T>(proto, "rect", 4, [](T& self, const Info& info) {
        const Args& a = info.arguments();
        need(a, 4, "rect");
        pathOf(self).rect(num(a, 0), num(a, 1), num(a, 2), num(a, 3));
        return Value::undefined();
    });
    method<T>(proto, "roundRect", 4, [](T& self, const Info& info) {
        const Args& a = info.arguments();
        need(a, 4, "roundRect");
        float rx[4], ry[4];
        readRadii(info.argument(4), rx, ry);
        pathOf(self).roundRect(num(a, 0), num(a, 1), num(a, 2), num(a, 3), rx, ry);
        return Value::undefined();
    });
}

// ------------------------------------------------------------------
// Styles
// ------------------------------------------------------------------

// A gradient or pattern may change while it is in use: before drawing, the
// context gets the stops or the transform it has now
void syncStyle(Context2DObject& self, bool fill) {
    const Value& style = fill ? self.state.fill : self.state.stroke;
    if (!style.isObject()) return;
    NX::CanvasRenderingContext2D& ctx = *self.ctx;
    if (auto* g = objectAs<CanvasGradientObject>(style)) {
        const NX::CanvasFillStyle& used = fill ? ctx.fillStyle() : ctx.strokeStyle();
        if (used.gradient.stops.size() == g->gradient.stops.size()) return;  // stops are only ever added
        fill ? ctx.setFillStyle(g->gradient) : ctx.setStrokeStyle(g->gradient);
    } else if (auto* p = objectAs<CanvasPatternObject>(style)) {
        p->pattern.smooth = ctx.imageSmoothingEnabled();
        fill ? ctx.setFillStyle(p->pattern) : ctx.setStrokeStyle(p->pattern);
    }
}

void setStyle(Context2DObject& self, bool fill, const Value& v) {
    NX::CanvasRenderingContext2D& ctx = *self.ctx;
    Value& slot = fill ? self.state.fill : self.state.stroke;
    if (auto* g = objectAs<CanvasGradientObject>(v)) {
        fill ? ctx.setFillStyle(g->gradient) : ctx.setStrokeStyle(g->gradient);
        slot = v;
        self.gcWrite(v);
    } else if (auto* p = objectAs<CanvasPatternObject>(v)) {
        fill ? ctx.setFillStyle(p->pattern) : ctx.setStrokeStyle(p->pattern);
        slot = v;
        self.gcWrite(v);
    } else {
        NX::Color color;
        if (!parseColor(v.toString(), color)) return;  // invalid values are ignored
        fill ? ctx.setFillStyle(color) : ctx.setStrokeStyle(color);
        slot = Value::undefined();
    }
}

Value getStyle(Context2DObject& self, bool fill) {
    const Value& slot = fill ? self.state.fill : self.state.stroke;
    if (slot.isObject()) return slot;
    return str(serializeColor((fill ? self.ctx->fillStyle() : self.ctx->strokeStyle()).color));
}

/// A CSS length for letterSpacing and wordSpacing, in px
bool parseSpacing(const std::string& text, float fontSize, float& px, std::string& serialized) {
    char* end = nullptr;
    const double v = std::strtod(text.c_str(), &end);
    if (end == text.c_str() || !std::isfinite(v)) return false;
    std::string unit = lowerAscii(end);
    unit.erase(unit.find_last_not_of(" \t\n\r\f") + 1);
    static const std::pair<const char*, double> kUnits[] = {
        {"px", 1}, {"pt", 4.0 / 3}, {"pc", 16}, {"in", 96}, {"cm", 96 / 2.54}, {"mm", 96 / 25.4}, {"rem", 16}};
    if (unit == "em") {
        px = static_cast<float>(v * fontSize);
    } else if (unit.empty() && v == 0) {
        px = 0;
        unit = "px";
    } else {
        const auto* found = std::find_if(std::begin(kUnits), std::end(kUnits), [&](const auto& u) { return unit == u.first; });
        if (found == std::end(kUnits)) return false;
        px = static_cast<float>(v * found->second);
    }
    char buf[48];
    std::snprintf(buf, sizeof buf, "%g%s", v, unit.c_str());
    serialized = buf;
    return true;
}

template <size_t N>
void enumAccessor(Object* proto, const char* name, const Named (&table)[N], int (*get)(const NX::CanvasRenderingContext2D&),
                  void (*set)(NX::CanvasRenderingContext2D&, int)) {
    accessor<Context2DObject>(proto, name,
        [&table, get](Context2DObject& self) { return str(nameOf(table, get(*self.ctx))); },
        [&table, set](Context2DObject& self, const Value& v) {
            int value;
            if (lookup(table, v.toString(), value)) set(*self.ctx, value);
        });
}

/// An attribute that is one of a few words and that drawing here doesn't use: it reads back
void wordAccessor(Object* proto, const char* name, std::string Context2DObject::State::* member,
                  std::initializer_list<const char*> words) {
    accessor<Context2DObject>(proto, name,
        [member](Context2DObject& self) { return str(self.state.*member); },
        [member, words = std::vector<std::string>(words.begin(), words.end())](Context2DObject& self, const Value& v) {
            const std::string word = v.toString();
            if (std::find(words.begin(), words.end(), word) != words.end()) self.state.*member = word;
        });
}

bool readImageData(const Value& v, NX::ImageData& out) {
    if (!v.isObject()) return false;
    Object* obj = v.asObject();
    int w = sizeArgument(obj->get("width").toNumber());
    int h = sizeArgument(obj->get("height").toNumber());
    Value data = obj->get("data");
    if (w <= 0 || h <= 0 || !data.isObject()) return false;
    Object* bytes = data.asObject();
    size_t n = static_cast<size_t>(w) * h * 4;
    // An ImageData always has all its bytes: never allocate for a size without them
    if (n / 4 > kMaxImagePixels || (dynamic_cast<Builtins::TypedArrayObject*>(bytes) ? static_cast<Builtins::TypedArrayObject*>(bytes)->length() : bytes->length()) < n) return false;
    out = NX::ImageData(w, h);
    if (auto* typed = dynamic_cast<Builtins::TypedArrayObject*>(bytes)) {
        if (typed->type() == Builtins::TypedArrayType::Uint8Clamped || typed->type() == Builtins::TypedArrayType::Uint8) {
            std::memcpy(out.data.data(), typed->data(), std::min(n, typed->byteLength()));
            return true;
        }
    }
    for (size_t i = 0; i < n; i++) {
        double b = bytes->get(static_cast<uint32_t>(i)).toNumber();
        out.data[i] = static_cast<uint8_t>(b > 0 ? std::lround(std::min(b, 255.0)) : 0);
    }
    return true;
}

} // namespace

// ==================================================================
// Interfaces
// ==================================================================

Object* CanvasRegistry::interfaceOf(Object* window, const char* name, Function* constructor) {
    auto* proto = kept_.keep(new Object());
    tagInterface(proto, name);
    if (!constructor) {
        constructor = createNativeFunction(name, [](Context*, const Args&) -> Value {
            throw JSError("TypeError", "Illegal constructor");
        }, 0);
    }
    constructor->set("prototype", Value::object(proto));
    defineHidden(proto, "constructor", Value::object(constructor));
    if (vm_) vm_->setGlobal(name, Value::object(constructor));
    if (window) defineHidden(window, name, Value::object(constructor));
    return proto;
}

void CanvasRegistry::install2D(Object* window) {
    // new Path2D(), new Path2D(path), new Path2D(svgPathData)
    auto* path2d = createNativeFunction("Path2D", [this](Context*, const Args& a) -> Value {
        auto* obj = new Path2DObject();
        obj->setPrototype(path2dPrototype_);
        if (!a.empty() && !a[0].isUndefined()) {
            if (auto* other = objectAs<Path2DObject>(a[0])) obj->path = other->path;
            else obj->path = NX::Path2D(a[0].toString());
        }
        return Value::object(obj);
    }, 0);
    path2dPrototype_ = interfaceOf(window, "Path2D", path2d);
    installPathMethods<Path2DObject>(path2dPrototype_);
    method<Path2DObject>(path2dPrototype_, "addPath", 1, [](Path2DObject& self, const Info& info) {
        auto* other = objectAs<Path2DObject>(info.argument(0));
        if (!other) throw JSError("TypeError", "Failed to execute 'addPath' on 'Path2D': parameter 1 is not of type 'Path2D'.");
        const NX::Path2D added = other->path;  // it may be the path itself
        if (info.argument(1).isObject()) self.path.addPath(added, matrixArgument(info.argument(1)));
        else self.path.addPath(added);
        return Value::undefined();
    });

    gradientPrototype_ = interfaceOf(window, "CanvasGradient", nullptr);
    method<CanvasGradientObject>(gradientPrototype_, "addColorStop", 2, [](CanvasGradientObject& self, const Info& info) {
        need(info.arguments(), 2, "addColorStop");
        const double offset = info.argument(0).toNumber();
        if (!std::isfinite(offset)) throw JSError("TypeError", "Failed to execute 'addColorStop' on 'CanvasGradient': The provided double value is non-finite.");
        if (offset < 0 || offset > 1) {
            throw JSError("IndexSizeError", "The provided value (" + info.argument(0).toString() + ") is outside the range (0.0, 1.0).");
        }
        NX::Color color;
        if (!parseColor(info.argument(1).toString(), color)) {
            Zepra::Runtime::VM::throwDomException("SyntaxError", "The value provided ('" + info.argument(1).toString() + "') could not be parsed as a color.");
        }
        self.gradient.addColorStop(static_cast<float>(offset), color);
        return Value::undefined();
    });

    patternPrototype_ = interfaceOf(window, "CanvasPattern", nullptr);
    method<CanvasPatternObject>(patternPrototype_, "setTransform", 0, [](CanvasPatternObject& self, const Info& info) {
        // The pattern maps user space to image pixels through the inverse
        const NX::CanvasMatrix m = matrixArgument(info.argument(0));
        if (m.invertible()) self.pattern.transform = m.inverse();
        return Value::undefined();
    });

    metricsPrototype_ = interfaceOf(window, "TextMetrics", nullptr);
    static constexpr std::pair<const char*, float NX::CanvasTextMetrics::*> kMetrics[] = {
        {"width", &NX::CanvasTextMetrics::width},
        {"actualBoundingBoxLeft", &NX::CanvasTextMetrics::actualBoundingBoxLeft},
        {"actualBoundingBoxRight", &NX::CanvasTextMetrics::actualBoundingBoxRight},
        {"actualBoundingBoxAscent", &NX::CanvasTextMetrics::actualBoundingBoxAscent},
        {"actualBoundingBoxDescent", &NX::CanvasTextMetrics::actualBoundingBoxDescent},
        {"fontBoundingBoxAscent", &NX::CanvasTextMetrics::fontBoundingBoxAscent},
        {"fontBoundingBoxDescent", &NX::CanvasTextMetrics::fontBoundingBoxDescent},
        {"emHeightAscent", &NX::CanvasTextMetrics::emHeightAscent},
        {"emHeightDescent", &NX::CanvasTextMetrics::emHeightDescent},
        {"hangingBaseline", &NX::CanvasTextMetrics::hangingBaseline},
        {"alphabeticBaseline", &NX::CanvasTextMetrics::alphabeticBaseline},
        {"ideographicBaseline", &NX::CanvasTextMetrics::ideographicBaseline}};
    for (const auto& [name, member] : kMetrics) {
        accessor<TextMetricsObject>(metricsPrototype_, name,
                                    [member = member](TextMetricsObject& self) { return Value::number(self.metrics.*member); }, nullptr);
    }

    context2dPrototype_ = interfaceOf(window, "CanvasRenderingContext2D", nullptr);
    installContext2D(context2dPrototype_);
    offscreenContext2dPrototype_ = interfaceOf(window, "OffscreenCanvasRenderingContext2D", nullptr);
    installContext2D(offscreenContext2dPrototype_);
}

// ==================================================================
// The context's prototype
// ==================================================================

void CanvasRegistry::installContext2D(Object* proto) {
    using Self = Context2DObject;
    accessor<Self>(proto, "canvas", [](Self& self) { return self.canvas; }, nullptr);

    // --- State ---
    method<Self>(proto, "save", 0, [](Self& self, const Info&) {
        self.ctx->save();
        self.saved.push_back(self.state);
        return Value::undefined();
    });
    method<Self>(proto, "restore", 0, [](Self& self, const Info&) {
        self.ctx->restore();
        if (!self.saved.empty()) {
            self.state = std::move(self.saved.back());
            self.saved.pop_back();
        }
        return Value::undefined();
    });
    method<Self>(proto, "reset", 0, [](Self& self, const Info&) {
        self.ctx->reset();
        self.resetState();
        return Value::undefined();
    });
    method<Self>(proto, "isContextLost", 0, [](Self&, const Info&) { return Value::boolean(false); });
    method<Self>(proto, "getContextAttributes", 0, [](Self& self, const Info&) {
        auto* r = new Object();
        r->set("alpha", Value::boolean(self.alpha));
        r->set("colorSpace", str("srgb"));
        r->set("desynchronized", Value::boolean(self.desynchronized));
        r->set("willReadFrequently", Value::boolean(self.willReadFrequently));
        return Value::object(r);
    });
    // The page draws its own focus rings here: this one is the user agent's to leave out
    method<Self>(proto, "drawFocusIfNeeded", 1, [](Self&, const Info&) { return Value::undefined(); });

    // --- Transforms ---
    method<Self>(proto, "scale", 2, [](Self& self, const Info& info) {
        const Args& a = info.arguments();
        need(a, 2, "scale");
        self.ctx->scale(num(a, 0), num(a, 1));
        return Value::undefined();
    });
    method<Self>(proto, "rotate", 1, [](Self& self, const Info& info) {
        need(info.arguments(), 1, "rotate");
        self.ctx->rotate(num(info.arguments(), 0));
        return Value::undefined();
    });
    method<Self>(proto, "translate", 2, [](Self& self, const Info& info) {
        const Args& a = info.arguments();
        need(a, 2, "translate");
        self.ctx->translate(num(a, 0), num(a, 1));
        return Value::undefined();
    });
    method<Self>(proto, "transform", 6, [](Self& self, const Info& info) {
        const Args& a = info.arguments();
        need(a, 6, "transform");
        self.ctx->transform(num(a, 0), num(a, 1), num(a, 2), num(a, 3), num(a, 4), num(a, 5));
        return Value::undefined();
    });
    method<Self>(proto, "setTransform", 0, [](Self& self, const Info& info) {
        const Args& a = info.arguments();
        if (a.size() < 2) {  // a DOMMatrix-like object, or nothing: the identity
            const NX::CanvasMatrix m = matrixArgument(info.argument(0));
            self.ctx->setTransform(m.a, m.b, m.c, m.d, m.e, m.f);
        } else {
            need(a, 6, "setTransform");
            self.ctx->setTransform(num(a, 0), num(a, 1), num(a, 2), num(a, 3), num(a, 4), num(a, 5));
        }
        return Value::undefined();
    });
    method<Self>(proto, "resetTransform", 0, [](Self& self, const Info&) {
        self.ctx->resetTransform();
        return Value::undefined();
    });
    method<Self>(proto, "getTransform", 0, [this](Self& self, const Info&) {
        const NX::CanvasMatrix& m = self.ctx->currentTransform();
        std::vector<Value> values;
        for (float v : {m.a, m.b, m.c, m.d, m.e, m.f}) values.push_back(Value::number(v));
        const Value matrix = vm_ ? vm_->getGlobal("DOMMatrix") : Value::undefined();
        if (matrix.isObject() && matrix.asObject()->isFunction()) {
            return vm_->construct(static_cast<Function*>(matrix.asObject()), {Value::object(new Array(std::move(values)))});
        }
        auto* r = new Object();
        static constexpr const char* kNames[] = {"a", "b", "c", "d", "e", "f"};
        for (size_t i = 0; i < 6; i++) r->set(kNames[i], values[i]);
        return Value::object(r);
    });

    // --- Styles ---
    accessor<Self>(proto, "fillStyle", [](Self& self) { return getStyle(self, true); },
                   [](Self& self, const Value& v) { setStyle(self, true, v); });
    accessor<Self>(proto, "strokeStyle", [](Self& self) { return getStyle(self, false); },
                   [](Self& self, const Value& v) { setStyle(self, false, v); });

    using Ctx = NX::CanvasRenderingContext2D;
    auto number = [proto](const char* name, float (Ctx::*get)() const, void (Ctx::*set)(float)) {
        accessor<Self>(proto, name, [get](Self& self) { return Value::number(((*self.ctx).*get)()); },
                       [set](Self& self, const Value& v) { ((*self.ctx).*set)(static_cast<float>(v.toNumber())); });
    };
    number("globalAlpha", &Ctx::globalAlpha, &Ctx::setGlobalAlpha);
    number("lineWidth", &Ctx::lineWidth, &Ctx::setLineWidth);
    number("miterLimit", &Ctx::miterLimit, &Ctx::setMiterLimit);
    number("lineDashOffset", &Ctx::lineDashOffset, &Ctx::setLineDashOffset);
    number("shadowBlur", &Ctx::shadowBlur, &Ctx::setShadowBlur);
    number("shadowOffsetX", &Ctx::shadowOffsetX, &Ctx::setShadowOffsetX);
    number("shadowOffsetY", &Ctx::shadowOffsetY, &Ctx::setShadowOffsetY);
    accessor<Self>(proto, "shadowColor", [](Self& self) { return str(serializeColor(self.ctx->shadowColor())); },
                   [](Self& self, const Value& v) {
                       NX::Color c;
                       if (parseColor(v.toString(), c)) self.ctx->setShadowColor(c);
                   });

    enumAccessor(proto, "lineCap", kLineCaps, [](const Ctx& c) { return int(c.lineCap()); },
                 [](Ctx& c, int v) { c.setLineCap(NX::LineCap(v)); });
    enumAccessor(proto, "lineJoin", kLineJoins, [](const Ctx& c) { return int(c.lineJoin()); },
                 [](Ctx& c, int v) { c.setLineJoin(NX::LineJoin(v)); });
    enumAccessor(proto, "globalCompositeOperation", kCompositeOps, [](const Ctx& c) { return int(c.globalCompositeOperation()); },
                 [](Ctx& c, int v) { c.setGlobalCompositeOperation(NX::CompositeOp(v)); });
    enumAccessor(proto, "textAlign", kTextAligns, [](const Ctx& c) { return int(c.textAlign()); },
                 [](Ctx& c, int v) { c.setTextAlign(NX::TextAlign2D(v)); });
    enumAccessor(proto, "textBaseline", kBaselines, [](const Ctx& c) { return int(c.textBaseline()); },
                 [](Ctx& c, int v) { c.setTextBaseline(NX::TextBaseline(v)); });

    accessor<Self>(proto, "font", [](Self& self) { return str(self.ctx->font()); },
                   [](Self& self, const Value& v) { self.ctx->setFont(v.toString()); });
    accessor<Self>(proto, "direction", [](Self& self) { return str(self.ctx->direction()); },
                   [](Self& self, const Value& v) {
                       const std::string d = v.toString();
                       if (d == "ltr" || d == "rtl" || d == "inherit") self.ctx->setDirection(d);
                   });
    auto spacing = [proto](const char* name, std::string Self::State::* member, void (Ctx::*set)(float)) {
        accessor<Self>(proto, name, [member](Self& self) { return str(self.state.*member); },
                       [member, set](Self& self, const Value& v) {
                           const NX::CanvasTextMetrics m = self.ctx->measureText("");
                           float px;
                           std::string text;
                           if (!parseSpacing(v.toString(), m.emHeightAscent + m.emHeightDescent, px, text)) return;
                           self.state.*member = text;
                           ((*self.ctx).*set)(px);
                       });
    };
    spacing("letterSpacing", &Self::State::letterSpacing, &Ctx::setLetterSpacing);
    spacing("wordSpacing", &Self::State::wordSpacing, &Ctx::setWordSpacing);
    wordAccessor(proto, "fontKerning", &Self::State::fontKerning, {"auto", "normal", "none"});
    wordAccessor(proto, "fontStretch", &Self::State::fontStretch,
                 {"ultra-condensed", "extra-condensed", "condensed", "semi-condensed", "normal", "semi-expanded", "expanded",
                  "extra-expanded", "ultra-expanded"});
    wordAccessor(proto, "fontVariantCaps", &Self::State::fontVariantCaps,
                 {"normal", "small-caps", "all-small-caps", "petite-caps", "all-petite-caps", "unicase", "titling-caps"});
    wordAccessor(proto, "textRendering", &Self::State::textRendering,
                 {"auto", "optimizeSpeed", "optimizeLegibility", "geometricPrecision"});

    accessor<Self>(proto, "imageSmoothingEnabled", [](Self& self) { return Value::boolean(self.ctx->imageSmoothingEnabled()); },
                   [](Self& self, const Value& v) { self.ctx->setImageSmoothingEnabled(v.toBoolean()); });
    accessor<Self>(proto, "imageSmoothingQuality", [](Self& self) { return str(self.ctx->imageSmoothingQuality()); },
                   [](Self& self, const Value& v) {
                       const std::string q = v.toString();
                       if (q == "low" || q == "medium" || q == "high") self.ctx->setImageSmoothingQuality(q);
                   });
    accessor<Self>(proto, "filter", [](Self& self) { return str(self.ctx->filter()); },
                   [](Self& self, const Value& v) {
                       const std::string text = v.toString();
                       std::vector<NX::Canvas2D::FilterOp> ops;
                       if (NX::Canvas2D::parseFilter(text, ops, parseColor)) self.ctx->setFilter(text, std::move(ops));
                   });

    method<Self>(proto, "setLineDash", 1, [](Self& self, const Info& info) {
        if (!info.argument(0).isObject()) throw JSError("TypeError", "Failed to execute 'setLineDash': The object must have a callable @@iterator property.");
        Object* list = info.argument(0).asObject();
        std::vector<float> segments;
        const size_t n = std::min<size_t>(lengthOf(list), 1024);
        for (size_t i = 0; i < n; i++) segments.push_back(static_cast<float>(list->get(static_cast<uint32_t>(i)).toNumber()));
        self.ctx->setLineDash(segments);
        return Value::undefined();
    });
    method<Self>(proto, "getLineDash", 0, [](Self& self, const Info&) {
        std::vector<Value> out;
        for (float v : self.ctx->getLineDash()) out.push_back(Value::number(v));
        return Value::object(new Array(std::move(out)));
    });

    // --- Paths ---
    method<Self>(proto, "beginPath", 0, [](Self& self, const Info&) {
        self.ctx->beginPath();
        return Value::undefined();
    });
    installPathMethods<Self>(proto);
    // fill, clip and the point tests take an optional path before their own arguments
    method<Self>(proto, "fill", 0, [](Self& self, const Info& info) {
        syncStyle(self, true);
        if (auto* p = objectAs<Path2DObject>(info.argument(0))) self.ctx->fill(p->path, fillRule(info.argument(1)));
        else self.ctx->fill(fillRule(info.argument(0)));
        return Value::undefined();
    });
    method<Self>(proto, "stroke", 0, [](Self& self, const Info& info) {
        syncStyle(self, false);
        if (auto* p = objectAs<Path2DObject>(info.argument(0))) self.ctx->stroke(p->path);
        else self.ctx->stroke();
        return Value::undefined();
    });
    method<Self>(proto, "clip", 0, [](Self& self, const Info& info) {
        if (auto* p = objectAs<Path2DObject>(info.argument(0))) self.ctx->clip(p->path, fillRule(info.argument(1)));
        else self.ctx->clip(fillRule(info.argument(0)));
        return Value::undefined();
    });
    method<Self>(proto, "isPointInPath", 2, [](Self& self, const Info& info) {
        const Args& a = info.arguments();
        if (auto* p = objectAs<Path2DObject>(info.argument(0))) {
            need(a, 3, "isPointInPath");
            return Value::boolean(self.ctx->isPointInPath(p->path, num(a, 1), num(a, 2), fillRule(info.argument(3))));
        }
        need(a, 2, "isPointInPath");
        return Value::boolean(self.ctx->isPointInPath(num(a, 0), num(a, 1), fillRule(info.argument(2))));
    });
    method<Self>(proto, "isPointInStroke", 2, [](Self& self, const Info& info) {
        const Args& a = info.arguments();
        if (auto* p = objectAs<Path2DObject>(info.argument(0))) {
            need(a, 3, "isPointInStroke");
            return Value::boolean(self.ctx->isPointInStroke(p->path, num(a, 1), num(a, 2)));
        }
        need(a, 2, "isPointInStroke");
        return Value::boolean(self.ctx->isPointInStroke(num(a, 0), num(a, 1)));
    });

    // --- Rectangles ---
    method<Self>(proto, "clearRect", 4, [](Self& self, const Info& info) {
        const Args& a = info.arguments();
        need(a, 4, "clearRect");
        self.ctx->clearRect(num(a, 0), num(a, 1), num(a, 2), num(a, 3));
        return Value::undefined();
    });
    method<Self>(proto, "fillRect", 4, [](Self& self, const Info& info) {
        const Args& a = info.arguments();
        need(a, 4, "fillRect");
        syncStyle(self, true);
        self.ctx->fillRect(num(a, 0), num(a, 1), num(a, 2), num(a, 3));
        return Value::undefined();
    });
    method<Self>(proto, "strokeRect", 4, [](Self& self, const Info& info) {
        const Args& a = info.arguments();
        need(a, 4, "strokeRect");
        syncStyle(self, false);
        self.ctx->strokeRect(num(a, 0), num(a, 1), num(a, 2), num(a, 3));
        return Value::undefined();
    });

    // --- Text ---
    for (const bool stroke : {false, true}) {
        const char* name = stroke ? "strokeText" : "fillText";
        method<Self>(proto, name, 3, [stroke, name](Self& self, const Info& info) {
            const Args& a = info.arguments();
            need(a, 3, name);
            float maxWidth = -1;
            if (!info.argument(3).isUndefined()) {
                maxWidth = num(a, 3);
                if (!(maxWidth > 0)) return Value::undefined();  // NaN, 0 or negative draws nothing
            }
            const std::string text = a[0].toString();
            syncStyle(self, !stroke);
            if (stroke) self.ctx->strokeText(text, num(a, 1), num(a, 2), maxWidth);
            else self.ctx->fillText(text, num(a, 1), num(a, 2), maxWidth);
            return Value::undefined();
        });
    }
    method<Self>(proto, "measureText", 1, [this](Self& self, const Info& info) {
        need(info.arguments(), 1, "measureText");
        auto* metrics = new TextMetricsObject(self.ctx->measureText(info.argument(0).toString()));
        metrics->setPrototype(metricsPrototype_);
        return Value::object(metrics);
    });

    // --- Gradients and patterns ---
    auto gradient = [this](const Args& a, NX::CanvasGradient g) {
        for (const Value& v : a) {
            if (!std::isfinite(v.toNumber())) throw JSError("TypeError", "The provided double value is non-finite.");
        }
        auto* object = new CanvasGradientObject(std::move(g));
        object->setPrototype(gradientPrototype_);
        return Value::object(object);
    };
    method<Self>(proto, "createLinearGradient", 4, [gradient](Self& self, const Info& info) {
        const Args& a = info.arguments();
        need(a, 4, "createLinearGradient");
        return gradient(a, self.ctx->createLinearGradient(num(a, 0), num(a, 1), num(a, 2), num(a, 3)));
    });
    method<Self>(proto, "createRadialGradient", 6, [gradient](Self& self, const Info& info) {
        const Args& a = info.arguments();
        need(a, 6, "createRadialGradient");
        checkRadius(a[2]);
        checkRadius(a[5]);
        return gradient(a, self.ctx->createRadialGradient(num(a, 0), num(a, 1), num(a, 2), num(a, 3), num(a, 4), num(a, 5)));
    });
    method<Self>(proto, "createConicGradient", 3, [gradient](Self& self, const Info& info) {
        const Args& a = info.arguments();
        need(a, 3, "createConicGradient");
        return gradient(a, self.ctx->createConicGradient(num(a, 0), num(a, 1), num(a, 2)));
    });
    // A canvas without pixels is no image source; an <img> without them has not loaded yet
    const auto checkSource = [this](const Value& source, const char* name) {
        CanvasSurface* surface = nullptr;
        int width = 0, height = 0;
        if (source.isObject() && isCanvas(source.asObject(), surface, width, height) && (width == 0 || height == 0)) {
            throw JSError("InvalidStateError", std::string("Failed to execute '") + name +
                                                   "' on 'CanvasRenderingContext2D': The image argument is a canvas element with a width or height of 0.");
        }
    };
    method<Self>(proto, "createPattern", 2, [this, checkSource](Self& self, const Info& info) {
        const Args& a = info.arguments();
        need(a, 2, "createPattern");
        auto image = canvasImageOf(a[0]);
        checkSource(a[0], "createPattern");
        if (!image) throw JSError("TypeError", "Failed to execute 'createPattern' on 'CanvasRenderingContext2D': The provided value is not an image source.");
        const std::string rep = a[1].isNull() ? "" : a[1].toString();
        NX::RepeatMode mode;
        if (rep.empty() || rep == "repeat") mode = NX::RepeatMode::Repeat;
        else if (rep == "repeat-x") mode = NX::RepeatMode::RepeatX;
        else if (rep == "repeat-y") mode = NX::RepeatMode::RepeatY;
        else if (rep == "no-repeat") mode = NX::RepeatMode::NoRepeat;
        else Zepra::Runtime::VM::throwDomException("SyntaxError", "The provided type ('" + rep + "') is not one of 'repeat', 'no-repeat', 'repeat-x', or 'repeat-y'.");
        if (image->width == 0 || image->height == 0) return Value::null();  // not loaded yet
        auto* pattern = new CanvasPatternObject(self.ctx->createPattern(image, mode));
        pattern->setPrototype(patternPrototype_);
        return Value::object(pattern);
    });
    method<Self>(proto, "drawImage", 3, [this, checkSource](Self& self, const Info& info) {
        const Args& a = info.arguments();
        need(a, 3, "drawImage");
        auto image = canvasImageOf(a[0]);
        if (!image) {
            throw JSError("TypeError", "Failed to execute 'drawImage' on 'CanvasRenderingContext2D': The provided value is not of type "
                                       "'(HTMLCanvasElement or HTMLImageElement or HTMLVideoElement or ImageBitmap or OffscreenCanvas or SVGImageElement)'.");
        }
        if (a.size() == 4 || (a.size() > 5 && a.size() < 9)) {
            throw JSError("TypeError", "Failed to execute 'drawImage' on 'CanvasRenderingContext2D': Valid arities are: [3, 5, 9], but " +
                                       std::to_string(a.size()) + " arguments provided.");
        }
        checkSource(a[0], "drawImage");
        if (image->width == 0 || image->height == 0) return Value::undefined();
        if (a.size() >= 9) {
            self.ctx->drawImage(*image, num(a, 1), num(a, 2), num(a, 3), num(a, 4), num(a, 5), num(a, 6), num(a, 7), num(a, 8));
        } else if (a.size() == 5) {
            self.ctx->drawImage(*image, num(a, 1), num(a, 2), num(a, 3), num(a, 4));
        } else {
            self.ctx->drawImage(*image, num(a, 1), num(a, 2));
        }
        return Value::undefined();
    });

    // --- Pixels ---
    method<Self>(proto, "createImageData", 1, [this](Self& self, const Info& info) {
        const Args& a = info.arguments();
        need(a, 1, "createImageData");
        int w, h;
        if (a[0].isObject()) {
            w = sizeArgument(a[0].asObject()->get("width").toNumber());
            h = sizeArgument(a[0].asObject()->get("height").toNumber());
        } else {
            need(a, 2, "createImageData");
            w = sizeArgument(std::fabs(num(a, 0)));
            h = sizeArgument(std::fabs(num(a, 1)));
        }
        checkImageSize(w, h);
        if (w <= 0 || h <= 0) throw JSError("IndexSizeError", "The source width or height is 0.");
        return Value::object(makeImageData(self.ctx->createImageData(w, h)));
    });
    method<Self>(proto, "getImageData", 4, [this](Self& self, const Info& info) {
        const Args& a = info.arguments();
        need(a, 4, "getImageData");
        const int sw = sizeArgument(num(a, 2)), sh = sizeArgument(num(a, 3));
        checkImageSize(sw, sh);
        if (sw == 0 || sh == 0) throw JSError("IndexSizeError", "The source width or height is 0.");
        // (positions far outside the bitmap read as transparent: keep the sums small)
        const auto position = [&a](size_t i) { return std::clamp(sizeArgument(num(a, i)), -(1 << 29), 1 << 29); };
        return Value::object(makeImageData(self.ctx->getImageData(position(0), position(1), sw, sh)));
    });
    method<Self>(proto, "putImageData", 3, [](Self& self, const Info& info) {
        const Args& a = info.arguments();
        need(a, 3, "putImageData");
        NX::ImageData data;
        if (!readImageData(a[0], data)) throw JSError("TypeError", "Failed to execute 'putImageData' on 'CanvasRenderingContext2D': parameter 1 is not of type 'ImageData'.");
        const auto whole = [&a](size_t i) { return std::clamp(sizeArgument(num(a, i)), -(1 << 29), 1 << 29); };
        if (a.size() >= 7) self.ctx->putImageData(data, whole(1), whole(2), whole(3), whole(4), whole(5), whole(6));
        else self.ctx->putImageData(data, whole(1), whole(2));
        return Value::undefined();
    });
}

// ==================================================================
// A context for one canvas
// ==================================================================

Object* CanvasRegistry::createContext2D(CanvasSurface& surface, Object* canvas, int width, int height, const Value& options) {
    auto* obj = new Context2DObject();
    obj->setPrototype(dynamic_cast<OffscreenCanvasObject*>(canvas) ? offscreenContext2dPrototype_ : context2dPrototype_);
    surface.context2d = std::make_shared<NX::CanvasRenderingContext2D>(width, height);
    obj->ctx = surface.context2d;
    obj->canvas = Value::object(canvas);
    obj->countBitmap();
    if (options.isObject()) {
        const Value alpha = options.asObject()->get("alpha");
        obj->alpha = alpha.isUndefined() || alpha.toBoolean();
        obj->desynchronized = options.asObject()->get("desynchronized").toBoolean();
        obj->willReadFrequently = options.asObject()->get("willReadFrequently").toBoolean();
        if (!obj->alpha) surface.context2d->setOpaque(true);
    }
    return obj;
}

} // namespace Zepra::WebCore
