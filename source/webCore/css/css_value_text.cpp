// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file css_value_text.cpp
 * @brief Specified values as text and element.style's declaration block
 */

#include "css/css_value_text.hpp"
#include "scripting/page_url.hpp"

#include "css/css_engine.hpp"
#include "css/css_supports.hpp"
#include "css/custom_properties.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <unordered_map>
#include <unordered_set>

namespace Zepra::WebCore {

namespace {

using Strings = std::vector<std::string>;

bool isSpace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }
bool isDigit(char c) { return c >= '0' && c <= '9'; }
bool isIdentChar(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || static_cast<unsigned char>(c) >= 0x80;
}

bool startsWith(const std::string& s, const char* prefix) { return s.compare(0, std::strlen(prefix), prefix) == 0; }

std::string lowerCase(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

std::string trimmed(const std::string& s) {
    size_t from = 0, to = s.size();
    while (from < to && isSpace(s[from])) from++;
    while (to > from && isSpace(s[to - 1])) to--;
    return s.substr(from, to - from);
}

// Up to six significant digits, as browsers print a <number>. Large ones keep
// their whole part: this text is what the style attribute is laid out from,
// and "z-index: 2147483647" or the height of a long list must not be rounded.
std::string numberText(double v) {
    if (v == 0) return "0";   // -0 too
    char buffer[40];
    const double size = std::fabs(v);
    if (!(size >= 1e5 && size < 1e15)) {
        std::snprintf(buffer, sizeof buffer, "%.6g", v);
        return buffer;
    }
    std::snprintf(buffer, sizeof buffer, "%.3f", v);
    std::string text = buffer;
    text.erase(text.find_last_not_of('0') + 1);
    if (!isDigit(text.back())) text.pop_back();
    return text;
}

// ---------------------------------------------------------------------------
// Component values (CSS Syntax 3 §5.4.7)
// ---------------------------------------------------------------------------

struct Node {
    enum class Kind { Ident, Number, String, Url, Hash, Function, Block, Comma, Slash, Delim };
    Kind kind = Kind::Ident;
    std::string text;       // a name, a string's or URL's text, a delimiter, a block's opening bracket
    double number = 0;
    std::string unit;       // of a Number: lower case, "%" for a percentage
    std::string source;     // of a Function: all of it as written
    std::vector<Node> children;

    bool is(const char* keyword) const { return kind == Kind::Ident && lowerCase(text) == keyword; }
    bool isFunction(const char* name) const { return kind == Kind::Function && text == name; }
};
using Nodes = std::vector<Node>;

class ValueParser {
public:
    explicit ValueParser(const std::string& text) : s_(text) {}

    bool parse(Nodes& out) { return list(out, '\0', 0) && i_ == s_.size(); }

    static void appendUtf8(std::string& out, unsigned code) {
        if (code == 0 || code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF)) code = 0xFFFD;
        if (code < 0x80) {
            out += static_cast<char>(code);
        } else if (code < 0x800) {
            out += static_cast<char>(0xC0 | (code >> 6));
            out += static_cast<char>(0x80 | (code & 0x3F));
        } else if (code < 0x10000) {
            out += static_cast<char>(0xE0 | (code >> 12));
            out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (code & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (code >> 18));
            out += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (code & 0x3F));
        }
    }

private:
    const std::string& s_;
    size_t i_ = 0;

    char at(size_t i) const { return i < s_.size() ? s_[i] : '\0'; }

    bool list(Nodes& out, char close, int depth) {
        if (depth > 32) return false;
        for (;;) {
            while (i_ < s_.size() && isSpace(s_[i_])) i_++;
            if (i_ >= s_.size()) return close == '\0';
            const char c = s_[i_];
            if (c == close) { i_++; return true; }
            Node n;
            const char next = at(i_ + 1);
            if (isDigit(c) || (c == '.' && isDigit(next)) ||
                ((c == '+' || c == '-') && (isDigit(next) || (next == '.' && isDigit(at(i_ + 2)))))) {
                number(n);
            } else if (c == '"' || c == '\'') {
                n.kind = Node::Kind::String;
                if (!string(n.text)) return false;
            } else if (c == '#') {
                n.kind = Node::Kind::Hash;
                i_++;
                while (i_ < s_.size() && isIdentChar(s_[i_])) n.text += s_[i_++];
                if (n.text.empty()) return false;
            } else if (c == ',' || c == '/') {
                n.kind = c == ',' ? Node::Kind::Comma : Node::Kind::Slash;
                i_++;
            } else if (c == '(' || c == '[') {
                n.kind = Node::Kind::Block;
                n.text = c;
                i_++;
                if (!list(n.children, c == '(' ? ')' : ']', depth + 1)) return false;
            } else if (c == '\\' || (isIdentChar(c) && !(c == '-' && !isIdentChar(next) && next != '\\'))) {
                if (!identLike(n, depth)) return false;
            } else if (c == '*' || c == '+' || c == '-' || c == '=' || c == '<' || c == '>') {
                n.kind = Node::Kind::Delim;
                n.text = c;
                i_++;
            } else {
                return false;
            }
            out.push_back(std::move(n));
        }
    }

    void number(Node& n) {
        n.kind = Node::Kind::Number;
        const size_t start = i_;
        if (s_[i_] == '+' || s_[i_] == '-') i_++;
        while (isDigit(at(i_))) i_++;
        if (at(i_) == '.' && isDigit(at(i_ + 1))) for (i_++; isDigit(at(i_)); i_++) {}
        if (at(i_) == 'e' || at(i_) == 'E') {
            const size_t digits = at(i_ + 1) == '+' || at(i_ + 1) == '-' ? i_ + 2 : i_ + 1;
            if (isDigit(at(digits))) for (i_ = digits; isDigit(at(i_)); i_++) {}
        }
        n.number = std::strtod(s_.substr(start, i_ - start).c_str(), nullptr);
        if (at(i_) == '%') { n.unit = "%"; i_++; return; }
        while (i_ < s_.size() && isIdentChar(s_[i_])) n.unit += s_[i_++];
        n.unit = lowerCase(n.unit);
    }

    // The text of a string with its escapes resolved
    bool string(std::string& out) {
        const char quote = s_[i_++];
        while (i_ < s_.size() && s_[i_] != quote) {
            if (s_[i_] != '\\') { out += s_[i_++]; continue; }
            if (i_ + 1 >= s_.size()) return false;
            appendCssEscape(s_, i_, out);
        }
        if (i_ >= s_.size()) return false;
        i_++;
        return true;
    }

    bool identLike(Node& n, int depth) {
        const size_t start = i_;
        while (i_ < s_.size() && (isIdentChar(s_[i_]) || s_[i_] == '\\')) {
            if (s_[i_] == '\\') {
                n.text += s_[i_++];
                if (i_ >= s_.size()) return false;
            }
            n.text += s_[i_++];
        }
        if (at(i_) != '(') { n.kind = Node::Kind::Ident; return true; }
        i_++;
        n.text = lowerCase(n.text);
        if (n.text == "url") {
            size_t from = i_;
            while (isSpace(at(from))) from++;
            if (at(from) != '"' && at(from) != '\'') {
                const size_t end = s_.find(')', from);
                if (end == std::string::npos) return false;
                n.kind = Node::Kind::Url;
                n.text = trimmed(s_.substr(from, end - from));
                if (n.text.find('\\') != std::string::npos) return false;   // escapes: kept as written
                i_ = end + 1;
                return true;
            }
        }
        n.kind = Node::Kind::Function;
        if (!list(n.children, ')', depth + 1)) return false;
        n.source = s_.substr(start, i_ - start);
        if (n.text == "url") {
            if (n.children.size() != 1 || n.children[0].kind != Node::Kind::String) return false;
            n.kind = Node::Kind::Url;
            n.text = n.children[0].text;
            n.children.clear();
        }
        return true;
    }
};

std::vector<Nodes> splitAtCommas(const Nodes& nodes) {
    std::vector<Nodes> parts(1);
    for (const Node& n : nodes) {
        if (n.kind == Node::Kind::Comma) parts.emplace_back();
        else parts.back().push_back(n);
    }
    return parts;
}

// ---------------------------------------------------------------------------
// Serialization
// ---------------------------------------------------------------------------

// What the numbers and names of a value are, where the text alone does not say
struct Context {
    const char* zeroUnit = "";      // the unit an unitless 0 takes: "px", "deg", or none
    bool percentIsNumber = false;   // 50% is 0.5 (opacity, scale())
    bool keepCase = false;          // names a page chose
};

std::string nodesText(const Nodes& nodes, const Context& context);
std::string nodeText(const Node& n, const Context& context);

std::string quoted(const std::string& text) {
    std::string out = "\"";
    for (char c : text) {
        if (c == '"' || c == '\\') out += '\\';
        if (c == '\n') out += "\\a ";
        else out += c;
    }
    return out + '"';
}

const std::unordered_set<std::string>& mathFunctions() {
    static const std::unordered_set<std::string> names = {
        "calc", "-webkit-calc", "-moz-calc", "min", "max", "clamp", "round", "mod", "rem", "sin", "cos", "tan",
        "asin", "acos", "atan", "atan2", "pow", "sqrt", "hypot", "log", "exp", "abs", "sign"};
    return names;
}

