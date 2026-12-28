// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file selector_parser.cpp
 * @brief Selector parsing, validity and specificity (see selector_parser.hpp)
 */

#include "css/selector_parser.hpp"

#include <algorithm>
#include <cctype>
#include <sstream>
#include <unordered_set>

namespace Zepra::WebCore {

namespace {

bool isSpace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }

bool isNameChar(char c) {
    unsigned char u = static_cast<unsigned char>(c);
    return std::isalnum(u) || c == '-' || c == '_' || u >= 0x80;
}

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trimmed(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && isSpace(s[a])) a++;
    // (a space after a hex escape belongs to the escape, but ends it as well)
    while (b > a && isSpace(s[b - 1]) && !(b >= 2 && s[b - 2] == '\\')) b--;
    return s.substr(a, b - a);
}

void appendUtf8(std::string& out, unsigned long cp) {
    if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD;
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

// The escape at s[i] == '\\' (CSS Syntax 3 §4.3.7); i moves past it
void readEscape(const std::string& s, size_t& i, std::string& out) {
    i++;
    if (i >= s.size()) return;
    if (!std::isxdigit(static_cast<unsigned char>(s[i]))) {
        out += s[i++];
        return;
    }
    unsigned long cp = 0;
    for (int digits = 0; digits < 6 && i < s.size() && std::isxdigit(static_cast<unsigned char>(s[i])); digits++, i++) {
        char c = static_cast<char>(std::tolower(static_cast<unsigned char>(s[i])));
        cp = cp * 16 + static_cast<unsigned long>(c <= '9' ? c - '0' : c - 'a' + 10);
    }
    if (i < s.size() && isSpace(s[i])) i++;
    appendUtf8(out, cp);
}

// Past the bracket, parenthesis or string that opens at s[i]
size_t skipBlock(const std::string& s, size_t i) {
    const char open = s[i];
    if (open == '"' || open == '\'') {
        for (i++; i < s.size() && s[i] != open; i++)
            if (s[i] == '\\') i++;
        return std::min(i + 1, s.size());
    }
    int depth = 0;
    while (i < s.size()) {
        char c = s[i];
        if (c == '\\') { i += 2; continue; }
        if (c == '"' || c == '\'') { i = skipBlock(s, i); continue; }
        if (c == '(' || c == '[') depth++;
        else if ((c == ')' || c == ']') && --depth == 0) return i + 1;
        i++;
    }
    return s.size();
}

// An+B (CSS Syntax 3 §6.2): "odd", "even", "7", "2n", "-n+3", "+ n - 1"
bool parseAnPlusB(const std::string& text, int& a, int& b) {
    std::string t;
    for (char c : text)
        if (!isSpace(c)) t += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (t == "odd") { a = 2; b = 1; return true; }
    if (t == "even") { a = 2; b = 0; return true; }
    auto integer = [](const std::string& s, int& out) {
        size_t i = !s.empty() && (s[0] == '+' || s[0] == '-') ? 1 : 0;
        if (i >= s.size() || s.size() - i > 9) return false;
        for (size_t j = i; j < s.size(); j++)
            if (!std::isdigit(static_cast<unsigned char>(s[j]))) return false;
        out = std::stoi(s);
        return true;
    };
    size_t n = t.find('n');
    if (n == std::string::npos) { a = 0; return integer(t, b); }
    std::string coefficient = t.substr(0, n), rest = t.substr(n + 1);
    if (coefficient.empty() || coefficient == "+") a = 1;
    else if (coefficient == "-") a = -1;
    else if (!integer(coefficient, a)) return false;
    if (rest.empty()) { b = 0; return true; }
    return (rest[0] == '+' || rest[0] == '-') && integer(rest, b);
}

// Pseudo-classes this engine knows. Any other name makes its selector
// invalid, as in every browser (Selectors 4 §3.9): Tailwind's preflight
// ":-moz-focusring{outline:auto}" must not style anything here.
bool knownPseudoClass(const std::string& name) {
    static const std::unordered_set<std::string> known = {
        "active", "any-link", "autofill", "blank", "buffering", "checked", "current", "default", "defined", "dir",
        "disabled", "empty", "enabled", "first-child", "first-of-type", "focus", "focus-visible", "focus-within",
        "fullscreen", "future", "has", "host", "host-context", "hover", "in-range", "indeterminate", "invalid", "is",
        "lang", "last-child", "last-of-type", "link", "local-link", "matches", "modal", "muted", "not", "nth-child",
        "nth-last-child", "nth-last-of-type", "nth-of-type", "only-child", "only-of-type", "open", "optional",
        "out-of-range", "past", "paused", "picture-in-picture", "placeholder-shown", "playing", "popover-open",
        "read-only", "read-write", "required", "root", "scope", "seeking", "stalled", "state", "target", "target-within",
        "user-invalid", "user-valid", "valid", "visited", "volume-locked", "where", "-webkit-any",
        "-webkit-any-link", "-webkit-autofill", "-webkit-full-screen",
    };
    return known.count(name) > 0;
}

// ... and pseudo-elements: the ones browsers share, and every -webkit- one
// (Selectors 4 §3.10 has them valid, matching nothing when unknown)
bool knownPseudoElement(const std::string& name) {
    static const std::unordered_set<std::string> known = {
        "after", "backdrop", "before", "checkmark", "column", "cue", "cue-region", "details-content",
        "file-selector-button", "first-letter", "first-line", "grammar-error", "highlight", "marker", "part", "picker",
        "picker-icon", "placeholder", "scroll-button", "scroll-marker", "scroll-marker-group", "search-text",
        "selection", "slotted", "spelling-error", "target-text", "view-transition", "view-transition-group",
        "view-transition-image-pair", "view-transition-new", "view-transition-old",
    };
    return known.count(name) > 0 || name.compare(0, 8, "-webkit-") == 0;
}

bool isLegacyPseudoElement(const std::string& name) {
    return name == "before" || name == "after" || name == "first-line" || name == "first-letter";
}

// HTML attributes whose values match without regard to case (HTML §4.16.2)
bool caseInsensitiveAttribute(const std::string& name) {
    static const std::unordered_set<std::string> names = {
        "accept", "accept-charset", "align", "alink", "axis", "bgcolor", "charset", "checked", "clear", "codetype",
        "color", "compact", "declare", "defer", "dir", "direction", "disabled", "enctype", "face", "frame", "hreflang",
        "http-equiv", "lang", "language", "link", "media", "method", "multiple", "nohref", "noresize", "noshade",
        "nowrap", "readonly", "rel", "rev", "rules", "scope", "scrolling", "selected", "shape", "target", "text",
        "type", "valign", "valuetype", "vlink",
    };
    return names.count(name) > 0;
}

void add(Selector::Specificity& to, const Selector::Specificity& s) {
    to.a += s.a;
    to.b += s.b;
    to.c += s.c;
}

Selector::Specificity highest(const ComplexSelectorList& list) {
    Selector::Specificity best;
    for (const ComplexSelector& s : list)
        if (best < s.specificity) best = s.specificity;
    return best;
}

// Set while @supports selector() asks (selectorSupported)
thread_local bool t_noForgiving = false;

// One complex selector: s[i] up to a top-level comma or the end
class ComplexParser {
public:
    ComplexParser(const std::string& s, bool relative) : s_(s), relative_(relative) {}

    bool parse(ComplexSelector& out) {
        skipSpace();
        if (relative_) out.leading = isCombinator(peek()) ? s_[i_++] : ' ';
        skipSpace();
        for (;;) {
            CompoundSelector compound;
            bool any = false;
            if (!parseCompound(compound, out, any) || !any) return false;
            out.compounds.push_back(std::move(compound));
            const bool space = isSpace(peek());
            skipSpace();
            if (i_ >= s_.size()) break;
            // Nothing comes after a pseudo-element
            if (!out.pseudoElement.empty()) return false;
            if (isCombinator(peek())) {
                out.combinators.push_back(s_[i_++]);
                skipSpace();
            } else if (space) {
                out.combinators.push_back(' ');
            } else {
                return false;
            }
        }
        for (size_t k = 0; k + 1 < out.compounds.size(); k++) {
            if (out.combinators[k] != ' ' && out.combinators[k] != '>') continue;
            const CompoundSelector& c = out.compounds[k];
            auto need = [&](char kind, const std::string& name) {
                if (!name.empty()) out.ancestorHashes.push_back(selectorNameHash(kind, name.data(), name.size()));
            };
            need('t', c.tag);
            for (const std::string& id : c.ids) need('#', id);
            for (const std::string& name : c.classes) need('.', name);
        }
        out.compounds.shrink_to_fit();
        out.ancestorHashes.shrink_to_fit();
        return true;
    }

private:
    const std::string& s_;
    size_t i_ = 0;
    bool relative_;

    static bool isCombinator(char c) { return c == '>' || c == '+' || c == '~'; }
    char peek(size_t ahead = 0) const { return i_ + ahead < s_.size() ? s_[i_ + ahead] : '\0'; }
    void skipSpace() { while (i_ < s_.size() && isSpace(s_[i_])) i_++; }

    bool atName() const {
        char c = peek();
        if (c == '\\') return i_ + 1 < s_.size() && s_[i_ + 1] != '\n';
        if (!isNameChar(c) || std::isdigit(static_cast<unsigned char>(c))) return false;
        // "-" alone and "-5" are no identifiers
        return c != '-' || isNameChar(peek(1)) ? !(c == '-' && std::isdigit(static_cast<unsigned char>(peek(1)))) : peek(1) == '\\';
    }

    std::string name() {
        std::string out;
        while (i_ < s_.size()) {
            if (s_[i_] == '\\') readEscape(s_, i_, out);
            else if (isNameChar(s_[i_])) out += s_[i_++];
            else break;
        }
        return out;
    }

    bool parseCompound(CompoundSelector& c, ComplexSelector& whole, bool& any) {
        // Type selector, with or without a namespace ("svg|a", "*|*", "|a")
        if (peek() == '*' || atName() || (peek() == '|' && peek(1) != '|')) {
            any = true;
            bool universal = peek() == '*';
            std::string tag;
            if (universal) i_++;
            else if (peek() != '|') tag = name();
            if (peek() == '|' && peek(1) != '=') {
                i_++;
                universal = peek() == '*';
                tag.clear();
                if (universal) i_++;
                else if (atName()) tag = name();
                else return false;
            }
            if (!universal) {
                c.tag = lower(tag);
                whole.specificity.c++;
            }
        }
        while (i_ < s_.size()) {
            char ch = peek();
            if (ch == '#') {
                i_++;
                if (!atName()) return false;   // ("#1a" is a hash, not an id)
                c.ids.push_back(name());
                whole.specificity.a++;
            } else if (ch == '.') {
                i_++;
                if (!atName()) return false;
                c.classes.push_back(name());
                whole.specificity.b++;
            } else if (ch == '[') {
                if (!parseAttribute(c)) return false;
                whole.specificity.b++;
            } else if (ch == ':') {
                if (!parsePseudo(c, whole)) return false;
            } else if (ch == '&') {
                // Outside a nested rule, & is the scoping root (CSS Nesting 1 §3.1)
                i_++;
                PseudoClassTest scope;
                scope.name = "scope";
                c.pseudoClasses.push_back(scope);
            } else if (isSpace(ch) || isCombinator(ch)) {
                return true;
            } else {
                return false;
            }
            any = true;
        }
        return true;
    }

    bool parseAttribute(CompoundSelector& c) {
        i_++;
        skipSpace();
        AttributeTest t;
        if (peek() == '*' && peek(1) == '|') i_ += 2;
        else if (peek() == '|') i_++;
        if (!atName()) return false;
        t.name = name();
        if (peek() == '|' && peek(1) != '=') {  // [ns|name]
            i_++;
            if (!atName()) return false;
            t.name = name();
        }
        t.name = lower(t.name);
        skipSpace();
        if (i_ >= s_.size() || peek() == ']') {   // (the end of the text closes it)
            if (i_ < s_.size()) i_++;
            c.attributes.push_back(std::move(t));
            return true;
        }
        if (peek() == '=') {
            t.op = '=';
            i_++;
        } else if (peek(1) == '=' && std::string("~|^$*").find(peek()) != std::string::npos) {
            t.op = peek();
            i_ += 2;
        } else {
            return false;
        }
        skipSpace();
        if (peek() == '"' || peek() == '\'') {
            const char quote = s_[i_++];
            while (i_ < s_.size() && s_[i_] != quote) {
                if (s_[i_] == '\\' && i_ + 1 < s_.size() && s_[i_ + 1] == '\n') i_ += 2;
                else if (s_[i_] == '\\') readEscape(s_, i_, t.value);
                else t.value += s_[i_++];
            }
            if (i_ < s_.size()) i_++;
        } else {
            // An identifier; numbers unquoted ([data-x=1]) are invalid
            if (!atName()) return false;
            t.value = name();
        }
        skipSpace();
        t.ignoreCase = caseInsensitiveAttribute(t.name);
        if (peek() == 'i' || peek() == 'I') { t.ignoreCase = true; i_++; }
        else if (peek() == 's' || peek() == 'S') { t.ignoreCase = false; i_++; }
        skipSpace();
        if (i_ < s_.size() && s_[i_++] != ']') return false;   // (the end of the text closes it)
        if (t.ignoreCase) t.value = lower(t.value);
        c.attributes.push_back(std::move(t));
        return true;
    }

    bool parsePseudo(CompoundSelector& c, ComplexSelector& whole) {
        i_++;
        bool element = peek() == ':';
        if (element) i_++;
        if (!atName()) return false;
        std::string pseudo = lower(name());
        std::string argument;
        bool function = peek() == '(';
        if (function) {
            size_t end = skipBlock(s_, i_);
            // A block the text ends in is closed there (CSS Syntax 3 §5.4.8):
            // querySelector(':not(.a') is valid
            const bool closed = end > i_ + 1 && s_[end - 1] == ')';
            argument = trimmed(s_.substr(i_ + 1, end - i_ - (closed ? 2 : 1)));
            i_ = end;
        }
        if (element || isLegacyPseudoElement(pseudo)) {
            if (!knownPseudoElement(pseudo)) return false;
            if (!whole.pseudoElement.empty()) {
                // "::before::marker" and the like: valid, not rendered
                whole.pseudoElement += "::" + pseudo;
            } else {
                whole.pseudoElement = pseudo;
                if (pseudo == "slotted" || pseudo == "part") {
                    // (without a readable argument the selector is invalid)
                    auto named = std::make_shared<ComplexSelector::PseudoArgument>();
                    if (pseudo == "slotted") {
                        if (!function || !parseSelectorList(argument, named->slotted) || named->slotted.size() != 1 ||
                            named->slotted[0].compounds.size() != 1)
                            return false;
                        add(whole.specificity, highest(named->slotted));
                    } else {
                        std::istringstream words(argument);
                        for (std::string word; words >> word;) named->parts.push_back(word);
                        if (named->parts.empty()) return false;
                    }
                    whole.pseudoArgument = std::move(named);
                }
            }
            whole.specificity.c++;
            return true;
        }
        if (!knownPseudoClass(pseudo)) return false;
        PseudoClassTest t;
        t.name = pseudo == "matches" || pseudo == "-webkit-any" ? "is"
               : pseudo == "-webkit-any-link" ? "any-link"
               : pseudo == "-webkit-autofill" ? "autofill"
               : pseudo == "-webkit-full-screen" ? "fullscreen" : pseudo;
        t.argument = argument;
        // A state of the pseudo-element (::-webkit-scrollbar-thumb:hover)
        if (!whole.pseudoElement.empty()) {
            // A part is an element: its states are matched like any other's
            if (whole.pseudoElement == "part" && !function) {
                auto named = std::make_shared<ComplexSelector::PseudoArgument>(*whole.pseudoArgument);
                named->states.push_back(std::move(t));
                whole.pseudoArgument = std::move(named);
                whole.specificity.b++;
                return true;
            }
            whole.pseudoElement += ":" + pseudo;
            whole.specificity.b++;
            return true;
        }
        if (t.name == "is" || t.name == "where" || t.name == "not" || t.name == "has") {
            if (!function) return false;
            auto list = std::make_shared<ComplexSelectorList>();
            const bool forgiving = (t.name == "is" || t.name == "where") && (!t_noForgiving || argument.empty());
            // An empty :is() is valid and matches nothing; :not() is invalid
            if (!parseSelectorList(argument, *list, forgiving ? SelectorListKind::Forgiving : SelectorListKind::Strict,
                                   t.name == "has"))
                return false;
            if (t.name != "where") add(whole.specificity, highest(*list));
            t.selectors = std::move(list);
        } else if (t.name == "nth-child" || t.name == "nth-last-child" || t.name == "nth-of-type" ||
                   t.name == "nth-last-of-type") {
            std::string position = argument;
            whole.specificity.b++;
            if (t.name == "nth-child" || t.name == "nth-last-child") {
                std::string lowered = lower(argument);
                for (size_t of = lowered.find("of"); of != std::string::npos; of = lowered.find("of", of + 1)) {
                    if (of == 0 || !isSpace(lowered[of - 1]) || of + 2 >= lowered.size()) continue;
                    if (isNameChar(lowered[of + 2])) continue;
                    auto list = std::make_shared<ComplexSelectorList>();
                    if (!parseSelectorList(argument.substr(of + 2), *list)) return false;
                    add(whole.specificity, highest(*list));
                    t.selectors = std::move(list);
                    position = argument.substr(0, of);
                    break;
                }
            }
            if (!function || !parseAnPlusB(position, t.a, t.b)) return false;
        } else if (t.name == "host" || t.name == "host-context") {
            c.namesHost = true;
            whole.specificity.b++;
            if (t.name == "host-context" && !function) return false;
            if (function) {
                auto list = std::make_shared<ComplexSelectorList>();
                if (!parseSelectorList(argument, *list)) return false;
                add(whole.specificity, highest(*list));
                t.selectors = std::move(list);
            }
        } else {
            if ((t.name == "lang" || t.name == "dir" || t.name == "state") != function) return false;
            whole.specificity.b++;
        }
        c.pseudoClasses.push_back(std::move(t));
        return true;
    }
};

}  // namespace

