// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file css_engine.cpp
 * @brief CSSParser implementation and CSSEngine delegation layer
 *
 * NOTE: StyleResolver is implemented in style_resolver.cpp
 *       CSSCascade is implemented in css_cascade.cpp
 *       DO NOT add duplicate definitions here.
 */

#include "css/css_engine.hpp"
#include "css/css_supports.hpp"
#include "css/selector_parser.hpp"
#include "browser/style_change_log.hpp"
#include <algorithm>
#include "browser/dom.hpp"
#include <iostream>
#include <sstream>
#include <cctype>
#include <cstring>
#include <functional>
#include <unordered_set>

namespace Zepra::WebCore {

// ============================================================================
// CSSParser Implementation
// ============================================================================

void CSSParser::skipWhitespace() {
    while (pos_ < input_.length() && 
           (std::isspace(input_[pos_]) || input_[pos_] == '\0')) {
        pos_++;
    }
    skipComment();
}

void CSSParser::skipComment() {
    while (pos_ + 1 < input_.length() && input_[pos_] == '/' && input_[pos_+1] == '*') {
        pos_ += 2;
        while (pos_ + 1 < input_.length()) {
            if (input_[pos_] == '*' && input_[pos_+1] == '/') {
                pos_ += 2;
                break;
            }
            pos_++;
        }
        // Skip any whitespace after comment
        while (pos_ < input_.length() && std::isspace(input_[pos_])) pos_++;
    }
}

char CSSParser::peek() const {
    if (pos_ >= input_.length()) return '\0';
    return input_[pos_];
}

char CSSParser::consume() {
    if (pos_ >= input_.length()) return '\0';
    return input_[pos_++];
}

bool CSSParser::match(char c) {
    skipWhitespace();
    if (pos_ < input_.length() && input_[pos_] == c) {
        pos_++;
        return true;
    }
    return false;
}

bool CSSParser::eof() const {
    return pos_ >= input_.length();
}

std::string CSSParser::parseIdentifier() {
    std::string result;
    skipWhitespace();
    while (pos_ < input_.length() && 
           (std::isalnum(input_[pos_]) || input_[pos_] == '-' || 
            input_[pos_] == '_' || input_[pos_] == '\\')) {
        result += input_[pos_++];
    }
    return result;
}

std::string CSSParser::parseString() {
    std::string result;
    char quote = consume(); // ' or "
    while (!eof() && peek() != quote) {
        if (peek() == '\\') {
            consume();
            if (!eof()) result += consume();
        } else {
            result += consume();
        }
    }
    if (!eof()) consume(); // closing quote
    return result;
}

std::string CSSParser::parseUrl() {
    std::string result;
    skipWhitespace();
    if (peek() == '"' || peek() == '\'') {
        result = parseString();
    } else {
        while (!eof() && peek() != ')') {
            result += consume();
        }
    }
    return result;
}

std::string CSSParser::parseSelector_() {
    std::string selector;
    skipWhitespace();
    while (!eof() && peek() != '{') {
        if (peek() == '"' || peek() == '\'') { copyString(selector); continue; }
        if (peek() == '\\') selector += consume();
        if (!eof()) selector += consume();
    }
    while (!selector.empty() && std::isspace(static_cast<unsigned char>(selector.back()))) selector.pop_back();
    return selector;
}

// Adds the string that starts here to `out`, quotes and escapes as written.
// An unclosed one ends at its line (CSS Syntax 3 §4.3.5).
void CSSParser::copyString(std::string& out) {
    const char quote = consume();
    out += quote;
    while (!eof() && peek() != quote && peek() != '\n') {
        if (peek() == '\\') out += consume();
        if (!eof()) out += consume();
    }
    if (!eof() && peek() == quote) out += consume();
}

std::string CSSParser::parsePropertyValue() {
    std::string value;
    skipWhitespace();
    int depth = 0;
    while (!eof()) {
        char c = peek();
        if (c == ';' && depth <= 0) break;
        if (c == '}' && depth <= 0) break;
        if (c == '"' || c == '\'') { copyString(value); continue; }
        if (c == '\\') {
            value += consume();
            if (!eof()) value += consume();
            continue;
        }
        if (c == '(' || c == '{' || c == '[') depth++;
        if (c == ')' || c == '}' || c == ']') depth--;
        // An unquoted url() is one token: its quotes and brackets are text
        if (c == '(' && value.size() >= 3) {
            std::string fn = value.substr(value.size() - 3);
            for (char& ch : fn) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            value += consume();
            size_t at = pos_;
            while (at < input_.size() && std::isspace(static_cast<unsigned char>(input_[at]))) at++;
            if (fn == "url" && at < input_.size() && input_[at] != '"' && input_[at] != '\'') {
                while (!eof() && peek() != ')') value += consume();
            }
            continue;
        }
        value += consume();
    }
    // Trim trailing whitespace
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) {
        value.pop_back();
    }
    return value;
}

std::string CSSParser::parseDeclarationBlock() {
    std::string block;
    if (!match('{')) return block;
    int depth = 1;
    while (!eof() && depth > 0) {
        char c = peek();
        if (c == '{') depth++;
        if (c == '}') { depth--; if (depth == 0) { consume(); break; } }
        block += consume();
    }
    return block;
}