bool isColorFunction(const std::string& name) {
    static const std::unordered_set<std::string> names = {
        "rgb", "rgba", "hsl", "hsla", "hwb", "lab", "lch", "oklab", "oklch", "color", "color-mix", "light-dark"};
    return names.count(name) > 0;
}

bool isColor(const Node& n) {
    if (n.kind == Node::Kind::Hash) return true;
    if (n.kind == Node::Kind::Function) return isColorFunction(n.text);
    if (n.kind != Node::Kind::Ident) return false;
    const std::string name = lowerCase(n.text);
    return name == "currentcolor" || CSSColor::isValid(name);
}

// A sum of numbers, percentages and dimensions, by unit. Kept in the order
// calc() is written in: the number, the percentage, then the units by name.
using Sum = std::map<std::string, double>;

bool addTerm(Sum& sum, const Node& n) {
    static const std::unordered_map<std::string, std::pair<const char*, double>> canonical = {
        {"in", {"px", 96}}, {"cm", {"px", 96 / 2.54}}, {"mm", {"px", 96 / 25.4}}, {"q", {"px", 96 / 101.6}},
        {"pt", {"px", 96.0 / 72}}, {"pc", {"px", 16}}, {"rad", {"deg", 180 / 3.14159265358979323846}},
        {"grad", {"deg", 0.9}}, {"turn", {"deg", 360}}, {"ms", {"s", 0.001}}};
    auto found = canonical.find(n.unit);
    if (found == canonical.end()) sum[n.unit] += n.number;
    else sum[found->second.first] += n.number * found->second.second;
    return true;
}

bool isPlainNumber(const Sum& sum) { return sum.size() == 1 && sum.begin()->first.empty(); }

bool sumOf(const Nodes& nodes, Sum& out);

bool factorOf(const Node& n, Sum& out) {
    if (n.kind == Node::Kind::Number) return addTerm(out, n);
    if (n.kind == Node::Kind::Block && n.text == "(") return sumOf(n.children, out);
    if (n.isFunction("calc") || n.isFunction("-webkit-calc")) return sumOf(n.children, out);
    if (n.is("pi")) { out[""] = 3.14159265358979323846; return true; }
    if (n.is("e")) { out[""] = 2.71828182845904523536; return true; }
    return false;
}

bool productOf(const Nodes& nodes, size_t& i, Sum& out) {
    if (i >= nodes.size() || !factorOf(nodes[i++], out)) return false;
    while (i < nodes.size()) {
        const bool times = nodes[i].kind == Node::Kind::Delim && nodes[i].text == "*";
        if (!times && nodes[i].kind != Node::Kind::Slash) return true;
        if (++i >= nodes.size()) return false;
        Sum by;
        if (!factorOf(nodes[i++], by)) return false;
        if (!isPlainNumber(by)) {
            if (!times || !isPlainNumber(out)) return false;
            std::swap(out, by);
        }
        const double k = by.begin()->second;
        if (!times && k == 0) return false;
        for (auto& [unit, v] : out) v = times ? v * k : v / k;
    }
    return true;
}

bool sumOf(const Nodes& nodes, Sum& out) {
    size_t i = 0;
    if (!productOf(nodes, i, out)) return false;
    while (i < nodes.size()) {
        if (nodes[i].kind != Node::Kind::Delim || (nodes[i].text != "+" && nodes[i].text != "-")) return false;
        const double sign = nodes[i++].text == "+" ? 1 : -1;
        Sum next;
        if (!productOf(nodes, i, next)) return false;
        for (const auto& [unit, v] : next) out[unit] += sign * v;
    }
    // A number does not add to a length: the value is not one we know
    return out.size() == 1 || !out.count("");
}

std::string sumText(const Sum& sum) {
    std::string out;
    for (const auto& [unit, v] : sum) {
        if (out.empty()) out = numberText(v) + unit;
        else out += (v < 0 ? " - " : " + ") + numberText(std::fabs(v)) + unit;
    }
    return out;
}

std::string mathText(const Node& n) {
    const Context plain;
    std::string name = n.text;
    if (name == "-webkit-calc" || name == "-moz-calc") name = "calc";
    if (name == "calc") {
        Sum sum;
        return "calc(" + (sumOf(n.children, sum) ? sumText(sum) : nodesText(n.children, plain)) + ")";
    }
    std::string args;
    std::vector<Sum> sums;
    bool known = name == "min" || name == "max" || name == "clamp";
    for (const Nodes& part : splitAtCommas(n.children)) {
        Sum sum;
        const bool ok = sumOf(part, sum);
        // (which of two percentages is the smaller depends on their base)
        known = known && ok && sum.size() == 1 && !sum.count("%") && (sums.empty() || sums[0].begin()->first == sum.begin()->first);
        args += (args.empty() ? "" : ", ") + (ok ? sumText(sum) : nodesText(part, plain));
        sums.push_back(std::move(sum));
    }
    // One unit throughout: the result is known
    if (known && (name != "clamp" || sums.size() == 3)) {
        double v = sums[0].begin()->second;
        auto value = [&](size_t k) { return sums[k].begin()->second; };
        if (name == "clamp") v = std::max(value(0), std::min(value(1), value(2)));
        else for (size_t k = 1; k < sums.size(); k++) v = name == "min" ? std::min(v, value(k)) : std::max(v, value(k));
        return "calc(" + numberText(v) + sums[0].begin()->first + ")";
    }
    return name + "(" + args + ")";
}

// Whether a colour function's channels are all numbers, percentages and angles
bool plainChannels(const Nodes& nodes) {
    for (const Node& n : nodes)
        if (n.kind != Node::Kind::Number && n.kind != Node::Kind::Comma && n.kind != Node::Kind::Slash) return false;
    return !nodes.empty();
}

std::string colorFunctionText(const Node& n) {
    const std::string& name = n.text;
    Context context;
    if (name == "rgb" || name == "rgba" || name == "hsl" || name == "hsla" || name == "hwb") {
        CSSColor color;
        if (plainChannels(n.children) && CSSColor::tryParse(n.source, color)) return serializeCssColor(color);
        return name + "(" + nodesText(n.children, context) + ")";
    }
    Nodes parts = n.children;
    if (name == "lab" || name == "lch" || name == "oklab" || name == "oklch" || name == "color") {
        // Percentages are numbers of each channel's range, the hue is in
        // degrees without its unit, and an alpha of 1 is left out
        const bool relative = !parts.empty() && parts[0].is("from");
        const bool ok = name[0] == 'o';
        double ranges[3] = {1, 1, 1};
        if (name == "lab" || name == "lch") { ranges[0] = 100; ranges[1] = ranges[2] = name == "lab" ? 125 : 150; }
        else if (ok) ranges[1] = ranges[2] = 0.4;
        int channel = name == "color" ? -1 : 0;
        bool alpha = false;
        for (Node& part : parts) {
            if (relative) break;
            if (part.kind == Node::Kind::Slash) { alpha = true; continue; }
            if (part.kind == Node::Kind::Number && channel >= 0) {
                const double range = alpha || channel > 2 ? 1 : ranges[channel];
                if (part.unit == "%") part.number = part.number / 100 * range;
                else if (part.unit == "rad") part.number *= 180 / 3.14159265358979323846;
                else if (part.unit == "turn") part.number *= 360;
                else if (part.unit == "grad") part.number *= 0.9;
                part.unit.clear();
            }
            if (!alpha) channel++;
        }
        if (alpha && !relative && parts.size() >= 2 && parts.back().kind == Node::Kind::Number && parts.back().number >= 1)
            parts.resize(parts.size() - 2);
        return name + "(" + nodesText(parts, context) + ")";
    }
    if (name == "color-mix") {
        // Percentages that say nothing new are left out (CSS Color 5 §2.1)
        std::vector<Nodes> args = splitAtCommas(parts);
        if (args.size() == 3) {
            const Node* percent[2] = {nullptr, nullptr};
            for (int k = 0; k < 2; k++)
                for (const Node& part : args[k + 1])
                    if (part.kind == Node::Kind::Number && part.unit == "%") percent[k] = &part;
            const double p1 = percent[0] ? percent[0]->number : percent[1] ? 100 - percent[1]->number : 50;
            const double p2 = percent[1] ? percent[1]->number : 100 - p1;
            std::string out = "color-mix(" + nodesText(args[0], context);
            for (int k = 0; k < 2; k++) {
                Nodes color;
                for (const Node& part : args[k + 1])
                    if (!(part.kind == Node::Kind::Number && part.unit == "%")) color.push_back(part);
                out += ", " + nodesText(color, context);
                const bool whole = p1 + p2 == 100;
                if (k == 0 ? !(whole && p1 == 50) : !whole) out += " " + numberText(k == 0 ? p1 : p2) + "%";
            }
            return out + ")";
        }
    }
    return name + "(" + nodesText(parts, context) + ")";
}

// <position>: one keyword has the other axis' centre added, and the
// horizontal one comes first
std::string positionText(Nodes nodes, bool origin) {
    Context context;
    context.zeroUnit = "px";
    auto vertical = [](const Node& n) { return n.is("top") || n.is("bottom"); };
    auto horizontal = [](const Node& n) { return n.is("left") || n.is("right"); };
    if (nodes.size() == 1) {
        const std::string only = nodesText(nodes, context);
        if (nodes[0].kind == Node::Kind::Ident && !vertical(nodes[0]) && !horizontal(nodes[0]) && !nodes[0].is("center"))
            return only;   // a CSS-wide keyword
        return vertical(nodes[0]) ? "center " + only : only + " center";
    }
    // (a third value of transform-origin is its z)
    if ((nodes.size() == 2 || (origin && nodes.size() == 3)) && (vertical(nodes[0]) || horizontal(nodes[1])) &&
        nodes[0].kind == Node::Kind::Ident && nodes[1].kind == Node::Kind::Ident)
        std::swap(nodes[0], nodes[1]);
    return nodesText(nodes, context);
}