uint64_t selectorNameHash(char kind, const char* text, size_t length) {
    uint64_t h = 1469598103934665603ull ^ static_cast<unsigned char>(kind);
    for (size_t i = 0; i < length; i++) {
        h ^= static_cast<unsigned char>(text[i]);
        h *= 1099511628211ull;
    }
    return h ^ (h >> 29);
}

std::vector<std::string> splitSelectorText(const std::string& text) {
    std::vector<std::string> parts;
    size_t start = 0;
    for (size_t i = 0; i <= text.size();) {
        if (i == text.size() || text[i] == ',') {
            parts.push_back(trimmed(text.substr(start, i - start)));
            start = ++i;
            continue;
        }
        char c = text[i];
        if (c == '\\') i += 2;
        else if (c == '(' || c == '[' || c == '"' || c == '\'') i = skipBlock(text, i);
        else i++;
        if (i > text.size()) i = text.size();
    }
    return parts;
}

bool parseSelectorList(const std::string& text, ComplexSelectorList& out, SelectorListKind kind, bool relative) {
    out.clear();
    // :not(:not(...)) comes back here for each level: a page must not be able
    // to use up the stack
    thread_local int depth = 0;
    struct Level {
        Level() { depth++; }
        ~Level() { depth--; }
    } level;
    if (depth > 32) return false;
    for (const std::string& part : splitSelectorText(text)) {
        ComplexSelector selector;
        if (ComplexParser(part, relative).parse(selector)) {
            out.push_back(std::move(selector));
        } else if (kind == SelectorListKind::Strict) {
            out.clear();
            return false;
        }
    }
    // Sheets keep these for as long as they live: no spare room
    out.shrink_to_fit();
    return true;
}

