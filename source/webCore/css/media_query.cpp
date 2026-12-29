// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file media_query.cpp
 * @brief Media query parsing and matching (see media_query.hpp)
 */

#include "css/media_query.hpp"
#include "browser/dom.hpp"
#include "browser/style_change_log.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <mutex>
#include <unordered_map>
#include <utility>

namespace Zepra::WebCore {

// ----------------------------------------------------------------------------
// Environment and the registry of live lists
// ----------------------------------------------------------------------------

namespace {

MediaEnvironment s_env;
uint64_t s_matchVersion = 0;
std::atomic<bool> s_viewportUnits{false};
std::mutex s_registryMutex;
std::vector<std::weak_ptr<MediaQueryList>>& registry() {
    static std::vector<std::weak_ptr<MediaQueryList>> lists;
    return lists;
}

}  // namespace

const MediaEnvironment& mediaEnvironment() { return s_env; }
uint64_t mediaMatchVersion() { return s_matchVersion; }
void noteViewportUnitUse() { s_viewportUnits.store(true, std::memory_order_relaxed); }

bool setMediaEnvironment(const MediaEnvironment& env) {
    if (env == s_env) return false;
    const bool resized = env.width != s_env.width || env.height != s_env.height;
    const MediaEnvironment before = std::exchange(s_env, env);
    bool changed = false;
    std::vector<std::shared_ptr<MediaQueryList>> live;
    {
        std::lock_guard<std::mutex> lock(s_registryMutex);
        auto& lists = registry();
        lists.erase(std::remove_if(lists.begin(), lists.end(),
                                   [](const std::weak_ptr<MediaQueryList>& w) { return w.expired(); }),
                    lists.end());
        for (auto& w : lists) {
            if (auto list = w.lock()) live.push_back(std::move(list));
        }
    }
    // (asked for the environment before too: the page of a frame has another
    // one, and a list does not know whose page it is from)
    for (auto& list : live) {
        if (list->matches(env) == list->matches(before)) continue;
        changed = true;
        break;
    }
    if (changed) {
        ++s_matchVersion;
        noteDomMutation();
    } else if (resized && s_viewportUnits.load(std::memory_order_relaxed)) {
        noteDomMutation();  // lengths in vw/vh are computed again
    }
    return changed;
}

// ----------------------------------------------------------------------------
// Tokens
// ----------------------------------------------------------------------------

namespace {

struct Token {
    enum Kind { Ident, Number, LParen, RParen, Colon, Slash, Less, LessEq, Greater, GreaterEq, Equal, Other, End };
    Kind kind = End;
    std::string text;  // identifier (lowercase) or the unit of a number
    double number = 0;
};

std::vector<Token> tokenize(const std::string& s) {
    std::vector<Token> out;
    size_t i = 0;
    auto isIdentStart = [](char c) {
        return std::isalpha(static_cast<unsigned char>(c)) || c == '-' || c == '_' ||
               static_cast<unsigned char>(c) >= 0x80;
    };
    auto isIdentChar = [&](char c) { return isIdentStart(c) || std::isdigit(static_cast<unsigned char>(c)); };
    while (i < s.size()) {
        char c = s[i];
        if (std::isspace(static_cast<unsigned char>(c))) { i++; continue; }
        Token t;
        if (c == '/' && i + 1 < s.size() && s[i + 1] == '*') {  // comment
            size_t end = s.find("*/", i + 2);
            i = end == std::string::npos ? s.size() : end + 2;
            continue;
        }
        bool numberStart = std::isdigit(static_cast<unsigned char>(c)) ||
                           (c == '.' && i + 1 < s.size() && std::isdigit(static_cast<unsigned char>(s[i + 1]))) ||
                           ((c == '+' || c == '-') && i + 1 < s.size() &&
                            (std::isdigit(static_cast<unsigned char>(s[i + 1])) || s[i + 1] == '.'));
        if (numberStart) {
            size_t j = i + 1;
            while (j < s.size() && (std::isdigit(static_cast<unsigned char>(s[j])) || s[j] == '.')) j++;
            if (j < s.size() && (s[j] == 'e' || s[j] == 'E') && j + 1 < s.size() &&
                (std::isdigit(static_cast<unsigned char>(s[j + 1])) ||
                 ((s[j + 1] == '+' || s[j + 1] == '-') && j + 2 < s.size() &&
                  std::isdigit(static_cast<unsigned char>(s[j + 2]))))) {
                j += 2;
                while (j < s.size() && std::isdigit(static_cast<unsigned char>(s[j]))) j++;
            }
            t.kind = Token::Number;
            t.number = std::strtod(s.substr(i, j - i).c_str(), nullptr);
            size_t u = j;
            if (u < s.size() && s[u] == '%') u++;
            else while (u < s.size() && std::isalpha(static_cast<unsigned char>(s[u]))) u++;
            for (size_t k = j; k < u; k++) t.text += static_cast<char>(std::tolower(static_cast<unsigned char>(s[k])));
            i = u;
        } else if (isIdentStart(c)) {
            size_t j = i;
            while (j < s.size() && isIdentChar(s[j])) j++;
            t.kind = Token::Ident;
            for (size_t k = i; k < j; k++) t.text += static_cast<char>(std::tolower(static_cast<unsigned char>(s[k])));
            i = j;
        } else {
            i++;
            switch (c) {
                case '(': t.kind = Token::LParen; break;
                case ')': t.kind = Token::RParen; break;
                case ':': t.kind = Token::Colon; break;
                case '/': t.kind = Token::Slash; break;
                case '=': t.kind = Token::Equal; break;
                case '<':
                case '>':
                    if (i < s.size() && s[i] == '=') {
                        i++;
                        t.kind = c == '<' ? Token::LessEq : Token::GreaterEq;
                    } else {
                        t.kind = c == '<' ? Token::Less : Token::Greater;
                    }
                    break;
                default: t.kind = Token::Other; t.text = std::string(1, c); break;
            }
        }
        out.push_back(std::move(t));
    }
    out.push_back(Token{});
    return out;
}

/// Splits a media query list at its top-level commas
std::vector<std::string> splitQueries(const std::string& text) {
    std::vector<std::string> parts;
    int depth = 0;
    size_t start = 0;
    for (size_t i = 0; i <= text.size(); i++) {
        char c = i < text.size() ? text[i] : ',';
        if (c == '(' || c == '[' || c == '{') depth++;
        else if ((c == ')' || c == ']' || c == '}') && depth > 0) depth--;
        else if (c == ',' && depth == 0) {
            parts.push_back(text.substr(start, i - start));
            start = i + 1;
        }
    }
    return parts;
}

std::string trim(const std::string& s) {
    size_t b = s.find_first_not_of(" \t\r\n\f");
    if (b == std::string::npos) return "";
    size_t e = s.find_last_not_of(" \t\r\n\f");
    return s.substr(b, e - b + 1);
}

/// Lowercases outside of nothing in particular and collapses runs of whitespace
std::string normalize(const std::string& s) {
    std::string out;
    bool space = false;
    for (char c : trim(s)) {
        if (std::isspace(static_cast<unsigned char>(c))) { space = true; continue; }
        if (space && !out.empty()) out += ' ';
        space = false;
        out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

}  // namespace

// ----------------------------------------------------------------------------
// Parsed queries
// ----------------------------------------------------------------------------

namespace {

/// A calc()/min()/max()/clamp() expression in a query value
struct CalcNode {
    enum Op { Leaf, Add, Sub, Mul, Div, Min, Max, Clamp };
    Op op = Leaf;
    double number = 0;
    std::string unit;  // for Leaf
    std::vector<std::shared_ptr<const CalcNode>> kids;
};
using CalcPtr = std::shared_ptr<const CalcNode>;

}  // namespace

struct MediaQueryList::Node {
    enum Kind { Unknown, Type, Not, And, Or, Feature, Range };
    struct Value {
        enum Kind { None, Number, Ident, Ratio, Calc } kind = None;
        double number = 0;
        double denominator = 1;
        std::string unit;   // for Number
        std::string ident;  // for Ident
        CalcPtr calc;       // for Calc
    };
    Kind kind = Unknown;  // Unknown: <general-enclosed>, which is neither true nor false
    std::string name;  // media type, or feature name without min-/max-
    std::vector<std::shared_ptr<const Node>> kids;
    // Feature: prefix -1 = min-, 1 = max-, 0 none; hasValue false = boolean context
    int prefix = 0;
    bool hasValue = false;
    Value value;
    // Range: [low op1] name [op2 high]; ops are Token kinds (Less, LessEq, ...)
    // written as "value op name" (left) and "name op value" (right)
    bool hasLeft = false, hasRight = false;
    int leftOp = 0, rightOp = 0;
    Value left, right;
};

namespace {

using Node = MediaQueryList::Node;
using NodePtr = std::shared_ptr<const Node>;

NodePtr unknownNode() { return std::make_shared<Node>(); }

class QueryParser {
public:
    explicit QueryParser(const std::string& text) : tokens_(tokenize(text)) {}

    /// <media-query>; null when it cannot be parsed
    NodePtr parseQuery() {
        NodePtr result;
        if (peek().kind == Token::LParen || (isKeyword("not") && peek(1).kind == Token::LParen)) {
            result = parseCondition(true);
        } else {
            bool negate = false;
            if (isKeyword("not")) { negate = true; next(); }
            else if (isKeyword("only")) next();
            if (peek().kind != Token::Ident || isReserved(peek().text)) return nullptr;
            auto type = std::make_shared<Node>();
            type->kind = Node::Type;
            type->name = next().text;
            NodePtr query = type;
            if (isKeyword("and")) {
                next();
                NodePtr condition = parseCondition(false);
                if (!condition) return nullptr;
                auto both = std::make_shared<Node>();
                both->kind = Node::And;
                both->kids = {type, condition};
                query = both;
            }
            if (negate) {
                auto n = std::make_shared<Node>();
                n->kind = Node::Not;
                n->kids = {query};
                query = n;
            }
            result = query;
        }
        if (!result || peek().kind != Token::End) return nullptr;
        return result;
    }

    /// <container-condition>; null when it cannot be parsed
    NodePtr parseContainerCondition() {
        NodePtr condition = parseCondition(true);
        return condition && peek().kind == Token::End ? condition : nullptr;
    }

    /// <source-size>: [<media-condition>] <length>; false when invalid.
    /// `condition` stays null for an entry without one.
    bool parseSourceSize(NodePtr& condition, Node::Value& length) {
        if (peek().kind == Token::LParen || isKeyword("not")) {
            condition = parseCondition(true);
            if (!condition) return false;
        }
        if (!parseValue(length)) return false;
        return peek().kind == Token::End;
    }

private:
    std::vector<Token> tokens_;
    size_t pos_ = 0;

    const Token& peek(size_t ahead = 0) const {
        size_t i = std::min(pos_ + ahead, tokens_.size() - 1);
        return tokens_[i];
    }
    const Token& next() {
        const Token& t = tokens_[pos_];
        if (pos_ + 1 < tokens_.size()) pos_++;
        return t;
    }
    bool isKeyword(const char* word) const { return peek().kind == Token::Ident && peek().text == word; }
    static bool isReserved(const std::string& w) {
        return w == "not" || w == "and" || w == "or" || w == "only" || w == "layer";
    }

    /// <media-condition> (allowOr) or <media-condition-without-or>
    NodePtr parseCondition(bool allowOr) {
        if (isKeyword("not")) {
            next();
            NodePtr inner = parseInParens();
            if (!inner) return nullptr;
            auto n = std::make_shared<Node>();
            n->kind = Node::Not;
            n->kids = {inner};
            return n;
        }
        NodePtr first = parseInParens();
        if (!first) return nullptr;
        if (!isKeyword("and") && !(allowOr && isKeyword("or"))) return first;
        std::string joiner = peek().text;
        auto group = std::make_shared<Node>();
        group->kind = joiner == "and" ? Node::And : Node::Or;
        group->kids.push_back(first);
        while (isKeyword(joiner.c_str())) {
            next();
            NodePtr more = parseInParens();
            if (!more) return nullptr;
            group->kids.push_back(more);
        }
        // "a and b or c" is invalid: mixing needs parentheses
        if (isKeyword("and") || isKeyword("or")) return nullptr;
        return group;
    }

    /// <media-in-parens>: a nested condition, a feature, or <general-enclosed> (unknown)
    NodePtr parseInParens() {
        // <general-enclosed> as a function: style(--x: y), scroll-state(...)
        if (peek().kind == Token::Ident && peek(1).kind == Token::LParen && !isReserved(peek().text)) {
            next();
            return skipEnclosed() ? unknownNode() : nullptr;
        }
        if (peek().kind != Token::LParen) return nullptr;
        size_t start = pos_;
        next();
        // A nested condition
        if (peek().kind == Token::LParen || isKeyword("not")) {
            size_t save = pos_;
            NodePtr inner = parseCondition(true);
            if (inner && peek().kind == Token::RParen) {
                next();
                return inner;
            }
            pos_ = save;
        }
        size_t save = pos_;
        NodePtr feature = parseFeature();
        if (feature && peek().kind == Token::RParen) {
            next();
            return feature;
        }
        pos_ = save;
        // <general-enclosed>: anything balanced; neither true nor false
        pos_ = start;
        return skipEnclosed() ? unknownNode() : nullptr;
    }

    bool skipEnclosed() {
        int depth = 0;
        while (peek().kind != Token::End) {
            Token::Kind k = next().kind;
            if (k == Token::LParen) depth++;
            else if (k == Token::RParen && --depth == 0) return true;
        }
        return false;
    }

    static bool isMathFunction(const std::string& name) {
        return name == "calc" || name == "min" || name == "max" || name == "clamp";
    }
    bool isOperator(const char* op) const {
        const Token& t = peek();
        if (op[0] == '/') return t.kind == Token::Slash;
        if (op[0] == '-') return t.kind == Token::Ident && t.text == "-";
        return t.kind == Token::Other && t.text == op;
    }

    /// calc()'s <calc-sum>
    CalcPtr parseCalcSum() {
        CalcPtr left = parseCalcProduct();
        while (left) {
            CalcNode::Op op;
            if (isOperator("+")) op = CalcNode::Add;
            else if (isOperator("-")) op = CalcNode::Sub;
            else if (peek().kind == Token::Number && peek().number < 0) {
                // "a -2px" tokenizes as a signed number; read it as a - 2px
                op = CalcNode::Add;
                auto n = std::make_shared<CalcNode>();
                n->kids = {left, parseCalcProduct()};
                if (!n->kids[1]) return nullptr;
                n->op = op;
                left = n;
                continue;
            } else break;
            next();
            CalcPtr right = parseCalcProduct();
            if (!right) return nullptr;
            auto n = std::make_shared<CalcNode>();
            n->op = op;
            n->kids = {left, right};
            left = n;
        }
        return left;
    }
    CalcPtr parseCalcProduct() {
        CalcPtr left = parseCalcValue();
        while (left && (isOperator("*") || isOperator("/"))) {
            CalcNode::Op op = isOperator("*") ? CalcNode::Mul : CalcNode::Div;
            next();
            CalcPtr right = parseCalcValue();
            if (!right) return nullptr;
            auto n = std::make_shared<CalcNode>();
            n->op = op;
            n->kids = {left, right};
            left = n;
        }
        return left;
    }
    CalcPtr parseCalcValue() {
        const Token& t = peek();
        if (t.kind == Token::Number) {
            next();
            auto n = std::make_shared<CalcNode>();
            n->number = t.number;
            n->unit = t.text;
            return n;
        }
        if (t.kind == Token::LParen) {
            next();
            CalcPtr inner = parseCalcSum();
            if (!inner || peek().kind != Token::RParen) return nullptr;
            next();
            return inner;
        }
        if (t.kind == Token::Ident && isMathFunction(t.text) && peek(1).kind == Token::LParen) return parseMathFunction();
        return nullptr;
    }
    /// calc(...), min(...), max(...), clamp(a, b, c); at the function name
    CalcPtr parseMathFunction() {
        std::string name = next().text;
        next();  // (
        std::vector<CalcPtr> args;
        while (true) {
            CalcPtr arg = parseCalcSum();
            if (!arg) return nullptr;
            args.push_back(arg);
            if (peek().kind == Token::Other && peek().text == ",") { next(); continue; }
            break;
        }
        if (peek().kind != Token::RParen) return nullptr;
        next();
        if (name == "calc") return args.size() == 1 ? args[0] : nullptr;
        if (name == "clamp" && args.size() != 3) return nullptr;
        auto n = std::make_shared<CalcNode>();
        n->op = name == "min" ? CalcNode::Min : name == "max" ? CalcNode::Max : CalcNode::Clamp;
        n->kids = std::move(args);
        return n;
    }

    bool parseValue(Node::Value& out) {
        const Token& t = peek();
        if (t.kind == Token::Number) {
            next();
            out.kind = Node::Value::Number;
            out.number = t.number;
            out.unit = t.text;
            if (out.unit.empty() && peek().kind == Token::Slash && peek(1).kind == Token::Number &&
                peek(1).text.empty()) {
                next();
                out.kind = Node::Value::Ratio;
                out.denominator = next().number;
            }
            return true;
        }
        if (t.kind == Token::Ident && isMathFunction(t.text) && peek(1).kind == Token::LParen) {
            CalcPtr calc = parseMathFunction();
            if (!calc) return false;
            out.kind = Node::Value::Calc;
            out.calc = calc;
            return true;
        }
        if (t.kind == Token::Ident && !isReserved(t.text)) {
            next();
            out.kind = Node::Value::Ident;
            out.ident = t.text;
            return true;
        }
        return false;
    }

    static bool isComparison(Token::Kind k) {
        return k == Token::Less || k == Token::LessEq || k == Token::Greater || k == Token::GreaterEq ||
               k == Token::Equal;
    }

    NodePtr parseFeature() {
        auto n = std::make_shared<Node>();
        // "name", "name: value", "name op value"
        if (peek().kind == Token::Ident && (peek(1).kind == Token::RParen || peek(1).kind == Token::Colon ||
                                            isComparison(peek(1).kind))) {
            std::string name = next().text;
            if (peek().kind == Token::RParen) {
                n->kind = Node::Feature;
                n->name = name;
                return n;
            }
            if (peek().kind == Token::Colon) {
                next();
                n->kind = Node::Feature;
                if (name.rfind("min-", 0) == 0) { n->prefix = -1; name = name.substr(4); }
                else if (name.rfind("max-", 0) == 0) { n->prefix = 1; name = name.substr(4); }
                else if (name.rfind("-webkit-min-", 0) == 0) { n->prefix = -1; name = "-webkit-" + name.substr(12); }
                else if (name.rfind("-webkit-max-", 0) == 0) { n->prefix = 1; name = "-webkit-" + name.substr(12); }
                n->name = name;
                n->hasValue = true;
                return parseValue(n->value) ? n : nullptr;
            }
            n->kind = Node::Range;
            n->name = name;
            n->hasRight = true;
            n->rightOp = next().kind;
            return parseValue(n->right) ? n : nullptr;
        }
        // "value op name [op value]"
        n->kind = Node::Range;
        if (!parseValue(n->left) || !isComparison(peek().kind)) return nullptr;
        n->hasLeft = true;
        n->leftOp = next().kind;
        if (peek().kind != Token::Ident) return nullptr;
        n->name = next().text;
        if (isComparison(peek().kind)) {
            n->hasRight = true;
            n->rightOp = next().kind;
            if (!parseValue(n->right)) return nullptr;
            // Both comparisons must point the same way
            bool leftLess = n->leftOp == Token::Less || n->leftOp == Token::LessEq;
            bool rightLess = n->rightOp == Token::Less || n->rightOp == Token::LessEq;
            if (n->leftOp == Token::Equal || n->rightOp == Token::Equal || leftLess != rightLess) return nullptr;
        }
        return n;
    }
};

// ----------------------------------------------------------------------------
// Matching. Media Queries 4 §3 uses three values: a feature it does not
// know, a value it cannot read or <general-enclosed> is "unknown", which
// `not` keeps unknown and which a whole query treats as false.
// ----------------------------------------------------------------------------

enum Tri { False = 0, True = 1, Unknown = -1 };
Tri tri(bool b) { return b ? True : False; }

enum class FeatureType { Unknown, Length, Ratio, Resolution, Integer, Number, Discrete };

FeatureType featureType(const std::string& name) {
    if (name == "width" || name == "height" || name == "device-width" || name == "device-height") return FeatureType::Length;
    if (name == "aspect-ratio" || name == "device-aspect-ratio") return FeatureType::Ratio;
    if (name == "resolution") return FeatureType::Resolution;
    if (name == "color" || name == "color-index" || name == "monochrome") return FeatureType::Integer;
    if (name == "-webkit-device-pixel-ratio" || name == "-webkit-transform-3d") return FeatureType::Number;
    static const char* discrete[] = {"orientation", "prefers-color-scheme", "prefers-reduced-motion",
        "prefers-reduced-transparency", "prefers-reduced-data", "prefers-contrast", "hover", "any-hover",
        "pointer", "any-pointer", "scripting", "update", "display-mode", "forced-colors", "inverted-colors",
        "color-gamut", "dynamic-range", "video-dynamic-range", "grid", "overflow-block", "overflow-inline", "scan",
        "environment-blending", "nav-controls", "video-color-gamut"};
    for (const char* d : discrete) if (name == d) return FeatureType::Discrete;
    return FeatureType::Unknown;
}

/// The keywords a discrete feature takes
bool validKeyword(const std::string& name, const std::string& v) {
    auto in = [&](std::initializer_list<const char*> words) {
        for (const char* w : words) if (v == w) return true;
        return false;
    };
    if (name == "orientation") return in({"portrait", "landscape"});
    if (name == "prefers-color-scheme") return in({"light", "dark"});
    if (name == "prefers-reduced-motion" || name == "prefers-reduced-transparency" || name == "prefers-reduced-data")
        return in({"no-preference", "reduce"});
    if (name == "prefers-contrast") return in({"no-preference", "more", "less", "custom"});
    if (name == "hover" || name == "any-hover") return in({"none", "hover"});
    if (name == "pointer" || name == "any-pointer") return in({"none", "coarse", "fine"});
    if (name == "scripting") return in({"none", "initial-only", "enabled"});
    if (name == "update") return in({"none", "slow", "fast"});
    if (name == "display-mode")
        return in({"fullscreen", "standalone", "minimal-ui", "browser", "picture-in-picture", "window-controls-overlay"});
    if (name == "forced-colors") return in({"none", "active"});
    if (name == "inverted-colors") return in({"none", "inverted"});
    if (name == "color-gamut" || name == "video-color-gamut") return in({"srgb", "p3", "rec2020"});
    if (name == "dynamic-range" || name == "video-dynamic-range") return in({"standard", "high"});
    if (name == "overflow-block") return in({"none", "scroll", "paged"});
    if (name == "overflow-inline") return in({"none", "scroll"});
    if (name == "scan") return in({"interlace", "progressive"});
    if (name == "environment-blending") return in({"opaque", "additive", "subtractive"});
    if (name == "nav-controls") return in({"none", "back"});
    return false;
}

bool isPrint(const MediaEnvironment& env) { return env.mediaType == "print"; }

const char* pointerName(MediaEnvironment::Pointer p) {
    return p == MediaEnvironment::Pointer::Fine ? "fine" : p == MediaEnvironment::Pointer::Coarse ? "coarse" : "none";
}

/// The current keyword of a discrete feature
std::string discreteValue(const std::string& name, const MediaEnvironment& env) {
    using C = MediaEnvironment::Contrast;
    if (name == "orientation") return env.height >= env.width ? "portrait" : "landscape";
    if (name == "prefers-color-scheme") return env.prefersDark ? "dark" : "light";
    if (name == "prefers-reduced-motion") return env.prefersReducedMotion ? "reduce" : "no-preference";
    if (name == "prefers-reduced-transparency") return env.prefersReducedTransparency ? "reduce" : "no-preference";
    if (name == "prefers-reduced-data") return env.prefersReducedData ? "reduce" : "no-preference";
    if (name == "prefers-contrast") {
        switch (env.prefersContrast) {
            case C::More: return "more";
            case C::Less: return "less";
            case C::Custom: return "custom";
            default: return env.forcedColors ? "custom" : "no-preference";
        }
    }
    if (name == "hover") return env.hover && !isPrint(env) ? "hover" : "none";
    if (name == "any-hover") return env.anyHover && !isPrint(env) ? "hover" : "none";
    if (name == "pointer") return isPrint(env) ? "none" : pointerName(env.pointer);
    if (name == "any-pointer") return isPrint(env) ? "none" : pointerName(env.anyPointer);
    if (name == "scripting") return env.scripting ? "enabled" : "none";
    if (name == "update") return isPrint(env) ? "none" : "fast";
    if (name == "display-mode") return env.displayMode;
    if (name == "forced-colors") return env.forcedColors ? "active" : "none";
    if (name == "inverted-colors") return env.invertedColors ? "inverted" : "none";
    if (name == "dynamic-range" || name == "video-dynamic-range") return env.highDynamicRange ? "high" : "standard";
    if (name == "overflow-block") return isPrint(env) ? "paged" : "scroll";
    if (name == "overflow-inline") return isPrint(env) ? "none" : "scroll";
    if (name == "scan") return "progressive";
    if (name == "environment-blending") return "opaque";
    if (name == "nav-controls") return "back";
    return "";
}

/// (feature: keyword) for a discrete feature
bool discreteMatches(const std::string& name, const std::string& keyword, const MediaEnvironment& env) {
    if (name == "color-gamut" || name == "video-color-gamut") {
        // The screen covers sRGB, and P3 / Rec. 2020 when it is that wide
        int have = static_cast<int>(env.colorGamut);
        int want = keyword == "srgb" ? 0 : keyword == "p3" ? 1 : 2;
        return have >= want;
    }
    if (name == "dynamic-range" || name == "video-dynamic-range") return keyword == "standard" || env.highDynamicRange;
    return keyword == discreteValue(name, env);
}

/// A discrete feature in a boolean context ("(hover)"): false for its "off" value
bool discreteTrue(const std::string& name, const MediaEnvironment& env) {
    if (name == "color-gamut" || name == "video-color-gamut" || name == "dynamic-range" ||
        name == "video-dynamic-range" || name == "prefers-color-scheme" || name == "orientation")
        return true;
    if (name == "grid") return false;
    std::string v = discreteValue(name, env);
    return v != "none" && v != "no-preference";
}

/// A length in CSS pixels; false for a dimension that is not a length
bool unitToPixels(double n, const std::string& u, const MediaEnvironment& env, double& px) {
    const double em = env.fontSize > 0 ? env.fontSize : 16;
    if (u == "px") px = n;
    else if (u == "em" || u == "rem" || u == "lh" || u == "rlh") px = n * em * (u[0] == 'l' || u[1] == 'l' ? 1.2 : 1);
    else if (u == "ex" || u == "rex" || u == "ch" || u == "rch") px = n * em / 2;
    else if (u == "cap" || u == "rcap") px = n * em * 0.7;
    else if (u == "ic" || u == "ric") px = n * em;
    else if (u == "in") px = n * 96;
    else if (u == "cm") px = n * 96 / 2.54;
    else if (u == "mm") px = n * 96 / 25.4;
    else if (u == "q") px = n * 96 / 101.6;
    else if (u == "pt") px = n * 96 / 72;
    else if (u == "pc") px = n * 16;
    else if (u == "vw" || u == "svw" || u == "lvw" || u == "dvw" || u == "vi" || u == "svi" || u == "lvi" || u == "dvi")
        px = n * env.width / 100;
    else if (u == "vh" || u == "svh" || u == "lvh" || u == "dvh" || u == "vb" || u == "svb" || u == "lvb" || u == "dvb")
        px = n * env.height / 100;
    else if (u == "vmin" || u == "svmin" || u == "lvmin" || u == "dvmin") px = n * std::min(env.width, env.height) / 100;
    else if (u == "vmax" || u == "svmax" || u == "lvmax" || u == "dvmax") px = n * std::max(env.width, env.height) / 100;
    else return false;
    return true;
}

bool unitToDppx(double n, const std::string& u, double& dppx) {
    if (u == "dppx" || u == "x") dppx = n;
    else if (u == "dpi") dppx = n / 96;
    else if (u == "dpcm") dppx = n * 2.54 / 96;
    else return false;
    return true;
}

/// What a calc() expression computes to
struct Quantity {
    enum Dim { Invalid, Number, Length, Resolution } dim = Invalid;
    double v = 0;
};

Quantity evalCalc(const CalcNode& n, const MediaEnvironment& env) {
    Quantity q;
    if (n.op == CalcNode::Leaf) {
        if (n.unit.empty()) { q.dim = Quantity::Number; q.v = n.number; }
        else if (unitToPixels(n.number, n.unit, env, q.v)) q.dim = Quantity::Length;
        else if (unitToDppx(n.number, n.unit, q.v)) q.dim = Quantity::Resolution;
        return q;
    }
    std::vector<Quantity> args;
    for (const auto& k : n.kids) {
        args.push_back(evalCalc(*k, env));
        if (args.back().dim == Quantity::Invalid) return Quantity{};
    }
    switch (n.op) {
        case CalcNode::Add:
        case CalcNode::Sub:
            if (args[0].dim != args[1].dim) return Quantity{};
            q.dim = args[0].dim;
            q.v = n.op == CalcNode::Add ? args[0].v + args[1].v : args[0].v - args[1].v;
            return q;
        case CalcNode::Mul:
            if (args[0].dim != Quantity::Number && args[1].dim != Quantity::Number) return Quantity{};
            q.dim = args[0].dim == Quantity::Number ? args[1].dim : args[0].dim;
            q.v = args[0].v * args[1].v;
            return q;
        case CalcNode::Div:
            if (args[1].dim != Quantity::Number || args[1].v == 0) return Quantity{};
            q.dim = args[0].dim;
            q.v = args[0].v / args[1].v;
            return q;
        case CalcNode::Min:
        case CalcNode::Max:
        case CalcNode::Clamp: {
            for (const auto& a : args) if (a.dim != args[0].dim) return Quantity{};
            q.dim = args[0].dim;
            if (n.op == CalcNode::Clamp) {
                q.v = std::max(args[0].v, std::min(args[1].v, args[2].v));
            } else {
                q.v = args[0].v;
                for (const auto& a : args) q.v = n.op == CalcNode::Min ? std::min(q.v, a.v) : std::max(q.v, a.v);
            }
            return q;
        }
        default:
            return Quantity{};
    }
}

/// A plain or calc() value as a quantity of the given dimension
bool quantityOf(const Node::Value& v, const MediaEnvironment& env, Quantity::Dim dim, double& out) {
    Quantity q;
    if (v.kind == Node::Value::Calc) {
        q = evalCalc(*v.calc, env);
    } else if (v.kind == Node::Value::Number) {
        CalcNode leaf;
        leaf.number = v.number;
        leaf.unit = v.unit;
        q = evalCalc(leaf, env);
        // A bare 0 is a length too
        if (dim == Quantity::Length && q.dim == Quantity::Number && q.v == 0) q.dim = Quantity::Length;
    } else {
        return false;
    }
    if (q.dim != dim || !std::isfinite(q.v)) return false;
    out = q.v;
    return true;
}

/// The environment's value of a range feature, and the query's value in the same units
bool rangeValues(const std::string& name, const Node::Value& v, const MediaEnvironment& env,
                 double& actual, double& wanted) {
    switch (featureType(name)) {
        case FeatureType::Length:
            actual = name == "width" ? env.width : name == "height" ? env.height
                   : name == "device-width" ? env.deviceWidth() : env.deviceHeight();
            return quantityOf(v, env, Quantity::Length, wanted) && wanted >= 0;
        case FeatureType::Ratio: {
            double w = name == "aspect-ratio" ? env.width : env.deviceWidth();
            double h = name == "aspect-ratio" ? env.height : env.deviceHeight();
            actual = h > 0 ? w / h : INFINITY;
            if (v.kind == Node::Value::Ratio) {
                if (v.number < 0 || v.denominator < 0) return false;
                wanted = v.denominator == 0 ? (v.number == 0 ? NAN : INFINITY) : v.number / v.denominator;
                return !std::isnan(wanted);
            }
            if (quantityOf(v, env, Quantity::Number, wanted)) return wanted >= 0;
            return false;
        }
        case FeatureType::Resolution:
            actual = env.devicePixelRatio;
            if (v.kind == Node::Value::Ident && v.ident == "infinite") { wanted = INFINITY; return true; }
            return quantityOf(v, env, Quantity::Resolution, wanted) && wanted >= 0;
        case FeatureType::Integer:
            actual = name == "color" ? 8 : 0;
            if (v.kind != Node::Value::Number || !v.unit.empty() || v.number != std::floor(v.number) || v.number < 0)
                return false;
            wanted = v.number;
            return true;
        case FeatureType::Number:
            actual = name == "-webkit-transform-3d" ? 1 : env.devicePixelRatio;
            return quantityOf(v, env, Quantity::Number, wanted);
        default:
            return false;
    }
}

bool compare(double a, int op, double b) {
    const double eps = 1e-9;
    if (std::isinf(a) || std::isinf(b)) {
        switch (op) {
            case Token::Less: return a < b;
            case Token::LessEq: return a <= b;
            case Token::Greater: return a > b;
            case Token::GreaterEq: return a >= b;
            case Token::Equal: return a == b;
            default: return false;
        }
    }
    switch (op) {
        case Token::Less: return a < b - eps;
        case Token::LessEq: return a <= b + eps;
        case Token::Greater: return a > b + eps;
        case Token::GreaterEq: return a >= b - eps;
        case Token::Equal: return std::fabs(a - b) <= eps;
        default: return false;
    }
}

Tri matchNode(const Node& n, const MediaEnvironment& env) {
    switch (n.kind) {
        case Node::Unknown: return Unknown;
        case Node::Type: return tri(n.name == "all" || n.name == env.mediaType);
        case Node::Not: {
            Tri inner = matchNode(*n.kids[0], env);
            return inner == Unknown ? Unknown : tri(inner == False);
        }
        case Node::And: {
            Tri result = True;
            for (const auto& k : n.kids) {
                Tri t = matchNode(*k, env);
                if (t == False) return False;
                if (t == Unknown) result = Unknown;
            }
            return result;
        }
        case Node::Or: {
            Tri result = False;
            for (const auto& k : n.kids) {
                Tri t = matchNode(*k, env);
                if (t == True) return True;
                if (t == Unknown) result = Unknown;
            }
            return result;
        }
        case Node::Feature: {
            FeatureType type = featureType(n.name);
            if (type == FeatureType::Unknown) return Unknown;
            if (!n.hasValue) {
                if (n.prefix != 0) return Unknown;
                if (type == FeatureType::Discrete) return tri(discreteTrue(n.name, env));
                Node::Value zero;
                zero.kind = Node::Value::Number;
                double actual = 0, ignored = 0;
                rangeValues(n.name, zero, env, actual, ignored);
                return tri(actual != 0);
            }
            if (type == FeatureType::Discrete) {
                if (n.prefix != 0) return Unknown;  // min-/max- only on range features
                if (n.name == "grid") {
                    if (n.value.kind != Node::Value::Number || !n.value.unit.empty() ||
                        (n.value.number != 0 && n.value.number != 1))
                        return Unknown;
                    return tri(n.value.number == 0);
                }
                if (n.value.kind != Node::Value::Ident || !validKeyword(n.name, n.value.ident)) return Unknown;
                return tri(discreteMatches(n.name, n.value.ident, env));
            }
            double actual = 0, wanted = 0;
            if (!rangeValues(n.name, n.value, env, actual, wanted)) return Unknown;
            if (n.prefix < 0) return tri(compare(actual, Token::GreaterEq, wanted));
            if (n.prefix > 0) return tri(compare(actual, Token::LessEq, wanted));
            return tri(compare(actual, Token::Equal, wanted));
        }
        case Node::Range: {
            FeatureType type = featureType(n.name);
            if (type == FeatureType::Unknown || type == FeatureType::Discrete) return Unknown;
            double actual = 0, wanted = 0;
            bool result = true;
            if (n.hasLeft) {
                // "value op name": compare value op actual
                if (!rangeValues(n.name, n.left, env, actual, wanted)) return Unknown;
                result = result && compare(wanted, n.leftOp, actual);
            }
            if (n.hasRight) {
                if (!rangeValues(n.name, n.right, env, actual, wanted)) return Unknown;
                result = result && compare(actual, n.rightOp, wanted);
            }
            return tri(result);
        }
    }
    return Unknown;
}

}  // namespace

double evaluateSourceSizes(const std::string& sizes, const MediaEnvironment& env) {
    std::string trimmed = trim(sizes);
    if (trimmed.empty()) return -1;
    for (const std::string& part : splitQueries(trimmed)) {
        std::string entry = normalize(part);
        if (entry.empty()) continue;
        NodePtr condition;
        Node::Value length;
        if (!QueryParser(entry).parseSourceSize(condition, length)) continue;
        double px = 0;
        if (!quantityOf(length, env, Quantity::Length, px) || px < 0) continue;
        if (condition && matchNode(*condition, env) != True) continue;
        return px;
    }
    return -1;
}

// ----------------------------------------------------------------------------
// Container queries
// ----------------------------------------------------------------------------

namespace {

struct ContainerInfo {
    bool inlineSize = false, block = false;
    std::vector<std::string> names;
    double width = 0, height = 0;
    bool operator==(const ContainerInfo& o) const {
        return inlineSize == o.inlineSize && block == o.block && names == o.names &&
               std::fabs(width - o.width) < 0.01 && std::fabs(height - o.height) < 0.01;
    }
};

std::unordered_map<const DOMElement*, ContainerInfo> s_containers, s_reporting;
bool s_containerQueriesUsed = false;
int s_containerChanges = 0;  // reports in a row that changed the sizes
bool s_containersSkipped = false;  // some of them restyled nothing

/// Replaces a whole word (letters, digits, '-') in `text`
std::string replaceWord(const std::string& text, const std::string& word, const std::string& with) {
    std::string out;
    size_t i = 0;
    auto wordChar = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_'; };
    while (i < text.size()) {
        size_t at = text.find(word, i);
        if (at == std::string::npos) { out += text.substr(i); break; }
        size_t end = at + word.size();
        // "min-inline-size" is a word too: allow a "min-"/"max-" before it
        bool startOk = at == 0 || !wordChar(text[at - 1]) ||
                       (at >= 4 && (text.compare(at - 4, 4, "min-") == 0 || text.compare(at - 4, 4, "max-") == 0) &&
                        (at == 4 || !wordChar(text[at - 5])));
        bool endOk = end >= text.size() || !wordChar(text[end]);
        out += text.substr(i, at - i);
        out += startOk && endOk ? with : word;
        i = end;
    }
    return out;
}

}  // namespace

ContainerQuery::~ContainerQuery() = default;

std::shared_ptr<ContainerQuery> ContainerQuery::parse(const std::string& prelude) {
    s_containerQueriesUsed = true;
    std::string text = normalize(prelude);
    std::shared_ptr<ContainerQuery> q(new ContainerQuery());
    // An optional <container-name> first: an identifier that is not a keyword
    // and not a function
    size_t n = 0;
    while (n < text.size() && (std::isalnum(static_cast<unsigned char>(text[n])) || text[n] == '-' || text[n] == '_' ||
                               static_cast<unsigned char>(text[n]) >= 0x80))
        n++;
    if (n > 0 && (n == text.size() || text[n] != '(')) {
        std::string word = text.substr(0, n);
        if (word != "not" && word != "and" && word != "or" && word != "none" && word != "only") {
            q->name_ = word;
            text = trim(text.substr(n));
        }
    }
    if (text.empty()) return nullptr;
    q->text_ = text;
    // Logical sizes are physical in horizontal writing
    std::string condition = replaceWord(replaceWord(text, "inline-size", "width"), "block-size", "height");
    q->condition_ = QueryParser(condition).parseContainerCondition();
    if (!q->condition_) return nullptr;
    auto uses = [&](const char* w) { return replaceWord(condition, w, "\x01") != condition; };
    q->needsWidth_ = uses("width") || uses("aspect-ratio") || uses("orientation");
    q->needsHeight_ = uses("height") || uses("aspect-ratio") || uses("orientation");
    return q;
}

bool ContainerQuery::matches(const DOMElement* element) const {
    if (!element || !condition_ || s_containers.empty()) return false;
    for (DOMNode* node = element->parentNode(); node; node = node->parentNode()) {
        if (node->nodeType() != NodeType::Element) continue;
        auto it = s_containers.find(static_cast<const DOMElement*>(node));
        if (it == s_containers.end()) continue;
        const ContainerInfo& c = it->second;
        if (!name_.empty() && std::find(c.names.begin(), c.names.end(), name_) == c.names.end()) continue;
        if (needsWidth_ && !c.inlineSize) continue;
        if (needsHeight_ && !c.block) continue;
        MediaEnvironment env = mediaEnvironment();
        env.width = c.width;
        env.height = c.block ? c.height : 0;
        return matchNode(*condition_, env) == True;
    }
    return false;  // no eligible container: unknown
}

bool allContainersMatch(const std::vector<std::shared_ptr<const ContainerQuery>>& queries, const DOMElement* element) {
    for (const auto& q : queries) {
        if (!q || !q->matches(element)) return false;
    }
    return true;
}

bool containerQueriesUsed() { return s_containerQueriesUsed; }

namespace { bool s_containerUnitsUsed = false; }
void noteContainerUnitUse() { s_containerUnitsUsed = s_containerQueriesUsed = true; }
bool containerUnitsUsed() { return s_containerUnitsUsed; }

void containerSizeFor(const DOMElement* element, float& width, float& height) {
    width = height = -1;
    if (!element || s_containers.empty()) return;
    for (DOMNode* node = element->parentNode(); node && (width < 0 || height < 0); node = node->parentNode()) {
        if (node->nodeType() != NodeType::Element) continue;
        auto it = s_containers.find(static_cast<const DOMElement*>(node));
        if (it == s_containers.end()) continue;
        if (width < 0 && it->second.inlineSize) width = static_cast<float>(it->second.width);
        if (height < 0 && it->second.block) height = static_cast<float>(it->second.height);
    }
}

void beginContainerReport() { s_reporting.clear(); }

void reportContainer(const DOMElement* element, const std::string& containerType, const std::string& containerName,
                     double contentWidth, double contentHeight) {
    std::string type = normalize(containerType);
    if (!element || (type != "size" && type != "inline-size")) return;
    ContainerInfo info;
    info.inlineSize = true;
    info.block = type == "size";
    info.width = std::max(0.0, contentWidth);
    info.height = std::max(0.0, contentHeight);
    std::string names = normalize(containerName);
    size_t i = 0;
    while (i < names.size()) {
        size_t end = names.find(' ', i);
        if (end == std::string::npos) end = names.size();
        std::string name = names.substr(i, end - i);
        if (!name.empty() && name != "none") info.names.push_back(name);
        i = end + 1;
    }
    s_reporting[element] = std::move(info);
}

bool endContainerReport() {
    if (s_reporting == s_containers) {
        s_containerChanges = 0;
        return false;
    }
    // A query that resizes its own container could flip back and forth:
    // after a few restyles in a row keep what the last one gave
    if (++s_containerChanges > 4) {
        s_containers.swap(s_reporting);
        s_containersSkipped = true;
        return false;
    }
    s_containers.swap(s_reporting);
    // After a skipped report the styles may be of older sizes than those compared
    if (s_containers.empty() || std::exchange(s_containersSkipped, false)) {
        noteDomMutation();
        return true;
    }
    // What is inside the containers that changed, came or went restyles
    const DOMElement* any = s_containers.begin()->first;
    auto changed = [any](const DOMElement* container) {
        // (one that went may be destroyed: only its address is recorded)
        StyleChange c;
        c.kind = StyleChange::Kind::Subtree;
        c.node = const_cast<DOMElement*>(container);
        noteStyleChange(any, std::move(c));
    };
    for (const auto& [element, info] : s_containers) {
        auto before = s_reporting.find(element);
        if (before == s_reporting.end() || !(before->second == info)) changed(element);
    }
    for (const auto& [element, info] : s_reporting)
        if (!s_containers.count(element)) changed(element);
    return true;
}

void clearContainers() {
    s_containers.clear();
    s_reporting.clear();
    s_containerChanges = 0;
    s_containersSkipped = false;
}

struct PageMediaState::State {
    MediaEnvironment env;
    std::unordered_map<const DOMElement*, ContainerInfo> containers, reporting;
    int containerChanges = 0;
    bool containersSkipped = false;
};

PageMediaState::PageMediaState() : state_(std::make_unique<State>()) { state_->env = s_env; }
PageMediaState::~PageMediaState() = default;

void PageMediaState::swap() {
    std::swap(state_->env, s_env);
    state_->containers.swap(s_containers);
    state_->reporting.swap(s_reporting);
    std::swap(state_->containerChanges, s_containerChanges);
    std::swap(state_->containersSkipped, s_containersSkipped);
}

MediaQueryList::~MediaQueryList() = default;

static void eraseExpired(std::vector<std::weak_ptr<MediaQueryList>>& lists) {
    std::erase_if(lists, [](const std::weak_ptr<MediaQueryList>& w) { return w.expired(); });
}

std::shared_ptr<MediaQueryList> MediaQueryList::parse(const std::string& text) {
    std::shared_ptr<MediaQueryList> list(new MediaQueryList());
    std::vector<std::string> parts;
    std::string trimmed = trim(text);
    if (!trimmed.empty()) parts = splitQueries(trimmed);
    for (const std::string& part : parts) {
        std::string query = normalize(part);
        list->text_ += (list->text_.empty() ? "" : ", ") + (query.empty() ? std::string("not all") : query);
        list->queries_.push_back(query.empty() ? nullptr : QueryParser(query).parseQuery());
    }
    std::lock_guard<std::mutex> lock(s_registryMutex);
    auto& lists = registry();
    if (lists.size() > 256 && lists.size() % 256 == 0) eraseExpired(lists);
    lists.push_back(list);
    return list;
}

size_t MediaQueryList::dropExpired() {
    std::lock_guard<std::mutex> lock(s_registryMutex);
    auto& lists = registry();
    eraseExpired(lists);
    lists.shrink_to_fit();
    return lists.size();
}

bool MediaQueryList::matches(const MediaEnvironment& env) const {
    if (queries_.empty()) return true;
    for (const auto& q : queries_) {
        if (q && matchNode(*q, env) == True) return true;
    }
    return false;
}

bool allMediaMatch(const std::vector<std::shared_ptr<const MediaQueryList>>& lists) {
    for (const auto& l : lists) {
        if (l && !l->matches()) return false;
    }
    return true;
}

}  // namespace Zepra::WebCore