// "0 1px 2px red inset": the colour first, inset last
std::string shadowText(const Nodes& nodes) {
    Context context;
    context.zeroUnit = "px";
    std::string color, lengths, inset;
    for (const Node& n : nodes) {
        if (n.is("inset")) inset = " inset";
        else if (isColor(n)) color = nodeText(n, context) + " ";
        else lengths += (lengths.empty() ? "" : " ") + nodeText(n, context);
    }
    return color + lengths + inset;
}

// One to four sides as the fewest values that give them all
std::string sidesText(Strings v) {
    if (v.size() == 4 && v[3] == v[1]) v.pop_back();
    if (v.size() == 3 && v[2] == v[0]) v.pop_back();
    if (v.size() == 2 && v[1] == v[0]) v.pop_back();
    std::string out;
    for (const std::string& side : v) out += (out.empty() ? "" : " ") + side;
    return out;
}

std::string gradientText(const Node& n) {
    const bool conic = n.text.find("conic") != std::string::npos;
    const bool radial = n.text.find("radial") != std::string::npos;
    Context context;
    context.zeroUnit = conic ? "deg" : "px";
    std::vector<std::string> out;
    const std::vector<Nodes> parts = splitAtCommas(n.children);
    for (size_t k = 0; k < parts.size(); k++) {
        const Nodes& part = parts[k];
        if (part.empty()) continue;
        if (k > 0 || isColor(part[0])) {
            // A colour stop; one with two positions is two stops
            if (part.size() == 3 && isColor(part[0])) {
                const std::string color = nodeText(part[0], context) + " ";
                out.push_back(color + nodeText(part[1], context));
                out.push_back(color + nodeText(part[2], context));
            } else {
                out.push_back(nodesText(part, context));
            }
            continue;
        }
        if (part[0].is("to")) {
            if (part.size() == 2 && part[1].is("bottom")) continue;   // the initial direction
            Nodes line = part;
            if (line.size() == 3 && (line[1].is("top") || line[1].is("bottom"))) std::swap(line[1], line[2]);
            out.push_back(nodesText(line, context));
        } else if (!conic && !radial && part.size() == 1 && part[0].kind == Node::Kind::Number) {
            context.zeroUnit = "deg";
            if (part[0].unit != "deg" || part[0].number != 180) out.push_back(nodesText(part, context));
            context.zeroUnit = "px";
        } else {
            // Shape and size, then "at" a position: what is initial is left out
            Nodes head;
            std::string position;
            for (size_t i = 0; i < part.size(); i++) {
                if (part[i].is("at")) {
                    position = positionText(Nodes(part.begin() + static_cast<long>(i) + 1, part.end()), false);
                    break;
                }
                if (radial && (part[i].is("farthest-corner") || part[i].is("ellipse"))) continue;
                head.push_back(part[i]);
            }
            std::string text = nodesText(head, context);
            if (!position.empty() && position != "center center" && position != "50% 50%")
                text += (text.empty() ? "at " : " at ") + position;
            if (!text.empty()) out.push_back(text);
        }
    }
    std::string text;
    for (const std::string& part : out) text += (text.empty() ? "" : ", ") + part;
    return n.text + "(" + text + ")";
}

std::string functionText(const Node& n, const Context& outer) {
    const std::string& name = n.text;
    if (mathFunctions().count(name)) return mathText(n);
    if (isColorFunction(name)) return colorFunctionText(n);
    if (name.size() > 9 && name.compare(name.size() - 9, 9, "-gradient") == 0) return gradientText(n);
    if (name == "drop-shadow") return name + "(" + shadowText(n.children) + ")";

    // The transform functions, by their name in lower case
    static const std::unordered_map<std::string, std::pair<const char*, const char*>> transforms = {
        {"translate", {"translate", "px"}}, {"translatex", {"translateX", "px"}}, {"translatey", {"translateY", "px"}},
        {"translatez", {"translateZ", "px"}}, {"translate3d", {"translate3d", "px"}},
        {"perspective", {"perspective", "px"}}, {"rotate", {"rotate", "deg"}}, {"rotatex", {"rotateX", "deg"}},
        {"rotatey", {"rotateY", "deg"}}, {"rotatez", {"rotateZ", "deg"}}, {"skew", {"skew", "deg"}},
        {"skewx", {"skewX", "deg"}}, {"skewy", {"skewY", "deg"}}, {"scale", {"scale", ""}}, {"scalex", {"scaleX", ""}},
        {"scaley", {"scaleY", ""}}, {"scalez", {"scaleZ", ""}}, {"scale3d", {"scale3d", ""}},
        {"rotate3d", {"rotate3d", ""}}, {"matrix", {"matrix", ""}}, {"matrix3d", {"matrix3d", ""}}};
    Context context = outer;
    context.percentIsNumber = false;
    if (auto found = transforms.find(name); found != transforms.end()) {
        context.zeroUnit = found->second.second;
        context.percentIsNumber = name.compare(0, 5, "scale") == 0;
        Nodes args = n.children;
        if (name == "rotate3d" && !args.empty() && args.back().kind == Node::Kind::Number && args.back().unit.empty())
            args.back().unit = "deg";
        return std::string(found->second.first) + "(" + nodesText(args, context) + ")";
    }
    if (name == "hue-rotate") context.zeroUnit = "deg";
    else if (name == "blur" || name == "minmax" || name == "fit-content" || name == "repeat" || name == "polygon" ||
             name == "rect" || name == "xywh") context.zeroUnit = "px";
    else if (name == "circle" || name == "ellipse") {
        context.zeroUnit = "px";
        for (size_t i = 0; i < n.children.size(); i++) {
            if (!n.children[i].is("at")) continue;
            const std::string size = nodesText(Nodes(n.children.begin(), n.children.begin() + static_cast<long>(i)), context);
            return name + "(" + size + (size.empty() ? "at " : " at ") +
                   positionText(Nodes(n.children.begin() + static_cast<long>(i) + 1, n.children.end()), false) + ")";
        }
    } else if (name == "inset") {
        context.zeroUnit = "px";
        Strings sides;
        size_t i = 0;
        for (; i < n.children.size() && !n.children[i].is("round"); i++) sides.push_back(nodeText(n.children[i], context));
        const std::string round = nodesText(Nodes(n.children.begin() + static_cast<long>(i), n.children.end()), context);
        return "inset(" + sidesText(sides) + (round.empty() ? "" : " ") + round + ")";
    } else if (name == "steps") {
        // end is what steps() without a position means
        Nodes args = n.children;
        if (args.size() == 3 && (args[2].is("end") || args[2].is("jump-end"))) args.resize(1);
        return "steps(" + nodesText(args, Context()) + ")";
    } else if (name != "cubic-bezier" && name != "linear" && name != "brightness" && name != "contrast" &&
               name != "grayscale" && name != "invert" && name != "opacity" && name != "saturate" && name != "sepia") {
        context.zeroUnit = "";
        context.keepCase = true;   // counter(), attr(), image-set(), and what is not known
    } else {
        context.zeroUnit = "";
    }
    return name + "(" + nodesText(n.children, context) + ")";
}

std::string nodeText(const Node& n, const Context& context) {
    switch (n.kind) {
        case Node::Kind::Ident:
            // (a name that starts with "--" is the author's own)
            return context.keepCase || startsWith(n.text, "--") || n.text.find('\\') != std::string::npos ? n.text
                                                                                                         : lowerCase(n.text);
        case Node::Kind::Number:
            if (n.unit == "%" && context.percentIsNumber) return numberText(n.number / 100);
            if (n.unit.empty() && n.number == 0) return std::string("0") + context.zeroUnit;
            return numberText(n.number) + n.unit;
        case Node::Kind::String: return quoted(n.text);
        case Node::Kind::Url: return "url(" + quoted(n.text) + ")";
        case Node::Kind::Hash: {
            CSSColor color;
            return CSSColor::tryParse("#" + n.text, color) ? serializeCssColor(color) : "#" + n.text;
        }
        case Node::Kind::Function: return functionText(n, context);
        case Node::Kind::Block: return n.text + nodesText(n.children, context) + (n.text == "(" ? ")" : "]");
        case Node::Kind::Comma: return ",";
        case Node::Kind::Slash: return "/";
        case Node::Kind::Delim: return n.text;
    }
    return "";
}

std::string nodesText(const Nodes& nodes, const Context& context) {
    std::string out;
    for (const Node& n : nodes) {
        if (!out.empty() && n.kind != Node::Kind::Comma) out += ' ';
        out += nodeText(n, context);
    }
    return out;
}

// ---------------------------------------------------------------------------
// Properties
// ---------------------------------------------------------------------------