bool selectorSupported(const std::string& text) {
    ComplexSelectorList list;
    t_noForgiving = true;
    const bool valid = parseSelectorList(text, list);
    t_noForgiving = false;
    return valid;
}

namespace {

// Every live SharedSelector by its text. It holds none of them alive: each
// takes itself out when the last rule with that text goes.
struct SelectorTable {
    struct Hash {
        using is_transparent = void;
        size_t operator()(const SharedSelector* s) const { return std::hash<std::string>()(s->text()); }
        size_t operator()(const std::string& t) const { return std::hash<std::string>()(t); }
    };
    struct Equal {
        using is_transparent = void;
        bool operator()(const SharedSelector* a, const SharedSelector* b) const { return a->text() == b->text(); }
        bool operator()(const std::string& a, const SharedSelector* b) const { return a == b->text(); }
        bool operator()(const SharedSelector* a, const std::string& b) const { return a->text() == b; }
    };
    std::mutex mutex;
    std::unordered_set<const SharedSelector*, Hash, Equal> selectors;
};

SelectorTable& selectorTable() {
    static SelectorTable* table = new SelectorTable();  // rules may outlive static destruction
    return *table;
}

}  // namespace

std::shared_ptr<const SharedSelector> SharedSelector::of(const std::string& text) {
    SelectorTable& table = selectorTable();
    std::lock_guard<std::mutex> lock(table.mutex);
    auto it = table.selectors.find(text);
    if (it != table.selectors.end()) {
        if (auto live = (*it)->self_.lock()) return live;
        // Its last holder is letting go of it on another thread right now
        table.selectors.erase(it);
    }
    std::shared_ptr<SharedSelector> made(new SharedSelector(text));
    made->self_ = made;
    table.selectors.insert(made.get());
    return made;
}