// One declaration, "name: value [!important]", and the ';' after it
void CSSParser::parseDeclaration(CSSStyleDeclaration* decl) {
    std::string property;
    while (!eof() && peek() != ':' && peek() != '}' && peek() != ';') property += consume();
    while (!property.empty() && std::isspace(static_cast<unsigned char>(property.back()))) property.pop_back();
    while (!property.empty() && std::isspace(static_cast<unsigned char>(property.front()))) property.erase(property.begin());

    // Property names are ASCII case-insensitive, a custom one's are not
    if (property.compare(0, 2, "--") != 0)
        for (char& c : property) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');

    if (property.empty() || !match(':')) {
        // Not a declaration: skip to the next one
        parsePropertyValue();
        if (peek() == ';') consume();
        return;
    }
    std::string value = parsePropertyValue();
    bool important = false;
    const bool custom = property.compare(0, 2, "--") == 0;
    bool stray = false;   // a '!' that is not !important's: invalid
    if (size_t bang = value.rfind('!'); bang != std::string::npos) {
        std::string word;
        for (size_t i = bang + 1; i < value.size(); i++) {
            if (!std::isspace(static_cast<unsigned char>(value[i])))
                word += static_cast<char>(std::tolower(static_cast<unsigned char>(value[i])));
        }
        if (word == "important") {
            important = true;
            value.resize(bang);
            while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) value.pop_back();
        }
        char quote = 0;
        int depth = 0;
        for (size_t i = 0; i < value.size() && !stray; i++) {
            const char c = value[i];
            if (quote) {
                if (c == '\\') i++;
                else if (c == quote) quote = 0;
            } else if (c == '"' || c == '\'') {
                quote = c;
            } else if (c == '(') {
                depth++;
            } else if (c == ')') {
                depth--;
            } else {
                stray = c == '!' && depth == 0;
            }
        }
    }
    // "--x:;" is a custom property with an empty value (CSS Variables 1 §2)
    if (value.empty() && custom) value = " ";
    // Keywords are ASCII case-insensitive ("display: FLEX"); the properties
    // whose single word may be the author's own name keep it as written
    // (as does a dashed one: "--myName")
    if (!custom && value.compare(0, 2, "--") != 0 && std::any_of(value.begin(), value.end(), [](char c) { return c >= 'A' && c <= 'Z'; }) &&
        std::all_of(value.begin(), value.end(), [](char c) { return std::isalpha(static_cast<unsigned char>(c)) || c == '-'; })) {
        static const std::unordered_set<std::string> named = {
            "animation", "animation-name", "container", "container-name", "content", "counter-increment", "counter-reset",
            "counter-set", "font", "font-family", "grid-area", "grid-column", "grid-column-end", "grid-column-start",
            "grid-row", "grid-row-end", "grid-row-start", "list-style", "list-style-type", "page", "transition",
            "transition-property", "view-transition-name", "will-change",
        };
        if (!named.count(property))
            for (char& c : value) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    // An invalid declaration is dropped at parse time (CSS Syntax 3 §5.4.6)
    if (!value.empty() && !stray && (custom || descriptors_ || cssValueValid(property, value, quirks_))) {
        // The last one of a property counts, in its place, unless an earlier
        // one in the block is !important and it is not
        const bool declared = !decl->getPropertyValue(property).empty();
        if (declared && !important && !decl->getPropertyPriority(property).empty()) {
            if (peek() == ';') consume();
            return;
        }
        if (declared) decl->removeProperty(property);
        decl->setProperty(property, value, important ? "important" : "");
    }
    if (peek() == ';') consume();
}

void CSSParser::parseDeclarations(CSSStyleDeclaration* decl) {
    if (!decl) return;
    skipWhitespace();
    while (!eof() && peek() != '}') {
        if (peek() == ';') consume();
        else parseDeclaration(decl);
        skipWhitespace();
    }
}

// Whether what comes next in a style rule is a nested rule rather than a
// declaration: a '{' before the ';' or '}' that would end one
bool CSSParser::atNestedRule() const {
    if (input_.compare(pos_, 2, "--") == 0) return false;  // --x: { ... } is a value
    int depth = 0;
    for (size_t i = pos_; i < input_.size(); i++) {
        char c = input_[i];
        if (c == '\\') { i++; continue; }
        if (c == '"' || c == '\'') {
            for (i++; i < input_.size() && input_[i] != c && input_[i] != '\n'; i++)
                if (input_[i] == '\\') i++;
            continue;
        }
        if (c == '(' || c == '[') depth++;
        else if (c == ')' || c == ']') depth--;
        else if (depth > 0) continue;
        else if (c == '{') return true;
        else if (c == ';' || c == '}') return false;
    }
    return false;
}

std::unique_ptr<CSSStyleRule> CSSParser::newStyleRule(const std::string& selector) {
    auto rule = std::make_unique<CSSStyleRule>();
    rule->setSelectorText(selector);
    return rule;
}