bool endsWith(const std::string& s, const char* suffix) {
    const size_t n = std::strlen(suffix);
    return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

Context contextOf(const std::string& property) {
    static const std::unordered_set<std::string> lengths = {
        "width", "height", "top", "right", "bottom", "left", "gap", "flex-basis", "letter-spacing", "word-spacing",
        "text-indent", "outline-width", "outline-offset", "perspective", "translate", "border-spacing", "font-size",
        "vertical-align", "offset-distance", "text-underline-offset", "text-decoration-thickness", "column-width",
        "clip-path", "clip", "grid-template-columns", "grid-template-rows", "grid-auto-columns", "grid-auto-rows",
        "column-rule-width", "shape-margin", "-webkit-text-stroke-width", "cx", "cy", "r", "x", "y", "rx", "ry"};
    static const std::unordered_set<std::string> names = {
        "animation-name", "view-transition-name", "container-name", "container", "will-change", "content",
        "list-style-type", "quotes", "anchor-name", "position-anchor", "offset-path", "d"};
    Context context;
    if (lengths.count(property) || startsWith(property, "margin") || startsWith(property, "padding") ||
        startsWith(property, "inset") || startsWith(property, "scroll-margin") || startsWith(property, "scroll-padding") ||
        startsWith(property, "min-") || startsWith(property, "max-") || endsWith(property, "-size") ||
        endsWith(property, "-gap") || endsWith(property, "-position") || endsWith(property, "-origin") ||
        (startsWith(property, "border") && !startsWith(property, "border-image") && (endsWith(property, "-width") || endsWith(property, "radius"))))
        context.zeroUnit = "px";
    context.percentIsNumber = property == "scale" || endsWith(property, "opacity");
    context.keepCase = names.count(property) || startsWith(property, "grid-") || property == "grid" ||
                       startsWith(property, "counter-");
    return context;
}

std::string fontFamilyText(const std::vector<Nodes>& families) {
    static const std::unordered_set<std::string> generic = {
        "serif", "sans-serif", "monospace", "cursive", "fantasy", "system-ui", "ui-serif", "ui-sans-serif",
        "ui-monospace", "ui-rounded", "math", "emoji", "fangsong", "inherit", "initial", "unset", "default"};
    std::string out;
    for (const Nodes& family : families) {
        std::string name;
        for (const Node& n : family) name += (name.empty() ? "" : " ") + nodeText(n, Context{"", false, true});
        if (family.size() == 1 && family[0].kind == Node::Kind::String) {
            // A name that could be written without quotes is
            const std::string& text = family[0].text;
            bool plain = !text.empty() && !isDigit(text[0]) && !generic.count(lowerCase(text)) &&
                         !(text[0] == '-' && (text.size() < 2 || isDigit(text[1])));
            for (char c : text) plain = plain && isIdentChar(c);
            if (plain) name = text;
        } else if (family.size() > 1) {
            name = quoted(name);
        }
        out += (out.empty() ? "" : ", ") + name;
    }
    return out;
}

std::string repeatStyleText(const Nodes& nodes) {
    std::string text = nodesText(nodes, Context());
    if (text == "repeat no-repeat") return "repeat-x";
    if (text == "no-repeat repeat") return "repeat-y";
    if (nodes.size() == 2 && nodeText(nodes[0], Context()) == nodeText(nodes[1], Context()))
        return nodeText(nodes[0], Context());
    return text;
}

bool isWideKeyword(const std::string& value) {
    const std::string v = lowerCase(value);
    return v == "inherit" || v == "initial" || v == "unset" || v == "revert" || v == "revert-layer";
}

template <class PartText>
std::string eachLayer(const Nodes& nodes, PartText partText) {
    std::string out;
    for (const Nodes& part : splitAtCommas(nodes)) out += (out.empty() ? "" : ", ") + partText(part);
    return out;
}

std::string longhandText(const std::string& property, const Nodes& nodes) {
    const Context context = contextOf(property);
    if (nodes.size() == 1 && nodes[0].kind == Node::Kind::Ident && isWideKeyword(nodes[0].text)) return lowerCase(nodes[0].text);
    if (property == "font-family") return fontFamilyText(splitAtCommas(nodes));
    if (property == "background-position" || property == "mask-position" || property == "object-position" ||
        property == "transform-origin" || property == "perspective-origin")
        return eachLayer(nodes, [&](const Nodes& part) { return positionText(part, endsWith(property, "-origin")); });
    if (property == "background-size" || property == "mask-size")
        return eachLayer(nodes, [&](const Nodes& part) {
            const std::string text = nodesText(part, context);
            return part.size() == 1 && part[0].kind != Node::Kind::Ident ? text + " auto" : text;
        });
    if (property == "background-repeat" || property == "mask-repeat") return eachLayer(nodes, repeatStyleText);
    if (property == "box-shadow" || property == "text-shadow") return eachLayer(nodes, shadowText);
    if (property == "aspect-ratio" && !nodes.empty() && nodes.back().kind == Node::Kind::Number) {
        for (const Node& n : nodes) if (n.kind == Node::Kind::Slash) return nodesText(nodes, context);
        return nodesText(nodes, context) + " / 1";
    }
    if (property == "stroke-dasharray") {
        std::string out;
        for (const Node& n : nodes)
            if (n.kind != Node::Kind::Comma) out += (out.empty() ? "" : ", ") + nodeText(n, context);
        return out;
    }
    // A second value that says what one does
    if (nodes.size() == 2 && nodes[1].kind != Node::Kind::Comma) {
        const std::string first = nodeText(nodes[0], context), second = nodeText(nodes[1], context);
        const bool corner = startsWith(property, "border-") && endsWith(property, "-radius");
        if (first == second && (corner || property == "scale" || property == "border-spacing")) return first;
        if (property == "translate" && second == "0px") return first;
        if (property == "display") {
            if (first == "inline" && (second == "flex" || second == "grid" || second == "table")) return "inline-" + second;
            if (first == "block" && second != "flow") return second;
        }
    }
    return nodesText(nodes, context);
}

// ---------------------------------------------------------------------------
// Shorthands
// ---------------------------------------------------------------------------

const std::unordered_map<std::string, Strings>& shorthands() {
    static const std::unordered_map<std::string, Strings> table = [] {
        std::unordered_map<std::string, Strings> t;
        const char* sides[] = {"top", "right", "bottom", "left"};
        auto four = [&](const std::string& name, const std::string& before, const std::string& after) {
            for (const char* side : sides) t[name].push_back(before + side + after);
        };
        four("margin", "margin-", "");
        four("padding", "padding-", "");
        four("inset", "", "");
        four("border-width", "border-", "-width");
        four("border-style", "border-", "-style");
        four("border-color", "border-", "-color");
        t["border-radius"] = {"border-top-left-radius", "border-top-right-radius", "border-bottom-right-radius",
                              "border-bottom-left-radius"};
        for (const char* part : {"border-width", "border-style", "border-color"})
            for (const std::string& longhand : Strings(t[part])) t["border"].push_back(longhand);
        for (const char* side : sides)
            for (const char* part : {"-width", "-style", "-color"})
                t[std::string("border-") + side].push_back(std::string("border-") + side + part);
        for (const char* name : {"margin-inline", "margin-block", "padding-inline", "padding-block", "inset-inline",
                                 "inset-block"})
            t[name] = {std::string(name) + "-start", std::string(name) + "-end"};
        t["overflow"] = {"overflow-x", "overflow-y"};
        t["gap"] = {"row-gap", "column-gap"};
        t["place-items"] = {"align-items", "justify-items"};
        t["place-content"] = {"align-content", "justify-content"};
        t["place-self"] = {"align-self", "justify-self"};
        t["flex"] = {"flex-grow", "flex-shrink", "flex-basis"};
        t["flex-flow"] = {"flex-direction", "flex-wrap"};
        t["grid-column"] = {"grid-column-start", "grid-column-end"};
        t["grid-row"] = {"grid-row-start", "grid-row-end"};
        t["grid-area"] = {"grid-row-start", "grid-column-start", "grid-row-end", "grid-column-end"};
        t["outline"] = {"outline-width", "outline-style", "outline-color"};
        t["list-style"] = {"list-style-position", "list-style-image", "list-style-type"};
        t["text-decoration"] = {"text-decoration-line", "text-decoration-thickness", "text-decoration-style",
                                "text-decoration-color"};
        t["transition"] = {"transition-property", "transition-duration", "transition-timing-function", "transition-delay"};
        t["animation"] = {"animation-duration", "animation-timing-function", "animation-delay",
                          "animation-iteration-count", "animation-direction", "animation-fill-mode",
                          "animation-play-state", "animation-name"};
        t["background"] = {"background-image", "background-position", "background-size", "background-repeat",
                           "background-attachment", "background-origin", "background-clip", "background-color"};
        t["font"] = {"font-style", "font-variant", "font-weight", "font-size", "line-height", "font-family"};
        return t;
    }();
    return table;
}

bool oneOf(const std::string& word, std::initializer_list<const char*> words) {
    for (const char* w : words) if (word == w) return true;
    return false;
}

bool isLengthNode(const Node& n) {
    return n.kind == Node::Kind::Number || (n.kind == Node::Kind::Function && mathFunctions().count(n.text));
}
bool isTime(const Node& n) {
    if (n.kind == Node::Kind::Number) return n.unit == "s" || n.unit == "ms";
    if (!isLengthNode(n)) return false;
    Sum sum;
    return sumOf(n.children, sum) && sum.size() == 1 && sum.begin()->first == "s";
}
bool isTimingFunction(const Node& n) {
    if (n.kind == Node::Kind::Function) return n.text == "cubic-bezier" || n.text == "steps" || n.text == "linear";
    return n.kind == Node::Kind::Ident &&
           oneOf(lowerCase(n.text), {"ease", "linear", "ease-in", "ease-out", "ease-in-out", "step-start", "step-end"});
}
bool isLineStyle(const Node& n) {
    return n.kind == Node::Kind::Ident && oneOf(lowerCase(n.text), {"none", "hidden", "solid", "dashed", "dotted", "double",
                                                                    "groove", "ridge", "inset", "outset", "auto"});
}
bool isLineWidth(const Node& n) { return isLengthNode(n) || n.is("thin") || n.is("medium") || n.is("thick"); }

// width, style and colour in any order, each at most once
bool lineParts(const Nodes& nodes, Strings& out) {
    Context px;
    px.zeroUnit = "px";
    out = {"medium", "none", "currentcolor"};
    bool seen[3] = {false, false, false};
    if (nodes.empty() || nodes.size() > 3) return false;
    for (const Node& n : nodes) {
        const int part = isLineWidth(n) ? 0 : isLineStyle(n) ? 1 : isColor(n) ? 2 : -1;
        if (part < 0 || seen[part]) return false;
        seen[part] = true;
        out[static_cast<size_t>(part)] = nodeText(n, px);
    }
    return true;
}

bool transitionParts(const Nodes& nodes, Strings& out) {
    out.assign(4, "");
    for (const Nodes& layer : splitAtCommas(nodes)) {
        Strings v = {"all", "0s", "ease", "0s"};
        int times = 0;
        bool timing = false, name = false;
        for (const Node& n : layer) {
            if (isTime(n)) {
                if (times == 2) return false;
                v[times++ ? 3 : 1] = nodeText(n, Context());
            } else if (isTimingFunction(n) && !timing) {
                timing = true;
                v[2] = nodeText(n, Context());
            } else if (n.kind == Node::Kind::Ident && !name && !n.is("allow-discrete") && !n.is("normal")) {
                name = true;
                v[0] = nodeText(n, Context{"", false, startsWith(n.text, "--")});
            } else {
                return false;
            }
        }
        if (layer.empty()) return false;
        for (size_t k = 0; k < 4; k++) out[k] += (out[k].empty() ? "" : ", ") + v[k];
    }
    return true;
}

bool animationParts(const Nodes& nodes, Strings& out) {
    out.assign(8, "");
    for (const Nodes& layer : splitAtCommas(nodes)) {
        Strings v = {"0s", "ease", "0s", "1", "normal", "none", "running", "none"};
        int times = 0;
        bool seen[8] = {};
        for (const Node& n : layer) {
            const std::string word = n.kind == Node::Kind::Ident ? lowerCase(n.text) : "";
            size_t part = 7;
            if (isTime(n)) {
                if (times == 2) return false;
                part = times++ ? 2 : 0;
            } else if (isTimingFunction(n) && !seen[1]) part = 1;
            else if ((word == "infinite" || (n.kind == Node::Kind::Number && n.unit.empty())) && !seen[3]) part = 3;
            else if (oneOf(word, {"normal", "reverse", "alternate", "alternate-reverse"}) && !seen[4]) part = 4;
            else if (oneOf(word, {"none", "forwards", "backwards", "both"}) && !seen[5]) part = 5;
            else if (oneOf(word, {"running", "paused"}) && !seen[6]) part = 6;
            else if (n.kind != Node::Kind::Ident && n.kind != Node::Kind::String) return false;
            if (seen[part]) return false;
            seen[part] = true;
            v[part] = nodeText(n, Context{"", false, part == 7});
        }
        if (layer.empty()) return false;
        for (size_t k = 0; k < 8; k++) out[k] += (out[k].empty() ? "" : ", ") + v[k];
    }
    return true;
}

bool backgroundParts(const Nodes& nodes, Strings& out) {
    out.assign(8, "");
    const std::vector<Nodes> layers = splitAtCommas(nodes);
    for (size_t at = 0; at < layers.size(); at++) {
        Strings v = {"none", "0% 0%", "auto", "repeat", "scroll", "padding-box", "border-box"};
        Nodes position, size, repeat;
        std::string color;
        bool afterSlash = false, image = false, attachment = false;
        int boxes = 0;
        for (const Node& n : layers[at]) {
            const std::string word = n.kind == Node::Kind::Ident ? lowerCase(n.text) : "";
            const bool isImage = n.kind == Node::Kind::Url || (n.kind == Node::Kind::Function && !isColorFunction(n.text) &&
                                                                !mathFunctions().count(n.text));
            if (n.kind == Node::Kind::Slash) {
                if (position.empty() || afterSlash) return false;
                afterSlash = true;
            } else if (isImage || word == "none") {
                if (image) return false;
                image = true;
                v[0] = nodeText(n, Context());
            } else if (afterSlash && size.size() < 2 && (isLengthNode(n) || oneOf(word, {"auto", "cover", "contain"}))) {
                size.push_back(n);
            } else if (!afterSlash && (isLengthNode(n) || oneOf(word, {"left", "right", "top", "bottom", "center"}))) {
                position.push_back(n);
            } else if (oneOf(word, {"repeat", "no-repeat", "repeat-x", "repeat-y", "space", "round"})) {
                repeat.push_back(n);
            } else if (oneOf(word, {"scroll", "fixed", "local"})) {
                if (attachment) return false;
                attachment = true;
                v[4] = word;
            } else if (oneOf(word, {"border-box", "padding-box", "content-box", "text"})) {
                if (boxes == 0) v[5] = word;
                if (boxes == 2) return false;
                v[6] = word;
                boxes++;
            } else if (isColor(n) && color.empty() && at + 1 == layers.size()) {
                color = nodeText(n, Context());
            } else {
                return false;
            }
        }
        if (layers[at].empty() || (afterSlash && size.empty()) || repeat.size() > 2 || position.size() > 4) return false;
        if (v[5] == "text") v[5] = "padding-box";
        if (!position.empty()) v[1] = longhandText("background-position", position);
        if (!size.empty()) v[2] = longhandText("background-size", size);
        if (!repeat.empty()) v[3] = repeatStyleText(repeat);
        for (size_t k = 0; k < 7; k++) out[k] += (k < out.size() && at > 0 ? ", " : "") + v[k];
        if (at + 1 == layers.size()) out[7] = color.empty() ? "transparent" : color;
    }
    return true;
}

bool fontParts(const Nodes& nodes, Strings& out) {
    out = {"normal", "normal", "normal", "", "normal", ""};
    Context px;
    px.zeroUnit = "px";
    size_t i = 0;
    for (; i < nodes.size(); i++) {
        const Node& n = nodes[i];
        const std::string word = n.kind == Node::Kind::Ident ? lowerCase(n.text) : "";
        if (word == "normal") continue;
        if (word == "italic" || word == "oblique") out[0] = word;
        else if (word == "small-caps") out[1] = word;
        else if (oneOf(word, {"bold", "bolder", "lighter"}) || (n.kind == Node::Kind::Number && n.unit.empty() && n.number >= 1))
            out[2] = nodeText(n, px);
        else break;
    }
    static const std::unordered_set<std::string> sizes = {"xx-small", "x-small", "small", "medium", "large", "x-large",
                                                          "xx-large", "xxx-large", "smaller", "larger"};
    if (i >= nodes.size() || !(isLengthNode(nodes[i]) || sizes.count(lowerCase(nodes[i].text)))) return false;
    out[3] = nodeText(nodes[i++], px);
    if (i < nodes.size() && nodes[i].kind == Node::Kind::Slash) {
        if (++i >= nodes.size()) return false;
        out[4] = nodeText(nodes[i++], Context());
    }
    if (i >= nodes.size()) return false;
    out[5] = fontFamilyText(splitAtCommas(Nodes(nodes.begin() + static_cast<long>(i), nodes.end())));
    return true;
}

// The longhand values of a shorthand's value; false when it is not one this
// takes apart (it is then kept whole)
bool expandShorthand(const std::string& name, const Nodes& nodes, Strings& out) {
    const size_t count = cssLonghandsOf(name).size();
    if (nodes.empty()) return false;
    if (nodes.size() == 1 && nodes[0].kind == Node::Kind::Ident && isWideKeyword(nodes[0].text)) {
        out.assign(count, lowerCase(nodes[0].text));
        return true;
    }
    if (name == "transition") return transitionParts(nodes, out);
    if (name == "animation") return animationParts(nodes, out);
    if (name == "background") return backgroundParts(nodes, out);
    if (name == "font") return fontParts(nodes, out);
    if (name == "outline") return lineParts(nodes, out);
    if (name == "border" || (startsWith(name, "border-") && count == 3)) {
        Strings line;
        if (!lineParts(nodes, line)) return false;
        out.clear();
        for (const std::string& part : line) out.insert(out.end(), count / 3, part);
        return true;
    }
    if (name == "border-radius") {
        Context px;
        px.zeroUnit = "px";
        Strings radii[2];
        int axis = 0;
        for (const Node& n : nodes) {
            if (n.kind == Node::Kind::Slash) { if (axis++) return false; continue; }
            if (!isLengthNode(n) || radii[axis].size() == 4) return false;
            radii[axis].push_back(nodeText(n, px));
        }
        for (Strings& r : radii) {
            if (r.empty()) { if (&r == &radii[0] || axis) return false; r = radii[0]; continue; }
            if (r.size() == 1) r.push_back(r[0]);
            if (r.size() == 2) r.push_back(r[0]);
            if (r.size() == 3) r.push_back(r[1]);
        }
        out.clear();
        for (size_t k = 0; k < 4; k++) out.push_back(radii[0][k] == radii[1][k] ? radii[0][k] : radii[0][k] + " " + radii[1][k]);
        return true;
    }
    if (startsWith(name, "grid-")) {
        std::vector<Nodes> lines(1);
        for (const Node& n : nodes) {
            if (n.kind == Node::Kind::Slash) lines.emplace_back();
            else lines.back().push_back(n);
        }
        if (lines.size() > count) return false;
        out.clear();
        for (const Nodes& line : lines) {
            if (line.empty()) return false;
            out.push_back(nodesText(line, Context{"", false, !line[0].is("auto") && !line[0].is("span")}));
        }
        // What is left out is the opposite line when that is a name, else auto
        while (out.size() < count) {
            const size_t from = count == 2 || out.size() == 1 ? 0 : out.size() - 2;
            const Nodes& line = lines[std::min(from, lines.size() - 1)];
            const bool named = line.size() == 1 && line[0].kind == Node::Kind::Ident && !line[0].is("auto");
            out.push_back(named ? out[from] : "auto");
        }
        return true;
    }
    if (name == "flex") {
        out = {"1", "1", "0%"};
        if (nodes.size() == 1 && nodes[0].is("none")) { out = {"0", "0", "auto"}; return true; }
        if (nodes.size() > 3) return false;
        int numbers = 0;
        bool basis = false;
        Context px;
        px.zeroUnit = "px";
        for (const Node& n : nodes) {
            const bool number = n.kind == Node::Kind::Number && n.unit.empty();
            if (number && numbers < 2) {
                if (n.number < 0) return false;
                out[static_cast<size_t>(numbers++)] = nodeText(n, Context());
            } else if (!basis && (isLengthNode(n) ? !number || n.number == 0 : n.kind == Node::Kind::Ident)) {
                basis = true;
                out[2] = nodeText(n, px);
            } else {
                return false;
            }
        }
        return true;
    }
    if (name == "flex-flow") {
        out = {"row", "nowrap"};
        for (const Node& n : nodes) {
            const std::string word = n.kind == Node::Kind::Ident ? lowerCase(n.text) : "";
            if (oneOf(word, {"row", "row-reverse", "column", "column-reverse"})) out[0] = word;
            else if (oneOf(word, {"nowrap", "wrap", "wrap-reverse"})) out[1] = word;
            else return false;
        }
        return nodes.size() <= 2;
    }
    if (name == "list-style") {
        out = {"outside", "none", "disc"};
        int nones = 0;
        bool image = false, type = false;
        for (const Node& n : nodes) {
            if (n.is("inside") || n.is("outside")) out[0] = lowerCase(n.text);
            else if (n.is("none")) nones++;
            else if (n.kind == Node::Kind::Url || (n.kind == Node::Kind::Function && endsWith(n.text, "-gradient"))) {
                if (image) return false;
                image = true;
                out[1] = nodeText(n, Context());
            } else if (!type && (n.kind == Node::Kind::Ident || n.kind == Node::Kind::String)) {
                type = true;
                out[2] = nodeText(n, Context{"", false, true});
            } else return false;
        }
        if (nones && !type) out[2] = "none";
        return nones + image + type <= 2;
    }
    if (name == "text-decoration") {
        out = {"", "auto", "solid", "currentcolor"};
        Context px;
        px.zeroUnit = "px";
        for (const Node& n : nodes) {
            const std::string word = n.kind == Node::Kind::Ident ? lowerCase(n.text) : "";
            if (oneOf(word, {"none", "underline", "overline", "line-through", "blink"})) out[0] += (out[0].empty() ? "" : " ") + word;
            else if (oneOf(word, {"solid", "double", "dotted", "dashed", "wavy"})) out[2] = word;
            else if (isLengthNode(n) || word == "auto" || word == "from-font") out[1] = nodeText(n, px);
            else if (isColor(n)) out[3] = nodeText(n, px);
            else return false;
        }
        if (out[0].empty()) out[0] = "none";
        return true;
    }
    // The ones that are one to four, or one or two, values of one kind
    out.clear();
    if (nodes.size() > count) return false;
    const std::string& first = cssLonghandsOf(name)[0];
    for (const Node& n : nodes) {
        if (n.kind == Node::Kind::Comma || n.kind == Node::Kind::Slash || n.kind == Node::Kind::Delim) return false;
        out.push_back(nodeText(n, contextOf(first)));
        if (!cssValueValid(first, out.back())) return false;
    }
    if (startsWith(name, "place-") && nodes.size() == 2 &&
        oneOf(out[0], {"first", "last", "safe", "unsafe"})) return false;   // one value of two words
    if (out.size() == 1) out.push_back(out[0]);
    if (count == 4) {
        if (out.size() == 2) out.push_back(out[0]);
        if (out.size() == 3) out.push_back(out[1]);
    }
    return true;
}

Strings splitList(const std::string& value) {
    Strings out(1);
    int depth = 0;
    char quote = 0;
    for (size_t i = 0; i < value.size(); i++) {
        const char c = value[i];
        if (quote) { if (c == '\\' && i + 1 < value.size()) out.back() += value[i++]; else if (c == quote) quote = 0; }
        else if (c == '"' || c == '\'') quote = c;
        else if (c == '(') depth++;
        else if (c == ')') depth--;
        else if (c == ',' && depth == 0) {
            out.emplace_back();
            while (i + 1 < value.size() && value[i + 1] == ' ') i++;
            continue;
        }
        out.back() += value[i];
    }
    return out;
}

// The parts that are not initial, in order; `none` when all are
std::string withoutInitial(const Strings& v, std::initializer_list<const char*> initial, const char* none) {
    std::string out;
    size_t k = 0;
    for (const char* value : initial) {
        if (v[k] != value) out += (out.empty() ? "" : " ") + v[k];
        k++;
    }
    return out.empty() ? none : out;
}

} // namespace