SharedSelector::~SharedSelector() {
    SelectorTable& table = selectorTable();
    std::lock_guard<std::mutex> lock(table.mutex);
    auto it = table.selectors.find(text_);
    if (it != table.selectors.end() && *it == this) table.selectors.erase(it);
}

const ComplexSelectorList* SharedSelector::list() const {
    std::call_once(parsed_, [this] { valid_ = parseSelectorList(text_, list_); });
    return valid_ ? &list_ : nullptr;
}

std::string resolveNestedSelector(const std::string& nested, const std::string& parent) {
    ComplexSelectorList parents;
    if (!parseSelectorList(parent, parents) || parents.empty()) return "";
    bool sameWeight = true;
    for (const ComplexSelector& p : parents) {
        // & stands for elements: a pseudo-element's rule has no nested ones
        if (!p.pseudoElement.empty()) return "";
        sameWeight = sameWeight && p.specificity == parents[0].specificity;
    }
    const std::vector<std::string> parentTexts = splitSelectorText(parent);
    const std::string isParent = ":is(" + parent + ")";

    std::string out;
    auto emit = [&](const std::string& selector) {
        if (!out.empty()) out += ", ";
        out += selector;
    };
    for (std::string part : splitSelectorText(nested)) {
        if (part.empty()) return "";
        // Where the & are (not in strings, attributes or escapes)
        std::vector<size_t> refs;
        for (size_t i = 0; i < part.size();) {
            char c = part[i];
            if (c == '\\') { i += 2; continue; }
            if (c == '"' || c == '\'' || c == '[') { i = skipBlock(part, i); continue; }
            if (c == '&') refs.push_back(i);
            i++;
        }
        const bool relative = part[0] == '>' || part[0] == '+' || part[0] == '~';
        if (refs.empty() || relative) {
            part = "& " + part;
            for (size_t& r : refs) r += 2;
            refs.insert(refs.begin(), 0);
        }
        // "&..." once, at the start: the parent's text in its place means the
        // same as :is(parent) and keeps the rule indexable by its names
        const char next = refs[0] + 1 < part.size() ? part[refs[0] + 1] : ' ';
        if (refs.size() == 1 && refs[0] == 0 && !isNameChar(next) && next != '\\' && next != '*' && sameWeight &&
            parentTexts.size() <= 8) {
            for (const std::string& p : parentTexts) emit(p + part.substr(1));
            continue;
        }
        std::string resolved;
        size_t from = 0;
        for (size_t at : refs) {
            resolved.append(part, from, at - from);
            // A tag right after & ("&div") has to come first in the compound
            if (parentTexts.size() == 1 && parents[0].compounds.size() == 1 && parents[0].compounds[0].tag.empty() &&
                parentTexts[0][0] != '*')
                resolved += parentTexts[0];
            else
                resolved += isParent;
            from = at + 1;
            // "&div" → "div:is(parent)"
            size_t end = from;
            while (end < part.size() && isNameChar(part[end])) end++;
            if (end > from) {
                std::string tag = part.substr(from, end - from);
                size_t insert = resolved.size();
                resolved.insert(insert - (resolved.size() >= isParent.size() &&
                                                  resolved.compare(resolved.size() - isParent.size(), isParent.size(), isParent) == 0
                                              ? isParent.size()
                                              : parentTexts[0].size()),
                                tag);
                from = end;
            }
        }
        resolved.append(part, from, std::string::npos);
        emit(resolved);
    }
    return out;
}

} // namespace Zepra::WebCore