// The body of a style rule, after its '{'. Nested rules (CSS Nesting 1) are
// added to the sheet with their selectors resolved, in source order: the
// declarations after one make a rule of their own.
void CSSParser::parseStyleBlock(CSSStyleSheet* sheet, const std::string& selector, bool emitEmpty) {
    auto rule = newStyleRule(selector);
    auto flush = [&] {
        if (rule->style()->length() > 0 || emitEmpty) addRule(sheet, std::move(rule));
        rule = newStyleRule(selector);
        emitEmpty = false;
    };
    if (++nestingDepth_ > 64) {
        // Not a page's nesting: skip the block
        --nestingDepth_;
        pos_--;
        skipInvalidRule();
        return;
    }
    for (;;) {
        skipWhitespace();
        if (eof()) break;
        if (peek() == '}') { consume(); break; }
        if (peek() == ';') { consume(); continue; }
        if (peek() == '@') {
            flush();
            consume();
            parseAtRule(sheet, &selector);
            continue;
        }
        if (!atNestedRule()) {
            parseDeclaration(rule->style());
            continue;
        }
        std::string nested = resolveNestedSelector(parseSelector_(), selector);
        if (nested.empty()) {
            skipInvalidRule();
            continue;
        }
        flush();
        consume();  // '{'
        parseStyleBlock(sheet, nested, true);
    }
    --nestingDepth_;
    flush();
}

// Adds a rule with the conditions of the blocks it sits in
void CSSParser::addRule(CSSStyleSheet* sheet, std::unique_ptr<CSSRule> rule) {
    if (!rule || !sheet->cssRules()) return;
    if (auto* style = dynamic_cast<CSSStyleRule*>(rule.get())) {
        if (!layerPath_.empty()) style->setLayer(layerPath_);
        if (!containerStack_.empty()) style->setContainers(containerStack_);
        if (!mediaStack_.empty()) style->setMedia(mediaStack_);
        if (!scopeStack_.empty()) style->setScopes(scopeStack_);
    } else if (auto* font = dynamic_cast<CSSFontFaceRule*>(rule.get())) {
        if (!mediaStack_.empty()) font->setMedia(mediaStack_);
    }
    sheet->cssRules()->add(std::move(rule));
}

std::unique_ptr<CSSFontFaceRule> CSSParser::parseFontFaceRule() {
    auto rule = std::make_unique<CSSFontFaceRule>();
    while (!eof() && peek() != '{' && peek() != ';') consume();  // @font-face has no prelude
    if (peek() == ';') {
        consume();
        return nullptr;
    }
    if (!match('{')) return nullptr;
    descriptors_ = true;
    parseDeclarations(rule->style());
    descriptors_ = false;
    if (peek() == '}') consume();
    rule->updateDescriptors();
    return rule;
}

// @keyframes <name> { <keyframe-selector># { <declarations> } ... }
// (CSS Animations 1 §3). The name is an identifier or a string; a keyframe
// whose selector is invalid is dropped when the keyframes are used.
std::unique_ptr<CSSKeyframesRule> CSSParser::parseKeyframesRule() {
    auto rule = std::make_unique<CSSKeyframesRule>();
    std::string name;
    while (!eof() && peek() != '{' && peek() != ';') name += consume();
    size_t a = name.find_first_not_of(" \t\r\n\f"), b = name.find_last_not_of(" \t\r\n\f");
    name = a == std::string::npos ? "" : name.substr(a, b - a + 1);
    if (name.size() >= 2 && (name.front() == '"' || name.front() == '\'') && name.back() == name.front())
        name = name.substr(1, name.size() - 2);
    rule->setName(name);
    if (!match('{')) {
        if (peek() == ';') consume();
        return rule;
    }
    while (!eof()) {
        skipWhitespace();
        if (eof()) break;
        if (peek() == '}') {
            consume();
            break;
        }
        std::string selector;
        while (!eof() && peek() != '{' && peek() != '}') selector += consume();
        if (!match('{')) continue;   // a stray '}' ends the rule on the next turn
        // The keyframe's declarations, up to its matching '}' (strings and
        // nested blocks such as a var() fallback are stepped over whole)
        std::string body;
        int depth = 1;
        while (!eof()) {
            char c = peek();
            if (c == '"' || c == '\'') {
                body += consume();
                while (!eof() && peek() != c) {
                    if (peek() == '\\') body += consume();
                    if (!eof()) body += consume();
                }
                if (!eof()) body += consume();
                continue;
            }
            if (c == '{') depth++;
            if (c == '}' && --depth == 0) {
                consume();
                break;
            }
            body += consume();
        }
        auto frame = std::make_unique<CSSKeyframeRule>();
        frame->setKeyText(selector);
        CSSParser declarations;
        frame->setStyle(declarations.parseInlineStyle(body));
        rule->cssRules()->add(std::move(frame));
    }
    return rule;
}

