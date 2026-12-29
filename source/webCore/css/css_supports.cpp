// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file css_supports.cpp
 * @brief CSS.supports() and CSS.escape() (see css_supports.hpp)
 */

#include "browser/box_transform.h"
#include "css/css_supports.hpp"
#include "css/css_computed_style.hpp"
#include "css/css_engine.hpp"
#include "css/custom_properties.hpp"
#include "css/selector_parser.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <unordered_set>
#include <vector>

namespace Zepra::WebCore {

bool isFilterValue(const std::string& value);   // style_resolver.cpp
bool isFontAxesValue(const std::string& property, const std::string& value);

namespace {

std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n\f"), b = s.find_last_not_of(" \t\r\n\f");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

std::string lower(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

// A declaration value: not empty, brackets balanced, no top-level ';' or
// '!' (an !important is not part of the value), strings closed
bool validValue(const std::string& value) {
    if (trim(value).empty()) return false;
    std::vector<char> open;
    char quote = 0;
    for (size_t i = 0; i < value.size(); i++) {
        char c = value[i];
        if (quote) {
            if (c == '\\') i++;
            else if (c == quote) quote = 0;
            continue;
        }
        if (c == '"' || c == '\'') quote = c;
        else if (c == '(' || c == '[' || c == '{') open.push_back(c == '(' ? ')' : c == '[' ? ']' : '}');
        else if (c == ')' || c == ']' || c == '}') {
            if (open.empty() || open.back() != c) return false;
            open.pop_back();
        } else if ((c == ';' || c == '!') && open.empty()) {
            return false;
        }
    }
    return open.empty() && !quote;
}

// The condition grammar of CSS Conditional 3 §6.1, over the raw text
class ConditionParser {
public:
    explicit ConditionParser(const std::string& text) : s_(text) {}

    // <supports-condition>, and nothing after it
    bool parseAll(bool& result) {
        if (!condition(result)) return false;
        skipSpace();
        return pos_ == s_.size();
    }

private:
    const std::string& s_;
    size_t pos_ = 0;

    void skipSpace() {
        while (pos_ < s_.size() && std::isspace((unsigned char)s_[pos_])) pos_++;
    }

    // A keyword followed by whitespace or '(' ("not", "and", "or")
    bool keyword(const char* word) {
        skipSpace();
        size_t n = std::char_traits<char>::length(word);
        if (s_.size() - pos_ < n || lower(s_.substr(pos_, n)) != word) return false;
        size_t after = pos_ + n;
        if (after < s_.size() && !std::isspace((unsigned char)s_[after]) && s_[after] != '(') return false;
        pos_ = after;
        return true;
    }

    bool condition(bool& result) {
        if (keyword("not")) {
            bool inner = false;
            if (!inParens(inner)) return false;
            result = !inner;
            return true;
        }
        if (!inParens(result)) return false;
        // One kind of combinator throughout: "a and b or c" is invalid
        const char* combinator = nullptr;
        for (;;) {
            size_t save = pos_;
            const char* next = keyword("and") ? "and" : keyword("or") ? "or" : nullptr;
            if (!next) { pos_ = save; return true; }
            if (combinator && std::string(combinator) != next) return false;
            combinator = next;
            bool rhs = false;
            if (!inParens(rhs)) return false;
            result = std::string(next) == "and" ? (result && rhs) : (result || rhs);
        }
    }

    // The text up to the ')' closing the '(' just consumed
    bool block(std::string& out) {
        int depth = 1;
        char quote = 0;
        size_t start = pos_;
        for (; pos_ < s_.size(); pos_++) {
            char c = s_[pos_];
            if (quote) {
                if (c == '\\') pos_++;
                else if (c == quote) quote = 0;
            } else if (c == '"' || c == '\'') {
                quote = c;
            } else if (c == '(') {
                depth++;
            } else if (c == ')' && --depth == 0) {
                out = s_.substr(start, pos_ - start);
                pos_++;
                return true;
            }
        }
        return false;
    }

    // <supports-in-parens>: ( <condition> ), ( <declaration> ), selector(),
    // or anything else balanced (<general-enclosed>, which is false)
    bool inParens(bool& result) {
        skipSpace();
        if (s_.size() - pos_ >= 9 && lower(s_.substr(pos_, 9)) == "selector(") {
            pos_ += 9;
            std::string text;
            if (!block(text)) return false;
            result = selectorSupported(text);
            return true;
        }
        // Some other function: general-enclosed
        size_t name = pos_;
        while (pos_ < s_.size() && (std::isalnum((unsigned char)s_[pos_]) || s_[pos_] == '-')) pos_++;
        if (pos_ > name) {
            const std::string function = lower(s_.substr(name, pos_ - name));
            if (pos_ >= s_.size() || s_[pos_] != '(') return false;
            pos_++;
            std::string argument;
            if (!block(argument)) return false;
            // font-format(): the formats @font-face loads (CSS Conditional 5 §2)
            const std::string format = lower(trim(argument));
            result = function == "font-format" && (format == "woff" || format == "woff2" || format == "truetype" ||
                                                   format == "opentype");
            return true;
        }
        if (pos_ >= s_.size() || s_[pos_] != '(') return false;
        pos_++;
        std::string inner;
        if (!block(inner)) return false;
        // A nested condition, else a declaration, else general-enclosed
        ConditionParser nested(inner);
        if (nested.parseAll(result)) return true;
        size_t colon = inner.find(':');
        if (colon != std::string::npos) {
            result = cssSupportsDeclaration(trim(inner.substr(0, colon)), inner.substr(colon + 1));
            return true;
        }
        result = false;
        return true;
    }
};

bool isMathCall(const std::string& v) { return !v.empty() && v.back() == ')' && isCSSMathFunction(v); }

// A number and nothing after it
bool isNumberText(const std::string& v, double& number) {
    if (v.empty() || !(std::isdigit((unsigned char)v[0]) || v[0] == '.' || v[0] == '-' || v[0] == '+')) return false;
    char* end = nullptr;
    number = std::strtod(v.c_str(), &end);
    return end != v.c_str() && !*end;
}

// One <length-percentage>: a dimension with a unit CSS has (a bare number
// only for 0, or in quirks mode), or a math function that computes
bool isLengthText(const std::string& v, bool negative, bool quirks) {
    if (v.empty()) return false;
    if (std::isdigit((unsigned char)v[0]) || v[0] == '.' || v[0] == '-' || v[0] == '+') {
        char* end = nullptr;
        const double number = std::strtod(v.c_str(), &end);
        if (end != v.c_str()) {
            if (number < 0 && !negative) return false;
            static const std::unordered_set<std::string> units = {
                "%", "px", "em", "rem", "ex", "rex", "ch", "rch", "cap", "rcap", "ic", "ric", "lh", "rlh", "cm", "mm",
                "q", "in", "pt", "pc", "vw", "vh", "vi", "vb", "vmin", "vmax", "svw", "svh", "svi", "svb", "svmin",
                "svmax", "lvw", "lvh", "lvi", "lvb", "lvmin", "lvmax", "dvw", "dvh", "dvi", "dvb", "dvmin", "dvmax",
                "cqw", "cqh", "cqi", "cqb", "cqmin", "cqmax"};
            const std::string unit = end;
            return unit.empty() ? number == 0 || quirks : units.count(unit) > 0;
        }
    }
    const CSSLength length = CSSLength::parse(v);
    return !length.isAuto() || length.isSizingKeyword();
}

} // namespace

namespace {

// The parts of a value, split at `separator` (white space: ' ') outside brackets
std::vector<std::string> topLevelParts(const std::string& v, char separator) {
    std::vector<std::string> out;
    std::string part;
    int depth = 0;
    for (char c : v) {
        if (c == '(') depth++;
        else if (c == ')') depth--;
        if (depth == 0 && (c == separator || (separator == ' ' && std::isspace(static_cast<unsigned char>(c))))) {
            if (separator != ' ' || !part.empty()) out.push_back(trim(part));
            part.clear();
        } else {
            part += c;
        }
    }
    if (separator != ' ' || !part.empty()) out.push_back(trim(part));
    return out;
}

// A number with one of the units, or a math function (0 needs its unit too)
bool isDimension(const std::string& v, std::initializer_list<const char*> units, double* number = nullptr) {
    if (isCSSMathFunction(v)) return true;
    char* end = nullptr;
    const double value = std::strtod(v.c_str(), &end);
    if (end == v.c_str() || !std::isfinite(value)) return false;
    if (number) *number = value;
    for (const char* unit : units) if (std::string(end) == unit) return true;
    return false;
}

// rotate (CSS Transforms 2 §5): an angle, with an axis before or after it
bool isRotateValue(const std::string& v) {
    if (v == "none") return true;
    std::vector<std::string> parts = topLevelParts(v, ' ');
    if (parts.size() != 1 && parts.size() != 2 && parts.size() != 4) return false;
    auto angle = [](const std::string& p) { return isDimension(p, {"deg", "rad", "grad", "turn"}); };
    if (angle(parts.back())) parts.pop_back();
    else if (angle(parts.front())) parts.erase(parts.begin());
    else return false;
    if (parts.empty()) return true;
    if (parts.size() == 1) return parts[0] == "x" || parts[0] == "y" || parts[0] == "z";
    for (const std::string& p : parts) if (!isDimension(p, {""})) return false;
    return true;
}

} // namespace

bool cssDeclarationValid(const std::string& property, const std::string& value, bool quirks) {
    return validValue(value) && (isCustomPropertyName(property) || cssValueValid(property, value, quirks));
}

bool cssValueValid(const std::string& property, const std::string& rawValue, bool quirks) {
    const std::string name = lower(property);
    const std::string v = lower(trim(rawValue));
    if (v.empty()) return false;
    if (v == "inherit" || v == "initial" || v == "unset" || v == "revert" || v == "revert-layer") return true;
    // var() is only known at computed-value time
    if (containsVarFunction(v) || containsEnvFunction(v)) return true;
    // One token: no white space outside brackets
    auto oneToken = [&] {
        int depth = 0;
        for (char c : v) {
            if (c == '(') depth++;
            else if (c == ')') depth--;
            else if (depth == 0 && std::isspace(static_cast<unsigned char>(c))) return false;
        }
        return true;
    };
    if (name == "display") {
        static const std::unordered_set<std::string> single = {
            "none", "block", "inline", "inline-block", "flex", "inline-flex", "grid", "inline-grid", "table",
            "inline-table", "table-row", "table-cell", "table-row-group", "table-header-group", "table-footer-group",
            "table-column", "table-column-group", "table-caption", "list-item", "contents", "flow-root", "ruby",
            "ruby-text", "run-in", "math", "-webkit-box", "-webkit-inline-box",
        };
        if (single.count(v)) return true;
        // The two- and three-keyword forms ("inline flex", "block flow-root list-item")
        static const std::unordered_set<std::string> parts = {
            "block", "inline", "run-in", "flow", "flow-root", "table", "flex", "grid", "ruby", "list-item",
        };
        std::istringstream words(v);
        std::string word;
        int count = 0;
        while (words >> word) {
            if (!parts.count(word)) return false;
            count++;
        }
        return count >= 2 && count <= 3;
    }
    if (name == "position")
        return v == "static" || v == "relative" || v == "absolute" || v == "fixed" || v == "sticky" || v == "-webkit-sticky";
    if (name == "border-color") {
        int count = 0;
        int depth = 0;
        std::string part;
        auto flush = [&] {
            if (part.empty()) return true;
            count++;
            bool ok = CSSColor::isValid(part);
            part.clear();
            return ok;
        };
        for (char c : v) {
            if (c == '(') depth++;
            if (c == ')') depth--;
            if (depth == 0 && std::isspace(static_cast<unsigned char>(c))) {
                if (!flush()) return false;
            } else {
                part += c;
            }
        }
        return flush() && count >= 1 && count <= 4;
    }
    const bool colorProperty = name == "color" ||
        (name.size() > 6 && name.compare(name.size() - 6, 6, "-color") == 0 && name != "scrollbar-color");
    if (colorProperty) return CSSColor::isValid(v);
    static const std::unordered_set<std::string> sizes = {
        "letter-spacing", "word-spacing", "width", "height", "min-width", "min-height", "max-width", "max-height", "top", "right", "bottom", "left",
        "margin-top", "margin-right", "margin-bottom", "margin-left", "padding-top", "padding-right", "padding-bottom",
        "padding-left", "row-gap", "column-gap", "flex-basis", "inline-size", "block-size", "min-inline-size",
        "min-block-size", "max-inline-size", "max-block-size",
    };
    if (sizes.count(name)) {
        if (!oneToken()) return false;
        if (v == "auto" || v == "none" || v == "normal" || v == "content") return true;
        // (fit-content() is a track size, not a box's)
        if (v.compare(0, 12, "fit-content(") == 0) return false;
        const bool negative = name == "top" || name == "right" || name == "bottom" || name == "left" ||
                              name.compare(0, 7, "margin-") == 0 || name == "letter-spacing" || name == "word-spacing";
        return isLengthText(v, negative, quirks);
    }
    if (name == "margin" || name == "padding") {
        // One to four of them
        int count = 0, depth = 0;
        std::string part;
        for (size_t i = 0; i <= v.size(); i++) {
            const char c = i < v.size() ? v[i] : ' ';
            if (c == '(') depth++;
            else if (c == ')') depth--;
            if (i < v.size() && (depth > 0 || !std::isspace(static_cast<unsigned char>(c)))) { part += c; continue; }
            if (part.empty()) continue;
            count++;
            if (!(part == "auto" && name == "margin") && !isLengthText(part, name == "margin", quirks)) return false;
            part.clear();
        }
        return count >= 1 && count <= 4;
    }
    double number = 0;
    if (name == "opacity") {
        if (isMathCall(v)) return true;
        return isNumberText(v.back() == '%' ? v.substr(0, v.size() - 1) : v, number);
    }
    if (name == "z-index" || name == "order") {
        if ((v == "auto" && name == "z-index") || isMathCall(v)) return true;
        return isNumberText(v, number) && v.find_first_of(".e") == std::string::npos;
    }
    if (name == "flex-grow" || name == "flex-shrink") return isMathCall(v) || (isNumberText(v, number) && number >= 0);
    if (name == "font-size") {
        static const std::unordered_set<std::string> keywords = {
            "xx-small", "x-small", "small", "medium", "large", "x-large", "xx-large", "xxx-large", "smaller", "larger", "math"};
        return keywords.count(v) || (oneToken() && isLengthText(v, false, quirks));
    }
    if (name == "font-weight") {
        if (v == "normal" || v == "bold" || v == "bolder" || v == "lighter" || isMathCall(v)) return true;
        return isNumberText(v, number) && number >= 1 && number <= 1000;
    }
    if (name == "filter" || name == "backdrop-filter") return isFilterValue(rawValue);
    if (name == "transform" || name == "-webkit-transform") {
        // The list is valid as a whole or not at all (CSS Transforms 1 §6)
        ZepraBrowser::Matrix4 matrix;
        if (ZepraBrowser::parseTransformList(trim(rawValue), 0, 0, 16, matrix)) return true;
        // (math functions are worked out when the value is computed)
        for (const char* math : {"calc(", "min(", "max(", "clamp(", "round(", "mod(", "rem(", "sin(", "cos(", "tan(",
                                 "pow(", "sqrt(", "hypot(", "log(", "exp(", "abs(", "sign("})
            if (v.find(math) != std::string::npos) return true;
        return false;
    }
    if (name == "rotate") return isRotateValue(v);
    if (name == "transition-delay" || name == "transition-duration" || name == "animation-delay" ||
        name == "animation-duration") {
        for (const std::string& part : topLevelParts(v, ',')) {
            double seconds = 0;
            if (part == "auto" && name == "animation-duration") continue;
            if (!isDimension(part, {"s", "ms"}, &seconds)) return false;
            if (seconds < 0 && name.find("duration") != std::string::npos) return false;
        }
        return true;
    }
    if (name == "font-stretch" || name == "font-width" || name == "font-optical-sizing" || name == "font-variation-settings")
        return isFontAxesValue(name, trim(rawValue));
    if (name == "visibility") return v == "visible" || v == "hidden" || v == "collapse";
    if (name == "caption-side") return v == "top" || v == "bottom";
    if (name == "float") return v == "left" || v == "right" || v == "none" || v == "inline-start" || v == "inline-end";
    if (name == "box-sizing") return v == "border-box" || v == "content-box";
    if (name == "flex-direction") return v == "row" || v == "row-reverse" || v == "column" || v == "column-reverse";
    if (name == "flex-wrap") return v == "wrap" || v == "nowrap" || v == "wrap-reverse";
    return true;
}

bool cssSupportsDeclaration(const std::string& property, const std::string& value) {
    std::string name = trim(property);
    if (name.empty() || !validValue(value)) return false;
    // Custom properties take any value (CSS Variables 1 §2)
    if (name.rfind("--", 0) == 0) return name.size() > 2;
    name = lower(name);
    return isAppliedProperty(name) && cssValueValid(name, value);
}

bool cssSupportsCondition(const std::string& conditionText) {
    bool result = false;
    // The parser goes one call deeper for each bracket
    int depth = 0;
    for (char c : conditionText) {
        if (c == '(' && ++depth > 128) return false;
        if (c == ')') depth--;
    }
    ConditionParser parser(conditionText);
    if (parser.parseAll(result)) return result;
    // CSS.supports("display: grid"): a bare declaration is read as if
    // it were wrapped in parentheses (CSS Conditional 3 §8.1)
    std::string wrapped = "(" + conditionText + ")";
    ConditionParser retry(wrapped);
    return retry.parseAll(result) && result;
}

std::string cssEscapeIdentifier(const std::string& ident) {
    // CSSOM §2.1 "serialize an identifier"
    std::string out;
    for (size_t i = 0; i < ident.size(); i++) {
        unsigned char c = (unsigned char)ident[i];
        char buf[16];
        if (c == 0) {
            out += "\xEF\xBF\xBD";  // U+FFFD
        } else if ((c >= 0x01 && c <= 0x1F) || c == 0x7F || (i == 0 && c >= '0' && c <= '9') ||
                   (i == 1 && c >= '0' && c <= '9' && ident[0] == '-')) {
            std::snprintf(buf, sizeof buf, "\\%x ", c);
            out += buf;
        } else if (i == 0 && c == '-' && ident.size() == 1) {
            out += "\\-";
        } else if (c >= 0x80 || c == '-' || c == '_' || std::isalnum(c)) {
            out += (char)c;
        } else {
            out += '\\';
            out += (char)c;
        }
    }
    return out;
}

} // namespace Zepra::WebCore