std::string serializeCssColor(const CSSColor& c) {
    char buffer[64];
    if (c.a == 255) {
        std::snprintf(buffer, sizeof buffer, "rgb(%d, %d, %d)", c.r, c.g, c.b);
        return buffer;
    }
    char alpha[16];
    std::snprintf(alpha, sizeof alpha, "%.2f", c.a / 255.0);
    if (std::lround(std::atof(alpha) * 255) != c.a) std::snprintf(alpha, sizeof alpha, "%.3f", c.a / 255.0);
    std::snprintf(buffer, sizeof buffer, "rgba(%d, %d, %d, %s)", c.r, c.g, c.b, numberText(std::atof(alpha)).c_str());
    return buffer;
}

std::string serializeCssValue(const std::string& property, const std::string& value) {
    const std::string text = trimmed(value);
    if (isCustomPropertyName(property) || containsVarFunction(text) || containsEnvFunction(text)) return text;
    Nodes nodes;
    if (!ValueParser(text).parse(nodes) || nodes.empty()) return text;
    if (!cssLonghandsOf(property).empty()) {
        Strings parts;
        if (expandShorthand(property, nodes, parts)) {
            const std::string whole = cssShorthandValue(property, parts);
            if (!whole.empty()) return whole;
        }
    }
    return longhandText(property, nodes);
}