// @import url("x") [layer | layer(name)] [supports(cond)] [media queries];
// The stylesheet is fetched by CSSEngine::addStyleSheet()
std::unique_ptr<CSSImportRule> CSSParser::parseImportRule() {
    std::string prelude;
    int parens = 0;
    while (!eof() && !(peek() == ';' && parens == 0)) {
        char c = consume();
        if (c == '"' || c == '\'') {
            prelude += c;
            while (!eof() && peek() != c && peek() != '\n') {
                if (peek() == '\\') prelude += consume();
                if (!eof()) prelude += consume();
            }
            if (!eof() && peek() == c) prelude += consume();
            continue;
        }
        if (c == '(') parens++;
        else if (c == ')' && parens > 0) parens--;
        else if (c == '{' && parens == 0) {
            // Not an @import statement: drop it with its block
            pos_--;
            skipInvalidRule();
            return nullptr;
        }
        prelude += c;
    }
    if (peek() == ';') consume();

    auto ws = [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; };
    size_t i = 0;
    auto skipWs = [&]() { while (i < prelude.size() && ws(prelude[i])) i++; };
    auto readString = [&](std::string& out) {
        char q = prelude[i++];
        while (i < prelude.size() && prelude[i] != q) {
            if (prelude[i] == '\\' && i + 1 < prelude.size()) i++;
            out += prelude[i++];
        }
        if (i < prelude.size()) i++;
    };
    auto startsWithWord = [&](const char* w) {
        size_t n = std::strlen(w);
        if (i + n > prelude.size()) return false;
        for (size_t k = 0; k < n; k++) {
            if (std::tolower(static_cast<unsigned char>(prelude[i + k])) != w[k]) return false;
        }
        return true;
    };
    // Index past the ")" matching the "(" at j
    auto closeParen = [&](size_t j) {
        int depth = 0;
        for (; j < prelude.size(); j++) {
            if (prelude[j] == '(') depth++;
            else if (prelude[j] == ')' && --depth == 0) return j + 1;
        }
        return prelude.size();
    };

    skipWs();
    std::string href;
    if (i < prelude.size() && (prelude[i] == '"' || prelude[i] == '\'')) {
        readString(href);
    } else if (startsWithWord("url(")) {
        i += 4;
        skipWs();
        if (i < prelude.size() && (prelude[i] == '"' || prelude[i] == '\'')) {
            readString(href);
            skipWs();
            if (i < prelude.size() && prelude[i] == ')') i++;
        } else {
            while (i < prelude.size() && prelude[i] != ')') href += prelude[i++];
            if (i < prelude.size()) i++;
            while (!href.empty() && ws(href.back())) href.pop_back();
        }
    } else {
        return nullptr;  // no URL: invalid
    }
    if (href.empty()) return nullptr;

    auto rule = std::make_unique<CSSImportRule>();
    rule->setHref(href);
    skipWs();
    if (startsWithWord("layer(")) {
        i = closeParen(i + 5);
    } else if (startsWithWord("layer") && (i + 5 == prelude.size() || ws(prelude[i + 5]))) {
        i += 5;
    }
    skipWs();
    if (startsWithWord("supports(")) {
        size_t end = closeParen(i + 8);
        rule->setSupportsCondition(prelude.substr(i + 9, end > i + 10 ? end - i - 10 : 0));
        i = end;
    }
    skipWs();
    std::string media = prelude.substr(i);
    while (!media.empty() && ws(media.back())) media.pop_back();
    rule->setMediaText(media);
    return rule;
}

// Comments removed, outside strings and url(): they separate tokens but mean
// nothing else (CSS Syntax 3 §4.3.2)
std::string CSSParser::withoutComments(const std::string& css) {
    if (css.find("/*") == std::string::npos) return css;
    auto word = [](char c) {
        unsigned char u = static_cast<unsigned char>(c);
        return std::isalnum(u) || c == '-' || c == '_' || c == '%' || c == '#' || u >= 0x80;
    };
    std::string out;
    out.reserve(css.size());
    for (size_t i = 0; i < css.size();) {
        char c = css[i];
        if (c == '"' || c == '\'') {
            size_t end = i + 1;
            while (end < css.size() && css[end] != c && css[end] != '\n') end += css[end] == '\\' ? 2 : 1;
            end = std::min(end + 1, css.size());
            out.append(css, i, end - i);
            i = end;
        } else if (c == '\\' && i + 1 < css.size()) {
            out.append(css, i, 2);
            i += 2;
        } else if (c == '/' && i + 1 < css.size() && css[i + 1] == '*') {
            size_t end = css.find("*/", i + 2);
            i = end == std::string::npos ? css.size() : end + 2;
            if (!out.empty() && i < css.size() && word(out.back()) && word(css[i])) out += ' ';
        } else if (c == '(' && out.size() >= 3 && (out.compare(out.size() - 3, 3, "url") == 0 || out.compare(out.size() - 3, 3, "URL") == 0)) {
            // url(https://a/*/b) has no comment in it
            size_t at = i + 1;
            while (at < css.size() && std::isspace(static_cast<unsigned char>(css[at]))) at++;
            if (at < css.size() && css[at] != '"' && css[at] != '\'') {
                size_t end = css.find(')', at);
                if (end == std::string::npos) end = css.size();
                out.append(css, i, end - i);
                i = end;
            } else {
                out += c;
                i++;
            }
        } else {
            out += c;
            i++;
        }
    }
    return out;
}

std::unique_ptr<CSSStyleSheet> CSSParser::parse(const std::string& css) {
    input_ = withoutComments(css);
    pos_ = 0;
    
    mediaStack_.clear();
    containerStack_.clear();
    scopeStack_.clear();
    nestingDepth_ = 0;
    sawRule_ = false;
    layerPath_.clear();
    anonymousLayers_ = 0;
    auto sheet = std::make_unique<CSSStyleSheet>();
    parseRulesInto(sheet.get(), 0);
    return sheet;
}

// The text of an at-rule up to its '{' or ';', trimmed
std::string CSSParser::parsePrelude() {
    std::string prelude;
    while (!eof() && peek() != '{' && peek() != ';' && peek() != '}') {
        if (peek() == '"' || peek() == '\'') copyString(prelude);
        else prelude += consume();
    }
    size_t a = prelude.find_first_not_of(" \t\r\n\f"), b = prelude.find_last_not_of(" \t\r\n\f");
    return a == std::string::npos ? "" : prelude.substr(a, b - a + 1);
}

// The rules of an at-rule's block, after its '{': the sheet's own, or, in a
// style rule (`parent`), that rule's declarations and nested rules
void CSSParser::parseGroupBlock(CSSStyleSheet* sheet, const std::string* parent, int depth) {
    if (parent) parseStyleBlock(sheet, *parent, false);
    else parseRulesInto(sheet, depth + 1);
}

// An at-rule, after its '@'. The grouping ones wrap the rules in them; one
// the engine does not know is skipped with its block.
void CSSParser::parseAtRule(CSSStyleSheet* sheet, const std::string* parent, int depth) {
    const size_t start = pos_;
    std::string word = parseIdentifier();
    for (char& ch : word) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));  // at-keywords ignore case

    if (!parent) {
        if (word == "import") {
            // Only valid before every other rule of the sheet (@charset and
            // @layer statements aside)
            auto rule = parseImportRule();
            if (rule && depth == 0 && !sawRule_) addRule(sheet, std::move(rule));
            return;
        }
        if (word == "property") { parsePropertyRule(sheet); return; }
        if (word == "font-face") { sawRule_ = true; addRule(sheet, parseFontFaceRule()); return; }
        if (word == "keyframes" || word == "-webkit-keyframes") {
            sawRule_ = true;
            addRule(sheet, parseKeyframesRule());
            return;
        }
    }
    if (word == "charset") {
        parsePrelude();
        if (peek() == ';') consume();
        return;
    }

    const std::string prelude = parsePrelude();
    if (peek() != '{') {
        // A statement. "@layer a, b;" fixes the order of those layers
        if (word == "layer") {
            for (const std::string& name : splitSelectorText(prelude))
                if (!name.empty()) sheet->declareLayer(layerPath_.empty() ? name : layerPath_ + "." + name);
        }
        if (peek() == ';') consume();
        return;
    }
    if (!parent) sawRule_ = true;

    if (word == "media") {
        // Its rules are kept (in source order) with the query list, which
        // the cascade matches against the viewport
        consume();
        mediaStack_.push_back(MediaQueryList::parse(prelude));
        parseGroupBlock(sheet, parent, depth);
        mediaStack_.pop_back();
    } else if (word == "container") {
        // ... matched against the element's containers
        consume();
        containerStack_.push_back(ContainerQuery::parse(prelude));  // null: never applies
        parseGroupBlock(sheet, parent, depth);
        containerStack_.pop_back();
    } else if (word == "layer") {
        // The block's rules go in a layer (CSS Cascade 5 §6.4). Names nest
        // as a dotted path under the enclosing layer.
        consume();
        std::string name = prelude.empty() ? "\x01" "anonymous" + std::to_string(++anonymousLayers_) : prelude;
        std::string saved = layerPath_;
        layerPath_ = saved.empty() ? name : saved + "." + name;
        sheet->declareLayer(layerPath_);
        parseGroupBlock(sheet, parent, depth);
        layerPath_ = saved;
    } else if (word == "supports") {
        if (!cssSupportsCondition(prelude)) {
            skipInvalidRule();
            return;
        }
        consume();
        parseGroupBlock(sheet, parent, depth);
    } else if (word == "scope") {
        // "(start) [to (end)]"; nested in a style rule, & is that rule
        StyleScope scope;
        size_t open = prelude.find('(');
        auto argument = [&](size_t at) {
            int level = 0;
            for (size_t i = at; i < prelude.size(); i++) {
                if (prelude[i] == '(') level++;
                else if (prelude[i] == ')' && --level == 0) return prelude.substr(at + 1, i - at - 1);
            }
            return std::string();
        };
        size_t to = std::string::npos;
        if (open == 0) {
            scope.start = argument(0);
            to = prelude.find("to", scope.start.size() + 2);
        } else if (prelude.compare(0, 2, "to") == 0) {
            to = 0;
        }
        if (to != std::string::npos) {
            size_t limit = prelude.find('(', to);
            if (limit != std::string::npos) scope.end = argument(limit);
        }
        consume();
        scopeStack_.push_back(scope);
        // :scope and & in it stand for the scope's root
        const std::string root = scope.start.empty() ? ":root" : ":where(" + scope.start + ")";
        parseScopeBlock(sheet, root);
        scopeStack_.pop_back();
    } else {
        // @starting-style, @page, @counter-style, @font-feature-values and
        // whatever comes next (a build tool's own at-rule left in the sheet,
        // "@theme { --x: 1 }"): no effect here, block and all. An unknown
        // at-rule's block is not a list of rules (CSS Syntax 3 §5.4.2)
        (void)start;
        skipInvalidRule();
    }
}