std::string cssComputedMath(const std::string& property, const std::string& value) {
    const bool math = value.find('(') != std::string::npos &&
                      (value.find("calc(") != std::string::npos || value.find("min(") != std::string::npos ||
                       value.find("max(") != std::string::npos || value.find("clamp(") != std::string::npos);
    if (!math && !(property == "scale" && value.find('%') != std::string::npos)) return value;
    std::string text = serializeCssValue(property, value);
    // What is left of a sum with nothing to resolve is calc(<one value>)
    for (size_t at = 0; (at = text.find("calc(", at)) != std::string::npos;) {
        const size_t end = text.find_first_of("() ,", at + 5);
        if (end == std::string::npos || text[end] != ')') { at += 5; continue; }
        text = text.substr(0, at) + text.substr(at + 5, end - at - 5) + text.substr(end + 1);
    }
    // A percentage that came out of calc() is a number too
    if (property == "scale" && text.find('%') != std::string::npos) text = serializeCssValue(property, text);
    return text;
}

const std::vector<std::string>& cssLonghandsOf(const std::string& shorthand) {
    static const Strings none;
    auto found = shorthands().find(shorthand);
    return found == shorthands().end() ? none : found->second;
}

std::string cssShorthandValue(const std::string& name, const std::vector<std::string>& v) {
    if (v.empty() || v.size() != cssLonghandsOf(name).size()) return "";
    // A CSS-wide keyword is the value of all or of none
    size_t wide = 0;
    for (const std::string& part : v) {
        if (part.empty()) return "";
        if (isWideKeyword(part)) wide++;
    }
    if (wide) return std::count(v.begin(), v.end(), v[0]) == static_cast<long>(v.size()) ? v[0] : "";

    if (name == "border") {
        for (size_t part = 0; part < 3; part++)
            for (size_t side = 1; side < 4; side++)
                if (v[part * 4 + side] != v[part * 4]) return "";
        return withoutInitial({v[0], v[4], v[8]}, {"medium", "none", "currentcolor"}, "none");
    }
    if (name == "outline" || (startsWith(name, "border-") && v.size() == 3))
        return withoutInitial(v, {"medium", "none", "currentcolor"}, "none");
    if (name == "border-radius") {
        Strings radii[2];
        for (const std::string& corner : v) {
            // "4px 8px": the space between the two is outside brackets
            size_t gap = std::string::npos;
            int depth = 0;
            for (size_t i = 0; i < corner.size(); i++) {
                if (corner[i] == '(') depth++;
                else if (corner[i] == ')') depth--;
                else if (corner[i] == ' ' && depth == 0) { gap = i; break; }
            }
            radii[0].push_back(corner.substr(0, gap));
            radii[1].push_back(gap == std::string::npos ? corner : corner.substr(gap + 1));
        }
        const std::string across = sidesText(radii[0]);
        return radii[0] == radii[1] ? across : across + " / " + sidesText(radii[1]);
    }
    if (name == "flex") return v[0] + " " + v[1] + " " + v[2];
    if (name == "flex-flow") return withoutInitial(v, {"row", "nowrap"}, "row");
    if (name == "list-style") {
        const std::string text = withoutInitial(v, {"outside", "none", "disc"}, "disc");
        return text;
    }
    if (name == "text-decoration") return withoutInitial(v, {"none", "auto", "solid", "currentcolor"}, "none");
    if (startsWith(name, "grid-")) {
        auto isName = [](const std::string& line) {
            return line != "auto" && line.find(' ') == std::string::npos && !isDigit(line[0]) &&
                   !(line[0] == '-' && line.size() > 1 && isDigit(line[1]));
        };
        Strings lines = v;
        while (lines.size() > 1) {
            const size_t from = v.size() == 2 || lines.size() == 2 ? 0 : lines.size() - 3;
            if (lines.back() != (isName(lines[from]) ? lines[from] : std::string("auto"))) break;
            lines.pop_back();
        }
        std::string out;
        for (const std::string& line : lines) out += (out.empty() ? "" : " / ") + line;
        return out;
    }
    if (name == "font") {
        std::string out = withoutInitial({v[0], v[1], v[2]}, {"normal", "normal", "normal"}, "");
        out += (out.empty() ? "" : " ") + v[3];
        if (v[4] != "normal") out += " / " + v[4];
        return out + " " + v[5];
    }
    if (name == "transition" || name == "animation" || name == "background") {
        std::vector<Strings> lists;
        for (const std::string& part : v) lists.push_back(splitList(part));
        const size_t layers = lists[0].size();
        const bool background = name == "background";
        for (size_t k = 0; k < lists.size(); k++)
            if (lists[k].size() != (background && k == 7 ? 1 : layers)) return "";
        std::string out;
        for (size_t at = 0; at < layers; at++) {
            Strings part;
            for (size_t k = 0; k < lists.size(); k++) part.push_back(lists[k][background && k == 7 ? 0 : at]);
            std::string text;
            if (name == "transition") {
                if (part[0] == "none" && layers > 1) return "";
                // A delay is only one after a duration
                if (part[3] != "0s" && part[1] == "0s") {
                    text = withoutInitial({part[0]}, {"all"}, "");
                    text += (text.empty() ? "0s" : " 0s") + (part[2] == "ease" ? "" : " " + part[2]) + " " + part[3];
                } else {
                    text = withoutInitial(part, {"all", "0s", "ease", "0s"}, "all");
                }
            } else if (name == "animation") {
                const bool initial = part == Strings{"0s", "ease", "0s", "1", "normal", "none", "running", "none"};
                if (initial && layers == 1) return "none";
                for (const std::string& p : part) text += (text.empty() ? "" : " ") + p;
            } else {
                const bool last = at + 1 == layers;
                std::string place = part[1] == "0% 0%" && part[2] == "auto" ? "" : part[1];
                if (part[2] != "auto") place += " / " + part[2];
                std::string boxes;
                if (part[5] != "padding-box" || part[6] != "border-box") boxes = part[5] == part[6] ? part[5] : part[5] + " " + part[6];
                const std::string color = last && part[7] != "transparent" ? part[7] : "";
                for (const std::string& p : {part[0] == "none" ? std::string() : part[0], place,
                                             part[3] == "repeat" ? std::string() : part[3],
                                             part[4] == "scroll" ? std::string() : part[4], boxes, color})
                    if (!p.empty()) text += (text.empty() ? "" : " ") + p;
                if (text.empty()) text = "none";
            }
            out += (at ? ", " : "") + text;
        }
        return out;
    }
    if (startsWith(name, "place-") && v[0].find(' ') != std::string::npos && v[0] != v[1]) return v[0] + " " + v[1];
    return sidesText(v);
}