// The rules of an @scope block: like a sheet's, with :scope (and &) read as
// the scope's root
void CSSParser::parseScopeBlock(CSSStyleSheet* sheet, const std::string& root) {
    for (;;) {
        skipWhitespace();
        if (eof()) return;
        if (peek() == '}') { consume(); return; }
        if (peek() == '@') { consume(); parseAtRule(sheet, nullptr, 1); continue; }
        std::string selector = parseSelector_();
        if (peek() != '{') return;
        for (const char* name : {":scope", "&"}) {
            for (size_t at = selector.find(name); at != std::string::npos; at = selector.find(name, at + root.size()))
                selector.replace(at, std::strlen(name), root);
        }
        consume();
        parseStyleBlock(sheet, selector, true);
    }
}

// Rules up to the '}' of the block they are in (depth > 0) or the end
void CSSParser::parseRulesInto(CSSStyleSheet* sheet, int depth) {
    while (!eof()) {
        skipWhitespace();
        if (eof()) break;
        if (peek() == '}') {
            consume();
            if (depth > 0) return;
            continue;   // a stray one
        }
        if (input_.compare(pos_, 4, "<!--") == 0) { pos_ += 4; continue; }
        if (input_.compare(pos_, 3, "-->") == 0) { pos_ += 3; continue; }
        if (peek() == '@') {
            consume();
            parseAtRule(sheet, nullptr, depth);
            continue;
        }
        // A style rule. One without a selector is stepped over, block and all
        std::string selector = parseSelector_();
        if (peek() != '{') break;
        if (selector.empty()) {
            skipInvalidRule();
            continue;
        }
        sawRule_ = true;
        consume();
        parseStyleBlock(sheet, selector, true);
    }
}

// @property --name { syntax: "<length>"; inherits: false; initial-value: 0px; }
// (CSS Properties and Values API 1, 3). An invalid rule is ignored.
void CSSParser::parsePropertyRule(CSSStyleSheet* sheet) {
    std::string name;
    while (!eof() && peek() != '{' && peek() != ';') name += consume();
    if (peek() == ';') { consume(); return; }
    if (!match('{')) return;
    CSSStyleDeclaration descriptors;
    parseDeclarations(&descriptors);
    if (peek() == '}') consume();

    auto trimmed = [](std::string v) {
        size_t b = v.find_first_not_of(" \t\r\n"), e = v.find_last_not_of(" \t\r\n");
        return b == std::string::npos ? std::string() : v.substr(b, e - b + 1);
    };
    name = trimmed(name);
    if (!isCustomPropertyName(name) || !sheet) return;
    std::string syntax = trimmed(descriptors.getPropertyValue("syntax"));
    if (syntax.size() >= 2 && (syntax.front() == '"' || syntax.front() == '\'') && syntax.back() == syntax.front()) {
        syntax = trimmed(syntax.substr(1, syntax.size() - 2));
    } else {
        syntax.clear();  // the syntax descriptor is a string
    }
    std::string inherits = descriptors.getPropertyValue("inherits");
    for (char& c : inherits) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    inherits = trimmed(inherits);
    if (syntax.empty() || (inherits != "true" && inherits != "false")) return;

    RegisteredCustomProperty reg;
    reg.syntax = syntax;
    reg.inherits = inherits == "true";
    for (size_t i = 0; i < descriptors.length(); i++) {
        if (descriptors.item(i) == "initial-value") {
            reg.hasInitialValue = true;
            reg.initialValue = trimmed(descriptors.getPropertyValue("initial-value"));
        }
    }
    // Anything but the universal syntax needs a computationally independent initial value
    if (syntax != "*" && (!reg.hasInitialValue || containsVarFunction(reg.initialValue))) return;
    sheet->addPropertyRegistration(name, std::move(reg));
}

// Error recovery for an unreadable rule (CSS Syntax 3, "consume a qualified rule"):
// drop everything up to and including its {}-block, or one character if there is none
void CSSParser::skipInvalidRule() {
    if (eof()) return;
    if (peek() != '{') {
        consume();
        return;
    }
    int depth = 0;
    std::string ignored;
    while (!eof()) {
        if (peek() == '"' || peek() == '\'') { copyString(ignored); continue; }
        char c = consume();
        if (c == '{') depth++;
        else if (c == '}' && --depth == 0) return;
    }
}

std::unique_ptr<CSSStyleDeclaration> CSSParser::parseInlineStyle(const std::string& style) {
    input_ = withoutComments(style);
    pos_ = 0;
    
    auto decl = std::make_unique<CSSStyleDeclaration>();
    parseDeclarations(decl.get());
    
    return decl;
}

std::unique_ptr<MediaList> CSSParser::parseMediaQuery(const std::string& query) {
    return std::make_unique<MediaList>();
}

// ============================================================================
// CSSEngine — Delegates to StyleResolver and CSSParser
// ============================================================================

CSSEngine::CSSEngine() {}
CSSEngine::~CSSEngine() {
    if (document_) trackStyleChanges(document_, false);
}

void CSSEngine::initialize(DOMDocument* doc) {
    if (document_ && document_ != doc) trackStyleChanges(document_, false);
    document_ = doc;
    styledOnce_ = false;
    trackStyleChanges(document_, true);
    // StyleResolver constructor already adds user-agent stylesheet
}

void CSSEngine::noteStyleAttributeSelectors(const std::string& css) {
    // ":before" also finds "::before" (and ":after" "::after")
    usesGeneratedContent_ = usesGeneratedContent_ || css.find(":before") != std::string::npos ||
                            css.find(":after") != std::string::npos;
    usesMarkers_ = usesMarkers_ || css.find("::marker") != std::string::npos;
    if (usesStyleAttribute_) return;
    // "[style", any case, with white space allowed after the bracket
    for (size_t i = css.find('['); i != std::string::npos; i = css.find('[', i + 1)) {
        size_t j = i + 1;
        while (j < css.size() && std::isspace(static_cast<unsigned char>(css[j]))) j++;
        if (css.size() - j >= 5 && std::tolower(static_cast<unsigned char>(css[j])) == 's' &&
            std::tolower(static_cast<unsigned char>(css[j + 1])) == 't' &&
            std::tolower(static_cast<unsigned char>(css[j + 2])) == 'y' &&
            std::tolower(static_cast<unsigned char>(css[j + 3])) == 'l' &&
            std::tolower(static_cast<unsigned char>(css[j + 4])) == 'e') {
            usesStyleAttribute_ = true;
            return;
        }
    }
}

void CSSEngine::addStyleSheet(const std::string& css, StyleOrigin origin, const std::string& href,
                              const std::string& media) {
    usesHover_  = usesHover_  || css.find(":hover") != std::string::npos;
    usesActive_ = usesActive_ || css.find(":active") != std::string::npos;
    // (the browser's own sheet has only the ring of :focus-visible, which the
    // browser restyles for when one comes or goes)
    usesFocus_  = usesFocus_  || (origin != StyleOrigin::UserAgent && css.find(":focus") != std::string::npos);
    std::vector<std::string> chain;
    if (!href.empty()) chain.push_back(href);
    std::vector<std::shared_ptr<const MediaQueryList>> lists;
    if (media.find_first_not_of(" \t\n\r\f") != std::string::npos) lists.push_back(MediaQueryList::parse(media));
    addSheetWithImports(css, origin, href, lists, chain);
}

void CSSEngine::addSheetWithImports(const std::string& css, StyleOrigin origin, const std::string& href,
                                    const std::vector<std::shared_ptr<const MediaQueryList>>& media,
                                    std::vector<std::string>& chain) {
    // Deep enough for real sites (WordPress themes import two or three levels)
    constexpr size_t kMaxImportDepth = 16;
    noteStyleAttributeSelectors(css);
    parser_.setQuirks(!document_ || document_->quirksMode());
    std::shared_ptr<CSSStyleSheet> sheet = parser_.parse(css);
    if (!sheet) return;
    sheet->setHref(href);
    if (CSSRuleList* rules = sheet->cssRules(); rules && !href.empty()) {
        // Relative URLs are of the sheet, not of the page (CSS Values 4 §4.5.2)
        const auto base = std::make_shared<const std::string>(href);
        for (size_t i = 0; i < rules->length(); i++)
            if (auto* rule = dynamic_cast<CSSStyleRule*>(rules->item(i)); rule && rule->style()) rule->style()->setUrlBase(base);
    }

    // The imported sheets come first in the cascade, in order, as if their
    // rules were written where the @import is
    if (CSSRuleList* rules = sheet->cssRules(); rules && importFetcher_ && chain.size() < kMaxImportDepth) {
        for (size_t i = 0; i < rules->length(); i++) {
            auto* import = dynamic_cast<CSSImportRule*>(rules->item(i));
            if (!import) continue;
            if (!import->supportsCondition().empty() && !supportsCondition(import->supportsCondition())) continue;
            std::string url, text;
            if (!importFetcher_(import->href(), href.empty() ? baseUrl_ : href, url, text)) continue;
            if (std::find(chain.begin(), chain.end(), url) != chain.end()) continue;  // a cycle
            auto lists = media;
            if (!import->mediaText().empty()) lists.push_back(MediaQueryList::parse(import->mediaText()));
            chain.push_back(url);
            addSheetWithImports(text, origin, url, lists, chain);
            chain.pop_back();
        }
    }

    // The @import's media queries apply to every rule of the imported sheet
    if (!media.empty() && sheet->cssRules()) {
        for (size_t i = 0; i < sheet->cssRules()->length(); i++) {
            if (auto* rule = dynamic_cast<CSSStyleRule*>(sheet->cssRules()->item(i))) {
                auto lists = media;
                lists.insert(lists.end(), rule->media().begin(), rule->media().end());
                rule->setMedia(lists);
            } else if (auto* fontRule = dynamic_cast<CSSFontFaceRule*>(sheet->cssRules()->item(i))) {
                auto lists = media;
                lists.insert(lists.end(), fontRule->media().begin(), fontRule->media().end());
                fontRule->setMedia(lists);
            }
        }
    }
    resolver_.addStyleSheet(std::move(sheet), origin);
}