bool isKnownCssProperty(const std::string& name) {
    if (isAppliedProperty(name) || !cssLonghandsOf(name).empty()) return true;
    // Hints and features that change nothing here when they are set: a
    // script may set them and read them back. A property whose absence a
    // page works around (anchor positioning, scroll-driven animations) is
    // left out until it is there.
    static const std::unordered_set<std::string> known = {
        "accent-color", "alignment-baseline", "background-attachment", "background-blend-mode",
        "background-position-x", "background-position-y", "baseline-shift", "border-block", "border-block-color",
        "border-block-end", "border-block-start", "border-block-style", "border-block-width", "border-image",
        "border-image-outset", "border-image-repeat", "border-image-slice", "border-image-source",
        "border-image-width", "border-inline", "border-inline-color", "border-inline-end", "border-inline-start",
        "border-inline-style", "border-inline-width", "box-decoration-break", "break-after", "break-before",
        "break-inside", "caption-side", "caret-color", "clip-rule", "color-interpolation",
        "color-interpolation-filters", "color-rendering", "column-count", "column-fill", "column-rule",
        "column-rule-color", "column-rule-style", "column-rule-width", "column-span", "column-width", "columns",
        "contain-intrinsic-block-size", "contain-intrinsic-height", "contain-intrinsic-inline-size",
        "contain-intrinsic-size", "contain-intrinsic-width", "content-visibility", "counter-increment",
        "counter-reset", "counter-set", "empty-cells", "field-sizing", "flood-color", "flood-opacity",
        "font-feature-settings", "font-kerning", "font-language-override", "font-optical-sizing", "font-palette",
        "font-size-adjust", "font-stretch", "font-synthesis", "font-synthesis-small-caps", "font-synthesis-style",
        "font-synthesis-weight", "font-variant-alternates", "font-variant-east-asian", "font-variant-emoji",
        "font-variant-ligatures",
        "font-variant-numeric", "font-variant-position", "font-variation-settings", "forced-color-adjust",
        "hyphenate-character", "hyphens", "image-orientation", "image-rendering", "lighting-color", "line-break",
        "marker", "marker-end", "marker-mid", "marker-start", "mask-clip", "mask-composite", "mask-mode",
        "mask-origin", "mask-type", "offset", "offset-anchor", "offset-distance", "offset-path", "offset-position",
        "offset-rotate", "orphans", "overflow-anchor", "overflow-clip-margin", "overscroll-behavior",
        "overscroll-behavior-block", "overscroll-behavior-inline", "overscroll-behavior-x", "overscroll-behavior-y",
        "page", "page-break-after", "page-break-before", "page-break-inside", "paint-order", "print-color-adjust",
        "quotes", "resize", "ruby-align", "ruby-position", "scroll-behavior", "scroll-margin", "scroll-margin-block",
        "scroll-margin-block-end", "scroll-margin-block-start", "scroll-margin-bottom", "scroll-margin-inline",
        "scroll-margin-inline-end", "scroll-margin-inline-start", "scroll-margin-left", "scroll-margin-right",
        "scroll-margin-top", "scroll-padding", "scroll-padding-block", "scroll-padding-block-end",
        "scroll-padding-block-start", "scroll-padding-bottom", "scroll-padding-inline", "scroll-padding-inline-end",
        "scroll-padding-inline-start", "scroll-padding-left", "scroll-padding-right", "scroll-padding-top",
        "scroll-snap-align", "scroll-snap-stop", "scroll-snap-type", "scrollbar-color", "scrollbar-gutter",
        "scrollbar-width", "shape-image-threshold", "shape-margin", "shape-outside", "shape-rendering", "stop-color",
        "stop-opacity", "text-align-last", "text-combine-upright", "text-decoration-skip-ink", "text-emphasis",
        "text-emphasis-color", "text-emphasis-position", "text-emphasis-style", "text-justify", "text-orientation",
        "text-rendering", "text-size-adjust", "text-underline-position", "text-wrap-style", "touch-action",
        "transition-behavior", "unicode-bidi", "vector-effect", "widows", "writing-mode", "zoom",
        "-webkit-font-smoothing", "-webkit-line-break", "-webkit-locale", "-webkit-print-color-adjust",
        "-webkit-tap-highlight-color", "-webkit-text-security", "-webkit-text-size-adjust", "-webkit-touch-callout",
        "-webkit-user-drag", "-webkit-user-modify", "-webkit-writing-mode", "-webkit-box-align",
        "-webkit-box-direction", "-webkit-box-flex", "-webkit-box-ordinal-group", "-webkit-box-pack",
        "-webkit-box-reflect", "-webkit-box-decoration-break", "-webkit-hyphens",
    };
    return known.count(name) > 0;
}

// ---------------------------------------------------------------------------
// InlineStyleBlock
// ---------------------------------------------------------------------------

InlineStyleBlock::InlineStyleBlock(const std::string& styleAttribute, bool quirks) : quirks_(quirks) {
    if (styleAttribute.empty()) return;
    CSSParser parser;
    parser.setQuirks(quirks);
    const auto parsed = parser.parseInlineStyle(styleAttribute);
    for (size_t i = 0; i < parsed->length(); i++) {
        const std::string& name = parsed->propertyAt(i);
        // An !important longhand stays over a later shorthand without it
        std::vector<Entry> kept;
        if (!parsed->importantAt(i)) {
            for (const std::string& longhand : cssLonghandsOf(name))
                if (const Entry* e = find(longhand); e && e->important) kept.push_back(*e);
        }
        set(name, parsed->valueAt(i), parsed->importantAt(i));
        for (const Entry& e : kept) put(e.name, e.value, true);
    }
}

const InlineStyleBlock::Entry* InlineStyleBlock::find(const std::string& name) const {
    for (const Entry& e : entries_) if (e.name == name) return &e;
    return nullptr;
}

std::string InlineStyleBlock::value(const std::string& property) const {
    if (const Entry* e = find(property)) return e->value;
    const Strings& longhands = cssLonghandsOf(property);
    if (longhands.empty()) return "";
    Strings values;
    const Entry* first = nullptr;
    for (const std::string& longhand : longhands) {
        const Entry* e = find(longhand);
        if (!e || (first && first->important != e->important)) return "";
        first = first ? first : e;
        values.push_back(e->value);
    }
    return cssShorthandValue(property, values);
}

std::string InlineStyleBlock::priority(const std::string& property) const {
    if (const Entry* e = find(property)) return e->important ? "important" : "";
    const Strings& longhands = cssLonghandsOf(property);
    if (longhands.empty()) return "";
    for (const std::string& longhand : longhands) {
        const Entry* e = find(longhand);
        if (!e || !e->important) return "";
    }
    return "important";
}

void InlineStyleBlock::put(const std::string& name, const std::string& value, bool important) {
    for (size_t i = 0; i < entries_.size(); i++) {
        if (entries_[i].name != name) continue;
        // In its place, unless a shorthand kept whole after it would win
        bool covered = false;
        for (size_t j = i + 1; j < entries_.size() && !covered; j++) {
            const Strings& longhands = cssLonghandsOf(entries_[j].name);
            covered = std::find(longhands.begin(), longhands.end(), name) != longhands.end();
        }
        if (!covered) {
            entries_[i].value = value;
            entries_[i].important = important;
            return;
        }
        entries_.erase(entries_.begin() + static_cast<long>(i));
        break;
    }
    entries_.push_back({name, value, important});
}

void appendCssEscape(const std::string& s, size_t& i, std::string& out) {
    i++;
    if (i >= s.size()) return;
    if (s[i] == '\n') { i++; return; }
    if (!std::isxdigit(static_cast<unsigned char>(s[i]))) { out += s[i++]; return; }
    unsigned code = 0;
    for (int digits = 0; digits < 6 && i < s.size() && std::isxdigit(static_cast<unsigned char>(s[i])); digits++, i++)
        code = code * 16 + static_cast<unsigned>(std::strtoul(std::string(1, s[i]).c_str(), nullptr, 16));
    // One white space after a hex escape belongs to it
    if (i < s.size() && isSpace(s[i])) i++;
    ValueParser::appendUtf8(out, code);
}

std::string withAbsoluteUrls(const std::string& value, const std::string& base) {
    size_t at = value.find("url(");
    if (at == std::string::npos || base.empty()) return value;
    std::string out;
    size_t done = 0, seen = 0;
    char string = 0;   // the quote of the string `seen` is in
    for (; at != std::string::npos; at = value.find("url(", at)) {
        // (what a string says is not a function: content: "url(x)")
        for (; seen < at; seen++) {
            if (value[seen] == '\\') seen++;
            else if (string) string = value[seen] == string ? 0 : string;
            else if (value[seen] == '"' || value[seen] == '\'') string = value[seen];
        }
        if (string) {
            at += 4;
            continue;
        }
        size_t start = at + 4;
        while (start < value.size() && std::isspace(static_cast<unsigned char>(value[start]))) start++;
        const char quote = start < value.size() && (value[start] == '"' || value[start] == '\'') ? value[start] : 0;
        if (quote) start++;
        size_t end = start;
        std::string url;
        if (value.compare(start, 5, "data:") == 0) {
            while (end < value.size() && value[end] != (quote ? quote : ')')) end += value[end] == '\\' ? 2 : 1;
            if (end >= value.size()) break;
        } else {
            while (end < value.size() && value[end] != (quote ? quote : ')')) {
                if (value[end] == '\\') appendCssEscape(value, end, url);
                else url += value[end++];
            }
            while (!quote && !url.empty() && std::isspace(static_cast<unsigned char>(url.back()))) url.pop_back();
        }
        const size_t close = value.find(')', end);
        if (close == std::string::npos) break;
        if (!url.empty() && url[0] != '#') {
            const PageUrl resolved = PageUrl::resolve(base, url);
            if (resolved.valid) {
                out.append(value, done, at - done);
                out += "url(\"";
                for (char c : resolved.href()) {
                    if (c == ' ') { out += "%20"; continue; }
                    if (c == '"' || c == '\\') out += '\\';
                    out += c;
                }
                out += "\")";
                done = close + 1;
            }
        }
        at = seen = close;
    }
    return done ? out.append(value, done, std::string::npos) : value;
}

bool InlineStyleBlock::set(const std::string& property, const std::string& value, bool important) {
    if (isCustomPropertyName(property)) {
        put(property, trimmed(value), important);
        return true;
    }
    if (!isKnownCssProperty(property)) return false;
    std::string text = trimmed(value);
    if (!cssDeclarationValid(property, text)) {
        // In quirks mode a number alone is a length in px (Quirks Mode Standard §3.2)
        Nodes nodes;
        if (!quirks_ || !cssDeclarationValid(property, text, true) || !ValueParser(text).parse(nodes)) return false;
        for (Node& n : nodes)
            if (n.kind == Node::Kind::Number && n.unit.empty()) n.unit = "px";
        text = nodesText(nodes, Context());
    }
    const Strings& longhands = cssLonghandsOf(property);
    if (!longhands.empty()) {
        Nodes nodes;
        Strings parts;
        const bool whole = containsVarFunction(text) || containsEnvFunction(text) || !ValueParser(text).parse(nodes) ||
                           !expandShorthand(property, nodes, parts);
        if (!whole) {
            // One kept whole before gives way to its longhands
            entries_.erase(std::remove_if(entries_.begin(), entries_.end(), [&](const Entry& e) { return e.name == property; }),
                           entries_.end());
            for (size_t k = 0; k < longhands.size(); k++) put(longhands[k], parts[k], important);
            return true;
        }
        remove(property);
    }
    put(property, serializeCssValue(property, text), important);
    return true;
}

std::string InlineStyleBlock::remove(const std::string& property) {
    const std::string old = value(property);
    const Strings& longhands = cssLonghandsOf(property);
    auto covered = [&](const std::string& name) {
        return std::find(longhands.begin(), longhands.end(), name) != longhands.end();
    };
    entries_.erase(std::remove_if(entries_.begin(), entries_.end(), [&](const Entry& e) {
        if (e.name == property || covered(e.name)) return true;
        // A shorthand kept whole, all of whose longhands are the property's
        const Strings& inner = cssLonghandsOf(e.name);
        return !inner.empty() && !longhands.empty() && std::all_of(inner.begin(), inner.end(), covered);
    }), entries_.end());
    return old;
}

std::string InlineStyleBlock::text() const {
    // The shorthands a longhand is part of, the ones that say most first
    static const std::unordered_map<std::string, Strings> preferred = [] {
        std::unordered_map<std::string, Strings> map;
        Strings names;
        for (const auto& [name, longhands] : shorthands()) names.push_back(name);
        std::sort(names.begin(), names.end(), [](const std::string& a, const std::string& b) {
            const size_t na = cssLonghandsOf(a).size(), nb = cssLonghandsOf(b).size();
            return na != nb ? na > nb : a < b;
        });
        for (const std::string& name : names)
            for (const std::string& longhand : cssLonghandsOf(name)) map[longhand].push_back(name);
        return map;
    }();
    std::string out;
    Strings done;
    auto write = [&](const std::string& name, const std::string& value, bool important) {
        if (!out.empty()) out += ' ';
        out += name + ": " + value + (important ? " !important;" : ";");
    };
    for (const Entry& e : entries_) {
        if (std::find(done.begin(), done.end(), e.name) != done.end()) continue;
        bool written = false;
        if (auto found = preferred.find(e.name); found != preferred.end() && entries_.size() > 1) {
            for (const std::string& shorthand : found->second) {
                const Strings& longhands = cssLonghandsOf(shorthand);
                if (std::any_of(longhands.begin(), longhands.end(), [&](const std::string& longhand) {
                        return std::find(done.begin(), done.end(), longhand) != done.end();
                    })) continue;
                if (find(shorthand)) continue;
                const std::string whole = value(shorthand);
                if (whole.empty()) continue;
                write(shorthand, whole, e.important);
                done.insert(done.end(), longhands.begin(), longhands.end());
                written = true;
                break;
            }
        }
        if (!written) write(e.name, e.value, e.important);
    }
    return out;
}

} // namespace Zepra::WebCore