std::vector<CSSEngine::WebFontFace> CSSEngine::fontFaces() const {
    std::vector<WebFontFace> faces;
    for (const auto& entry : resolver_.styleSheets()) {
        CSSRuleList* rules = entry.sheet ? entry.sheet->cssRules() : nullptr;
        if (!rules) continue;
        std::string base = entry.sheet->href().empty() ? baseUrl_ : entry.sheet->href();
        for (size_t i = 0; i < rules->length(); i++) {
            auto* rule = dynamic_cast<CSSFontFaceRule*>(rules->item(i));
            if (!rule || !rule->valid() || !rule->mediaMatches()) continue;
            faces.push_back({rule->descriptors(), base, entry.origin});
        }
    }
    return faces;
}

void CSSEngine::addStyleSheetFromUrl(const std::string& url, StyleOrigin origin) {
    // Network fetch would go here — for now log
    std::cout << "[CSSEngine] External stylesheet: " << url << " (fetch not connected)" << std::endl;
}

void CSSEngine::syncShadowStyles(DOMDocument* document) {
    if (!document || (!shadowRootsExist() && !resolver_.hasShadowStyleSheets())) return;
    std::vector<std::pair<const DOMShadowRoot*, std::vector<std::shared_ptr<CSSStyleSheet>>>> scopes;
    std::unordered_set<std::string> used;
    auto sheetOf = [&](const std::string& css) {
        auto& sheet = shadowSheetCache_[css];
        if (!sheet) {
            noteStyleAttributeSelectors(css);
            parser_.setQuirks(document->quirksMode());
            sheet = parser_.parse(css);
        }
        used.insert(css);
        return sheet;
    };
    // Adopted sheets by their shared text: it is hashed once, not per root
    std::unordered_map<const std::string*, std::shared_ptr<CSSStyleSheet>> adopted;
    // The <style> elements of one shadow tree, in tree order (not those of
    // shadow trees nested in it, nor of template contents)
    std::function<void(const DOMNode*, std::vector<std::shared_ptr<CSSStyleSheet>>&)> collectStyles =
        [&](const DOMNode* node, std::vector<std::shared_ptr<CSSStyleSheet>>& sheets) {
            for (const auto& child : node->childNodes()) {
                if (child->nodeType() != NodeType::Element) continue;
                auto* el = static_cast<const DOMElement*>(child.get());
                if (el->tagName() == "style") {
                    if (auto sheet = sheetOf(el->textContent())) sheets.push_back(std::move(sheet));
                    continue;
                }
                collectStyles(el, sheets);
            }
        };
    std::function<void(const DOMNode*)> findTrees = [&](const DOMNode* node) {
        for (const auto& child : node->childNodes()) {
            if (child->nodeType() != NodeType::Element) continue;
            auto* el = static_cast<const DOMElement*>(child.get());
            if (const DOMShadowRoot* shadow = el->shadowRoot()) {
                std::vector<std::shared_ptr<CSSStyleSheet>> sheets;
                collectStyles(shadow, sheets);
                for (const auto& css : shadow->adoptedStyles()) {
                    auto [it, first] = adopted.try_emplace(css.get());
                    if (first) it->second = sheetOf(*css);
                    if (it->second) sheets.push_back(it->second);
                }
                if (!sheets.empty()) scopes.push_back({shadow, std::move(sheets)});
                findTrees(shadow);
            }
            findTrees(el);
        }
    };
    findTrees(document);
    // Forget sheets no tree uses any more
    for (auto it = shadowSheetCache_.begin(); it != shadowSheetCache_.end();) {
        it = used.count(it->first) ? std::next(it) : shadowSheetCache_.erase(it);
    }
    resolver_.setShadowStyleSheets(std::move(scopes));
}

void CSSEngine::computeStyles() {
    if (!document_) return;
    applyStyleInvalidations();
}

const CSSComputedStyle* CSSEngine::getComputedStyle(DOMElement* element) {
    return resolver_.getComputedStyle(element);
}

void CSSEngine::invalidate(DOMElement* element) {
    if (element) {
        resolver_.invalidateElement(element);
    } else {
        resolver_.invalidateAll();
    }
}

bool CSSEngine::supports(const std::string& property, const std::string& value) {
    return cssSupportsDeclaration(property, value);
}

bool CSSEngine::supportsCondition(const std::string& condition) {
    return cssSupportsCondition(condition);
}

std::string CSSEngine::escape(const std::string& ident) {
    return ident;
}

bool CSSEngine::supportsPropertySyntax(const std::string& syntax) {
    return true;
}

} // namespace Zepra::WebCore
