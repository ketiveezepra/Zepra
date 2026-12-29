// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file style_invalidation.cpp
 * @brief Selector feature sets and the targeted style pass (see
 *        style_invalidation.hpp)
 */

#include "css/style_invalidation.hpp"
#include "css/css_engine.hpp"
#include "css/computed_style_values.hpp"
#include "css/media_query.hpp"
#include "css/selector_parser.hpp"
#include "browser/dom.hpp"
#include "browser/style_change_log.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iostream>

namespace Zepra::WebCore {

// ============================================================================
// Selector scanning
// ============================================================================

namespace {

bool isSpace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }

bool isIdentChar(unsigned char c) {
    return std::isalnum(c) || c == '-' || c == '_' || c >= 0x80;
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

// An identifier at s[i] with its escapes resolved (CSS Syntax §4.3.7)
std::string readIdent(const std::string& s, size_t& i) {
    std::string out;
    while (i < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == '\\' && i + 1 < s.size()) {
            i++;
            if (std::isxdigit(static_cast<unsigned char>(s[i]))) {
                unsigned long cp = 0;
                int digits = 0;
                while (i < s.size() && digits < 6 && std::isxdigit(static_cast<unsigned char>(s[i]))) {
                    char h = s[i];
                    cp = cp * 16 + (unsigned long)(std::isdigit(static_cast<unsigned char>(h)) ? h - '0' : (std::tolower(h) - 'a' + 10));
                    i++;
                    digits++;
                }
                if (i < s.size() && isSpace(s[i])) i++;
                appendUtf8(out, cp);
            } else {
                out += s[i++];
            }
            continue;
        }
        if (!isIdentChar(c)) break;
        out += static_cast<char>(c);
        i++;
    }
    return out;
}

std::string lowerAscii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// The end of a bracketed or quoted part starting at s[i] ('(', '[', '"', '\'')
size_t skipGroup(const std::string& s, size_t i) {
    char open = s[i];
    if (open == '"' || open == '\'') {
        for (i++; i < s.size(); i++) {
            if (s[i] == '\\') { i++; continue; }
            if (s[i] == open) return i + 1;
        }
        return s.size();
    }
    char close = open == '(' ? ')' : ']';
    int depth = 0;
    for (; i < s.size(); i++) {
        char c = s[i];
        if (c == '\\') { i++; continue; }
        if (c == '"' || c == '\'') { i = skipGroup(s, i) - 1; continue; }
        if (c == open) depth++;
        else if (c == close && --depth == 0) return i + 1;
    }
    return s.size();
}

// The pseudo-classes whose match depends on an element's place among its siblings
bool isStructuralPseudo(const std::string& name) {
    static const std::unordered_set<std::string> kStructural = {
        "first-child", "last-child", "only-child", "nth-child", "nth-last-child",
        "first-of-type", "last-of-type", "only-of-type", "nth-of-type", "nth-last-of-type",
        "empty", "blank",
    };
    return kStructural.count(name) > 0;
}

std::vector<std::string> splitClassTokens(const std::string& value) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < value.size()) {
        while (i < value.size() && isSpace(value[i])) i++;
        size_t j = i;
        while (j < value.size() && !isSpace(value[j])) j++;
        if (j > i) out.push_back(value.substr(i, j - i));
        i = j;
    }
    return out;
}

uint8_t widest(uint8_t position) {
    // Sibling > Ancestor > Subject (each covers more elements)
    if (position & SelectorFeatures::Sibling) return SelectorFeatures::Sibling;
    if (position & SelectorFeatures::Ancestor) return SelectorFeatures::Ancestor;
    return SelectorFeatures::Subject;
}

}  // namespace

std::vector<std::string> splitSelectorList(const std::string& list) {
    std::vector<std::string> parts;
    size_t start = 0;
    for (size_t i = 0; i <= list.size(); i++) {
        if (i < list.size()) {
            char c = list[i];
            if (c == '\\') { i++; continue; }
            if (c == '(' || c == '[' || c == '"' || c == '\'') { i = skipGroup(list, i) - 1; continue; }
            if (c != ',') continue;
        }
        size_t a = start, b = i;
        while (a < b && isSpace(list[a])) a++;
        while (b > a && isSpace(list[b - 1])) b--;
        if (b > a) parts.push_back(list.substr(a, b - a));
        start = i + 1;
    }
    return parts;
}

void SelectorFeatures::clear() {
    classes_.clear();
    ids_.clear();
    attributes_.clear();
    pseudoClasses_.clear();
    structural_ = siblingCombinators_ = opaque_ = false;
    has_.reset();
}

void SelectorFeatures::addSelectorList(const std::string& list) {
    sawHas_ = false;
    for (const std::string& selector : splitSelectorList(list)) addComplex(selector, Subject);
    if (!sawHas_) return;
    // (an invalid selector matches nothing)
    const auto shared = SharedSelector::of(list);
    if (const ComplexSelectorList* parsed = shared->list())
        for (const ComplexSelector& selector : *parsed) addHas(selector, Subject, {});
}

// One complex selector: its compounds, right to left; `context` is the
// position of the compound whose argument this selector is (Subject at the top)
void SelectorFeatures::addComplex(const std::string& s, uint8_t context) {
    struct Part { std::string compound; char combinator; };   // combinator to its right (0: none)
    std::vector<Part> parts;
    std::string current;
    char pending = 0;   // combinator seen since the last compound
    bool sawSpace = false;
    auto finish = [&] {
        if (current.empty()) return;
        if (!parts.empty()) parts.back().combinator = pending ? pending : ' ';
        parts.push_back({current, 0});
        current.clear();
        pending = 0;
    };
    for (size_t i = 0; i < s.size(); i++) {
        char c = s[i];
        if (c == '\\' && i + 1 < s.size()) {
            if (sawSpace && !current.empty()) { finish(); }
            sawSpace = false;
            current += c;
            current += s[++i];
            continue;
        }
        if (c == '(' || c == '[' || c == '"' || c == '\'') {
            if (sawSpace && !current.empty()) finish();
            sawSpace = false;
            size_t end = skipGroup(s, i);
            current += s.substr(i, end - i);
            i = end - 1;
            continue;
        }
        if (isSpace(c)) { sawSpace = true; continue; }
        if (c == '>' || c == '+' || c == '~' || c == '|') {
            // "||" (column) and "|" (a namespace) are rare: a namespace bar
            // stays in the compound
            if (c == '|' && !(i + 1 < s.size() && s[i + 1] == '|')) { current += c; sawSpace = false; continue; }
            if (c == '|') i++;
            if (!current.empty()) finish();
            pending = c == '|' ? ' ' : c;
            sawSpace = false;
            continue;
        }
        if (sawSpace && !current.empty()) finish();
        sawSpace = false;
        current += c;
    }
    finish();
    if (parts.empty()) return;
    for (size_t k = 0; k < parts.size(); k++) {
        uint8_t position;
        if (k + 1 == parts.size()) {
            position = context;
        } else {
            char comb = parts[k].combinator;
            if (comb == '+' || comb == '~') siblingCombinators_ = true;
            uint8_t own = comb == '+' || comb == '~' ? Sibling : Ancestor;
            position = widest(static_cast<uint8_t>(own | context));
        }
        addCompound(parts[k].compound, position);
    }
}

void SelectorFeatures::addCompound(const std::string& s, uint8_t position) {
    auto mark = [&](std::unordered_map<std::string, uint8_t>& map, const std::string& name) {
        if (name.empty()) return;
        map[name] |= position;
    };
    size_t i = 0;
    while (i < s.size()) {
        char c = s[i];
        if (c == '.') {
            i++;
            mark(classes_, readIdent(s, i));
        } else if (c == '#') {
            i++;
            mark(ids_, readIdent(s, i));
        } else if (c == '[') {
            size_t end = skipGroup(s, i);
            size_t j = i + 1;
            while (j < end && isSpace(s[j])) j++;
            std::string name = readIdent(s, j);
            // [ns|name], [*|name]
            if (j < end && s[j] == '|' && (j + 1 >= end || s[j + 1] != '=')) {
                j++;
                name = readIdent(s, j);
            } else if (name.empty() && j < end && s[j] == '*') {
                j++;
                if (j < end && s[j] == '|') j++;
                name = readIdent(s, j);
            }
            mark(attributes_, lowerAscii(name));
            i = end;
        } else if (c == ':') {
            bool element = i + 1 < s.size() && s[i + 1] == ':';
            i += element ? 2 : 1;
            std::string name = lowerAscii(readIdent(s, i));
            std::string args;
            if (i < s.size() && s[i] == '(') {
                size_t end = skipGroup(s, i);
                args = s.substr(i + 1, end > i + 2 ? end - i - 2 : 0);
                i = end;
            }
            if (element) {
                // ::slotted(x) styles the slotted element; ::part(x) a part
                if (name == "slotted" && !args.empty()) {
                    for (const auto& sel : splitSelectorList(args)) addComplex(sel, position);
                } else if (name == "part") {
                    mark(attributes_, "part");
                }
                continue;
            }
            // The legacy one-colon pseudo-elements
            if (name == "before" || name == "after" || name == "first-line" || name == "first-letter") continue;
            mark(pseudoClasses_, name);
            if (isStructuralPseudo(name)) structural_ = true;
            if (name == "has") {
                sawHas_ = true;   // its argument: addHas()
            } else if (name == "not" || name == "is" || name == "where" || name == "matches" ||
                       name == "-webkit-any" || name == "-moz-any" || name == "host" || name == "host-context" ||
                       name == "nth-child" || name == "nth-last-child") {
                std::string list = args;
                if (name == "nth-child" || name == "nth-last-child") {
                    // An+B of S
                    size_t of = lowerAscii(args).find(" of ");
                    list = of == std::string::npos ? std::string() : args.substr(of + 4);
                }
                // host-context() looks at the host's ancestors
                uint8_t inner = name == "host-context" ? widest(static_cast<uint8_t>(position | Ancestor)) : position;
                for (const auto& sel : splitSelectorList(list)) addComplex(sel, inner);
            } else if (name == "dir" || name == "lang") {
                // Inherited from the nearest ancestor that says
                mark(attributes_, name);
                attributes_[name] |= widest(static_cast<uint8_t>(position | Ancestor));
            } else if (name == "link" || name == "any-link" || name == "visited" || name == "local-link") {
                mark(attributes_, "href");
            }
        } else if (c == '*' || isIdentChar(static_cast<unsigned char>(c)) || c == '\\' || c == '|') {
            // The type selector (it never changes on an element)
            if (c == '*' || c == '|') {
                i++;
            } else {
                readIdent(s, i);
            }
        } else if (c == '&') {
            // Nesting: the parent rule's selector is not known here
            opaque_ = true;
            i++;
        } else {
            i++;
        }
    }
}

// ============================================================================
// Subject keys
// ============================================================================

bool SubjectKeys::addSelectorList(const std::string& list) {
    for (const std::string& selector : splitSelectorList(list)) {
        // The subject compound: after the last top-level combinator or space
        size_t start = 0;
        for (size_t i = 0; i < selector.size(); i++) {
            char c = selector[i];
            if (c == '\\') { i++; continue; }
            if (c == '(' || c == '[' || c == '"' || c == '\'') { i = skipGroup(selector, i) - 1; continue; }
            if (isSpace(c) || c == '>' || c == '+' || c == '~') start = i + 1;
        }
        std::string compound = selector.substr(start);
        std::string id, cls, attr, tag;
        size_t i = 0;
        while (i < compound.size()) {
            char c = compound[i];
            if (c == '#') {
                i++;
                std::string v = readIdent(compound, i);
                if (id.empty()) id = v;
            } else if (c == '.') {
                i++;
                std::string v = readIdent(compound, i);
                if (cls.empty()) cls = v;
            } else if (c == '[') {
                size_t end = skipGroup(compound, i);
                size_t j = i + 1;
                while (j < end && isSpace(compound[j])) j++;
                std::string v = lowerAscii(readIdent(compound, j));
                if (attr.empty() && j < end && compound[j] != '|') attr = v;
                i = end;
            } else if (c == ':') {
                bool element = i + 1 < compound.size() && compound[i + 1] == ':';
                i += element ? 2 : 1;
                std::string name = lowerAscii(readIdent(compound, i));
                if (i < compound.size() && compound[i] == '(') i = skipGroup(compound, i);
                if (!element && name == "root" && tag.empty()) tag = "html";
            } else if (i == 0 && isIdentChar(static_cast<unsigned char>(c))) {
                tag = lowerAscii(readIdent(compound, i));
                if (i < compound.size() && compound[i] == '|') {   // ns|tag
                    i++;
                    tag = lowerAscii(readIdent(compound, i));
                }
            } else {
                i++;
            }
        }
        if (!id.empty()) ids_.insert(id);
        else if (!cls.empty()) classes_.insert(cls);
        else if (!attr.empty()) attributes_.insert(attr);
        else if (!tag.empty()) tags_.insert(tag);
        else return false;
    }
    return true;
}

void SubjectKeys::add(char kind, const std::string& name) {
    (kind == '#' ? ids_ : kind == '.' ? classes_ : kind == '[' ? attributes_ : tags_).insert(name);
}

bool SubjectKeys::mayMatch(const DOMElement* element) const {
    if (!element) return false;
    if (!tags_.empty() && tags_.count(lowerAscii(element->tagName()))) return true;
    if (!ids_.empty()) {
        auto it = element->attributes().find("id");
        if (it != element->attributes().end() && ids_.count(it->second)) return true;
    }
    if (!attributes_.empty()) {
        for (const auto& [name, value] : element->attributes()) {
            if (attributes_.count(lowerAscii(name))) return true;
        }
    }
    if (!classes_.empty()) {
        auto it = element->attributes().find("class");
        if (it != element->attributes().end()) {
            const std::string& v = it->second;
            size_t i = 0;
            while (i < v.size()) {
                while (i < v.size() && isSpace(v[i])) i++;
                size_t j = i;
                while (j < v.size() && !isSpace(v[j])) j++;
                if (j > i && classes_.count(v.substr(i, j - i))) return true;
                i = j;
            }
        }
    }
    return false;
}

// ============================================================================
// :has()
// ============================================================================

namespace {

using Keys = std::vector<std::pair<char, std::string>>;

DOMElement* elementOf(DOMNode* node) {
    return node && node->nodeType() == NodeType::Element ? static_cast<DOMElement*>(node) : nullptr;
}

bool isFormControl(const std::string& tag) {
    return tag == "input" || tag == "select" || tag == "textarea" || tag == "button" || tag == "option" ||
           tag == "optgroup" || tag == "fieldset" || tag == "form";
}

/// Names of which every element the compound matches has at least one;
/// empty when it may match an element with any names
Keys keysOf(const CompoundSelector& c) {
    if (!c.ids.empty()) return {{'#', c.ids[0]}};
    if (!c.classes.empty()) return {{'.', c.classes[0]}};
    if (!c.attributes.empty()) return {{'[', c.attributes[0].name}};
    if (!c.tag.empty()) return {{'t', c.tag}};
    for (const PseudoClassTest& t : c.pseudoClasses) {
        if (t.name == "root") return {{'t', "html"}};
        if ((t.name != "is" && t.name != "where") || !t.selectors) continue;
        Keys all;
        for (const ComplexSelector& s : *t.selectors) {
            const Keys keys = s.compounds.empty() ? Keys() : keysOf(s.compounds.back());
            if (keys.empty()) { all.clear(); break; }
            all.insert(all.end(), keys.begin(), keys.end());
        }
        if (!all.empty()) return all;
    }
    return {};
}

/// One :has() argument and what a DOM change must be like to flip it
struct HasArgument {
    std::string text;                                      // ":has(...)"
    std::shared_ptr<const ComplexSelectorList> selectors;
    /// Names whose change on an element can matter: ".a", "#b", "[c", ":d"
    std::vector<std::string> names;
    /// Compounds an inserted or removed element must match one of, by a name
    /// it must have ("" when there is none); without a compound the name does
    std::vector<std::pair<std::string, const CompoundSelector*>> compounds;
    int levels = 0;             // how far above a change the anchor can be; -1: any
    bool siblings = false;      // the anchor can be an earlier sibling (of an ancestor)
    bool descending = true;     // where it matches, it matches on the ancestors too
    bool scoped = false;        // names :scope or :host: only the cascade can tell
    bool outward = false;       // looks at elements above the anchor: a change there counts too
    bool order = false;         // any element that comes or goes may move a match
    bool emptiness = false;     // ... and any text
    bool interaction = false;   // :hover, :active, :focus-within

    explicit HasArgument(const PseudoClassTest& has) : text(":has(" + has.argument + ")"), selectors(has.selectors) {
        for (const ComplexSelector& s : *selectors) {
            if (!s.pseudoElement.empty() || s.compounds.empty()) continue;
            std::string steps = s.leading + std::string(s.combinators.begin(), s.combinators.end());
            const bool inside = steps.find_first_of("+~", 1) != std::string::npos;
            if (steps.find(' ') != std::string::npos) levels = -1;
            else if (levels >= 0) levels = std::max(levels, static_cast<int>(std::count(steps.begin(), steps.end(), '>')));
            if (steps.find_first_of("+~") != std::string::npos) siblings = true;
            if (steps.find('+') != std::string::npos) order = true;
            if (s.leading != ' ') descending = false;
            // A match ends in the subtree that came or went, unless siblings lead out of it
            for (size_t k = inside ? 0 : s.compounds.size() - 1; k < s.compounds.size(); k++) {
                const Keys keys = keysOf(s.compounds[k]);
                if (keys.empty()) compounds.push_back({"", &s.compounds[k]});
                for (const auto& [kind, name] : keys) compounds.push_back({kind + name, &s.compounds[k]});
            }
            for (const CompoundSelector& c : s.compounds) look(c);
        }
        if (outward || interaction) levels = -1;
        if (outward) descending = false;
        if (emptiness && levels >= 0) levels++;   // the parent of what came or went is the match
        std::sort(names.begin(), names.end());
        names.erase(std::unique(names.begin(), names.end()), names.end());
    }

private:
    void look(const CompoundSelector& c) {
        for (const std::string& name : c.classes) names.push_back("." + name);
        for (const std::string& name : c.ids) names.push_back("#" + name);
        for (const AttributeTest& t : c.attributes) names.push_back("[" + t.name);
        for (const PseudoClassTest& t : c.pseudoClasses) {
            const std::string& name = t.name;
            names.push_back(":" + name);
            if (isStructuralPseudo(name)) order = true;
            if (name == "empty" || name == "blank") emptiness = true;
            // Inherited from an ancestor's attribute, or about the tree around
            if (name == "lang" || name == "dir" || name == "read-only" || name == "read-write" || name == "scope" ||
                name == "host" || name == "host-context")
                outward = true;
            if (name == "scope" || name == "host" || name == "host-context") scoped = true;
            if (name == "hover" || name == "active" || name == "focus-within") interaction = true;
            // About other elements than the one that changed: a select's
            // options, a form's controls
            if (name == "checked" || name == "valid" || name == "invalid") {
                levels = -1;
                for (const char* tag : {"toption", "tinput", "tselect", "ttextarea"}) compounds.push_back({tag, nullptr});
            }
            if (name == "has") outward = order = siblings = true;
            if (!t.selectors) continue;
            for (const ComplexSelector& s : *t.selectors) {
                if (s.compounds.size() > 1) outward = true;
                for (char combinator : s.combinators)
                    if (combinator == '+' || combinator == '~') order = true;
                for (const CompoundSelector& inner : s.compounds) look(inner);
            }
        }
    }
};

/// Whether the element may match the compound now. A `leaving` element is out
/// of its place already: what depends on that counts as matching.
bool mayMatchNow(DOMElement* e, const std::string& tag, const CompoundSelector& c, bool leaving) {
    if (!c.tag.empty() && c.tag != tag) return false;
    for (const std::string& id : c.ids)
        if (e->attributeRef("id") != id) return false;
    for (const std::string& name : c.classes) {
        const auto tokens = splitClassTokens(e->attributeRef("class"));
        if (std::find(tokens.begin(), tokens.end(), name) == tokens.end()) return false;
    }
    // (an SVG element's attribute names keep their case)
    if (!e->svgNamespace())
        for (const AttributeTest& t : c.attributes)
            if (!e->hasAttribute(t.name)) return false;
    static const std::unordered_set<std::string> kPlace = {
        "has", "scope", "host", "host-context", "lang", "dir", "read-only", "read-write", "root",
    };
    static const std::unordered_set<std::string> kControl = {"checked", "disabled", "enabled", "valid", "invalid"};
    for (const PseudoClassTest& t : c.pseudoClasses) {
        if (kPlace.count(t.name) || isStructuralPseudo(t.name)) continue;
        if (leaving && kControl.count(t.name) && isFormControl(tag)) continue;
        if (t.selectors) {
            bool simple = true;
            for (const ComplexSelector& s : *t.selectors) {
                if (s.compounds.size() != 1) simple = false;
                else if (!s.compounds[0].pseudoClasses.empty()) simple = false;
            }
            if (!simple) continue;
        }
        const bool function = t.selectors || !t.argument.empty();
        if (!selectorMatches(e, ":" + t.name + (function ? "(" + t.argument + ")" : ""))) return false;
    }
    return true;
}

}  // namespace

/// The :has() arguments of some selectors, each once, with the keys of the
/// elements it is asked about (its anchors), and what it last answered
class HasFeatures {
public:
    /// `keys`: the anchors'; empty for any (`below`: but the root element).
    /// `sibling`: the rule styles elements after the anchor's siblings, not
    /// only its subtree
    void add(const PseudoClassTest& has, const Keys& keys, bool below, bool sibling) {
        if (!has.selectors) return;
        Entry entry;
        entry.argument = std::make_shared<HasArgument>(has);
        if (keys.empty()) (sibling ? entry.anySibling : entry.any) = below ? AnyBelowRoot : Any;
        for (const auto& [kind, name] : keys) (sibling ? entry.siblingAnchors : entry.anchors).add(kind, name);
        add(entry);
    }
    void merge(const HasFeatures& other) {
        for (const Entry& entry : other.entries_) add(entry);
    }

    size_t size() const { return entries_.size(); }
    const HasArgument& argument(uint32_t i) const { return *entries_[i].argument; }
    const std::string& text(uint32_t i) const { return entries_[i].argument->text; }
    /// Whether a flip on the element restyles it / its parent's children
    bool stylesSubtree(uint32_t i, const DOMElement* e) const {
        return isAnchor(entries_[i].any, entries_[i].anchors, e);
    }
    bool stylesSiblings(uint32_t i, const DOMElement* e) const {
        return isAnchor(entries_[i].anySibling, entries_[i].siblingAnchors, e);
    }
    const std::vector<uint32_t>* naming(const std::string& name) const { return find(byName_, name); }
    const uint32_t* withText(const std::string& text) const {
        auto it = byText_.find(text);
        return it == byText_.end() ? nullptr : &it->second;
    }

    /// The arguments that inserting or removing the subtree can flip
    std::vector<uint32_t> reachedBy(DOMNode* root, bool leaving) const {
        std::vector<char> hit(entries_.size(), 0);
        size_t left = entries_.size();
        auto take = [&](uint32_t i) {
            if (!hit[i]) left--;
            hit[i] = 1;
        };
        const bool element = root->nodeType() == NodeType::Element;
        for (uint32_t i = 0; i < entries_.size(); i++) {
            const HasArgument& a = *entries_[i].argument;
            if (a.emptiness || (element && a.order)) take(i);
        }
        auto test = [&](const std::string& key, DOMElement* e, const std::string& tag) {
            const std::vector<Test>* tests = find(byKey_, key);
            if (!tests) return;
            for (const Test& t : *tests)
                if (!hit[t.entry] && (!t.compound || mayMatchNow(e, tag, *t.compound, leaving))) take(t.entry);
        };
        const InteractionState& state = interactionState();
        // Past this many elements it is cheaper to take every argument
        constexpr size_t kMostElements = 20000;
        size_t seen = 0;
        std::vector<DOMNode*> stack;
        if (element) stack.push_back(root);
        while (!stack.empty() && left > 0) {
            auto* e = static_cast<DOMElement*>(stack.back());
            stack.pop_back();
            if (++seen > kMostElements) {
                for (uint32_t i = 0; i < entries_.size(); i++) take(i);
                break;
            }
            const std::string tag = lowerAscii(e->tagName());
            test("", e, tag);
            test("t" + tag, e, tag);
            for (const auto& [name, value] : e->attributes()) {
                test("[" + lowerAscii(name), e, tag);
                if (name == "id") test("#" + value, e, tag);
                if (name == "class")
                    for (const std::string& token : splitClassTokens(value)) test("." + token, e, tag);
            }
            if (e == state.hovered || e == state.active || e == state.focused) {
                for (uint32_t i = 0; i < entries_.size(); i++)
                    if (entries_[i].argument->interaction) take(i);
            }
            for (const auto& child : e->childNodes())
                if (child->nodeType() == NodeType::Element) stack.push_back(child.get());
        }
        std::vector<uint32_t> out;
        for (uint32_t i = 0; i < hit.size(); i++)
            if (hit[i]) out.push_back(i);
        return out;
    }

    // --- what each :has() was on an element when the last pass ended ---

    bool ask(uint32_t i, DOMElement* e) const { return selectorMatches(e, text(i)); }
    /// Keeps an answer; whether it is another one than before (or that is not known)
    bool flipped(uint32_t i, const DOMElement* e, bool now) {
        auto& known = answers_[e];
        for (auto& [entry, before] : known) {
            if (entry != i) continue;
            const bool changed = before != now;
            before = now;
            return changed;
        }
        known.push_back({i, now});
        return true;
    }
    void forget(uint32_t i, const DOMElement* e) {
        auto it = answers_.find(e);
        if (it != answers_.end()) std::erase_if(it->second, [i](const auto& known) { return known.first == i; });
    }
    void forget(const DOMElement* e) { answers_.erase(e); }
    void forgetAnswers() { answers_.clear(); }
    void takeAnswers(const HasFeatures& before) {
        for (const auto& [e, known] : before.answers_)
            for (const auto& [entry, answer] : known)
                if (const uint32_t* i = withText(before.text(entry))) answers_[e].push_back({*i, answer});
    }
    /// Asks what a change anywhere may flip on the root and the body, whose
    /// restyle is the whole page's
    void answerAhead(DOMDocument* document) {
        constexpr size_t kMostAnswers = 4096;   // (elements that went stay in it)
        constexpr int kMostAsked = 64;
        if (answers_.size() > kMostAnswers) forgetAnswers();
        int asked = 0;
        for (DOMElement* e : {document->documentElement(), document->body()}) {
            if (!e) continue;
            const auto known = answers_[e];
            for (uint32_t i = 0; i < entries_.size() && asked < kMostAsked; i++) {
                if (argument(i).scoped || (!stylesSubtree(i, e) && !stylesSiblings(i, e))) continue;
                if (std::any_of(known.begin(), known.end(), [i](const auto& k) { return k.first == i; })) continue;
                flipped(i, e, ask(i, e));
                asked++;
            }
        }
    }

private:
    enum AnyAnchor : uint8_t { None, AnyBelowRoot, Any };
    struct Entry {
        std::shared_ptr<const HasArgument> argument;
        SubjectKeys anchors, siblingAnchors;
        AnyAnchor any = None, anySibling = None;
    };
    static bool isAnchor(AnyAnchor any, const SubjectKeys& keys, const DOMElement* e) {
        if (any == Any || keys.mayMatch(e)) return true;
        return any == AnyBelowRoot && e->parentNode() && e->parentNode()->nodeType() != NodeType::Document;
    }
    struct Test {
        uint32_t entry;
        const CompoundSelector* compound;
    };

    template <typename T>
    static const std::vector<T>* find(const std::unordered_map<std::string, std::vector<T>>& map, const std::string& key) {
        auto it = map.find(key);
        return it == map.end() ? nullptr : &it->second;
    }

    void add(const Entry& entry) {
        auto [it, fresh] = byText_.try_emplace(entry.argument->text, static_cast<uint32_t>(entries_.size()));
        const uint32_t i = it->second;
        if (fresh) {
            entries_.push_back(entry);
            for (const std::string& name : entry.argument->names) byName_[name].push_back(i);
            for (const auto& [key, compound] : entry.argument->compounds) byKey_[key].push_back({i, compound});
            return;
        }
        Entry& known = entries_[i];
        known.anchors.merge(entry.anchors);
        known.siblingAnchors.merge(entry.siblingAnchors);
        known.any = std::max(known.any, entry.any);
        known.anySibling = std::max(known.anySibling, entry.anySibling);
    }

    std::vector<Entry> entries_;
    std::unordered_map<std::string, uint32_t> byText_;
    std::unordered_map<std::string, std::vector<uint32_t>> byName_;
    std::unordered_map<std::string, std::vector<Test>> byKey_;
    std::unordered_map<const DOMElement*, std::vector<std::pair<uint32_t, bool>>> answers_;
};

void SelectorFeatures::addHas(const ComplexSelector& s, uint8_t context, const Keys& outer, bool below) {
    for (size_t k = 0; k < s.compounds.size(); k++) {
        const bool last = k + 1 == s.compounds.size();
        uint8_t position = context;
        if (!last) {
            const bool sibling = s.combinators[k] == '+' || s.combinators[k] == '~';
            position = widest(static_cast<uint8_t>((sibling ? Sibling : Ancestor) | context));
        }
        const CompoundSelector& c = s.compounds[k];
        Keys keys = keysOf(c);
        if (keys.empty() && last) keys = outer;
        const bool hasLeft = k > 0 || (last && below);
        for (const PseudoClassTest& t : c.pseudoClasses) {
            if (!t.selectors) continue;
            if (t.name == "has") {
                if (!has_) has_ = std::make_shared<HasFeatures>();
                has_->add(t, keys, hasLeft, position == Sibling);
                continue;
            }
            // :is() and :not() are about the same element, the others may not be
            const bool same = t.name == "is" || t.name == "where" || t.name == "not";
            const uint8_t inner = same || t.name == "host" ? position
                                : widest(static_cast<uint8_t>(position | (t.name == "host-context" ? Ancestor : Sibling)));
            for (const ComplexSelector& argument : *t.selectors) addHas(argument, inner, same ? keys : Keys(), same && hasLeft);
        }
    }
    if (s.pseudoArgument)
        for (const ComplexSelector& slotted : s.pseudoArgument->slotted) addHas(slotted, context, {});
}

// ============================================================================
// StyleResolver: the sheet list and the cached styles
// ============================================================================

namespace {

// A sheet's selector features, its keys, and whether it can be added or
// removed without restyling everything (no layers, keyframes, @property)
struct SheetInfo {
    SelectorFeatures features;
    SubjectKeys keys;
    bool keyed = true;
    bool local = true;
};

void scanSheet(const CSSStyleSheet* sheet, SheetInfo& info) {
    if (!sheet) return;
    if (!sheet->propertyRegistrations().empty()) info.local = false;
    CSSRuleList* rules = sheet->cssRules();
    if (!rules) return;
    for (size_t i = 0; i < rules->length(); i++) {
        const CSSRule* rule = rules->item(i);
        if (!rule) continue;
        if (rule->type() == CSSRuleType::Keyframes) info.local = false;
        auto* style = dynamic_cast<const CSSStyleRule*>(rule);
        if (!style) continue;
        if (!style->layer().empty()) info.local = false;
        const std::string selector = style->selectorText();
        info.features.addSelectorList(selector);
        // @scope: what its ends match decides for everything inside
        for (const StyleScope& scope : style->scopes()) {
            for (const std::string& end : {scope.start, scope.end})
                if (!end.empty()) info.features.addSelectorList(end + " *");
        }
        if (info.keyed && !info.keys.addSelectorList(selector)) info.keyed = false;
        // content: attr(x) reads an attribute of the element
        if (const CSSStyleDeclaration* decl = style->style()) {
            std::string content = decl->getPropertyValue("content");
            for (size_t at = content.find("attr("); at != std::string::npos; at = content.find("attr(", at + 5)) {
                size_t j = at + 5;
                while (j < content.size() && isSpace(content[j])) j++;
                std::string name = lowerAscii(readIdent(content, j));
                if (!name.empty()) info.features.addSelectorList("[" + name + "]");
            }
        }
    }
}

}  // namespace

void SubjectKeys::merge(const SubjectKeys& other) {
    classes_.insert(other.classes_.begin(), other.classes_.end());
    ids_.insert(other.ids_.begin(), other.ids_.end());
    tags_.insert(other.tags_.begin(), other.tags_.end());
    attributes_.insert(other.attributes_.begin(), other.attributes_.end());
}

void SelectorFeatures::merge(const SelectorFeatures& other, bool places) {
    if (other.has_) {
        if (!has_) has_ = std::make_shared<HasFeatures>();
        has_->merge(*other.has_);
    }
    for (const auto& [k, v] : other.classes_) classes_[k] |= v;
    for (const auto& [k, v] : other.ids_) ids_[k] |= v;
    for (const auto& [k, v] : other.attributes_) attributes_[k] |= v;
    for (const auto& [k, v] : other.pseudoClasses_) pseudoClasses_[k] |= v;
    if (places) {
        structural_ = structural_ || other.structural_;
        siblingCombinators_ = siblingCombinators_ || other.siblingCombinators_;
    }
    opaque_ = opaque_ || other.opaque_;
}

StyleResolver::SheetChange StyleResolver::takeSheetChange() {
    SheetChange change;
    if (shadowScopesChanged_) {
        shadowScopesChanged_ = false;
        featuresValid_ = false;
        change.full = true;
    }
    auto same = [](const std::vector<StyleSheetEntry>& a, const std::vector<StyleSheetEntry>& b) {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); i++) {
            if (a[i].sheet != b[i].sheet || a[i].origin != b[i].origin) return false;
        }
        return true;
    };
    if (same(stylesheets_, styledSheets_)) return change;
    change.any = true;
    clearShared();  // keyed by the rules of the sheets before
    featuresValid_ = false;
    std::vector<StyleSheetEntry> before = std::move(styledSheets_);
    styledSheets_ = stylesheets_;
    if (change.full) return change;

    // The sheets common to both lists must keep their order; the others
    // came or went. A sheet listed twice is not worth the bookkeeping.
    std::unordered_map<const CSSStyleSheet*, int> inBefore, inNow;
    for (const auto& e : before) if (++inBefore[e.sheet.get()] > 1) { change.full = true; return change; }
    for (const auto& e : styledSheets_) if (++inNow[e.sheet.get()] > 1) { change.full = true; return change; }
    std::vector<std::pair<const CSSStyleSheet*, StyleOrigin>> keptBefore, keptNow;
    std::vector<const StyleSheetEntry*> changed;
    for (const auto& e : before) {
        if (inNow.count(e.sheet.get())) keptBefore.push_back({e.sheet.get(), e.origin});
        else changed.push_back(&e);
    }
    for (const auto& e : styledSheets_) {
        if (inBefore.count(e.sheet.get())) keptNow.push_back({e.sheet.get(), e.origin});
        else changed.push_back(&e);
    }
    if (keptBefore != keptNow) {
        change.full = true;
        return change;
    }
    for (const StyleSheetEntry* entry : changed) {
        if (entry->origin != StyleOrigin::Author) {
            change.full = true;
            return change;
        }
        SheetInfo info;
        scanSheet(entry->sheet.get(), info);
        if (!info.keyed || !info.local) {
            change.full = true;
            return change;
        }
        // The keys of every changed sheet go into one set
        CSSRuleList* rules = entry->sheet ? entry->sheet->cssRules() : nullptr;
        for (size_t i = 0; rules && i < rules->length(); i++) {
            if (auto* style = dynamic_cast<const CSSStyleRule*>(rules->item(i))) {
                change.keys.addSelectorList(style->selectorText());
            }
        }
    }
    return change;
}

const SelectorFeatures& StyleResolver::selectorFeatures() {
    if (featuresValid_) return features_;
    const std::shared_ptr<HasFeatures> hasBefore = features_.has();
    features_.clear();
    // Each sheet's features are worked out once (sheets are shared between
    // style passes, and pages add sheets one at a time)
    std::unordered_map<const CSSStyleSheet*, SheetFeatures> kept;
    auto add = [&](const std::shared_ptr<CSSStyleSheet>& sheet, bool places) {
        if (!sheet) return;
        auto it = sheetFeatures_.find(sheet.get());
        SheetFeatures entry;
        if (it != sheetFeatures_.end()) {
            entry = it->second;
        } else {
            SheetInfo info;
            scanSheet(sheet.get(), info);
            entry.sheet = sheet;
            entry.features = std::make_shared<SelectorFeatures>(std::move(info.features));
        }
        features_.merge(*entry.features, places);
        kept[sheet.get()] = std::move(entry);
    };
    // (of the browser's own sheet only the children of a <details> depend on
    // their place, which the pass looks at by itself: every page has that sheet)
    for (const auto& e : stylesheets_) add(e.sheet, e.origin != StyleOrigin::UserAgent);
    for (const auto& [root, scope] : shadowScopes_) {
        if (!scope) continue;
        for (const auto& sheet : scope->sheets) add(sheet, true);
    }
    sheetFeatures_ = std::move(kept);
    if (hasBefore && features_.has()) features_.has()->takeAnswers(*hasBefore);
    featuresValid_ = true;
    return features_;
}

size_t StyleResolver::invalidateSubtree(DOMElement* root) {
    size_t dropped = 0;
    std::vector<DOMNode*> stack{root};
    while (!stack.empty()) {
        DOMNode* node = stack.back();
        stack.pop_back();
        if (node->nodeType() == NodeType::Element) {
            auto* element = static_cast<DOMElement*>(node);
            dropped += styleCache_.erase(element);
            pseudoStyleCache_.erase(element);
            if (DOMShadowRoot* shadow = element->shadowRoot()) stack.push_back(shadow);
            // A slot's assigned nodes inherit from it (the flat tree)
            if (shadowRootsExist() && element->tagName() == "slot") {
                DOMNode* top = element;
                while (top->parentNode()) top = top->parentNode();
                if (DOMShadowRoot* shadow = asShadowRoot(top)) {
                    if (DOMElement* host = shadow->host()) {
                        for (const auto& child : host->childNodes()) {
                            if (assignedSlot(child.get()) == element) stack.push_back(child.get());
                        }
                    }
                }
            }
        }
        for (const auto& child : node->childNodes()) {
            if (child->nodeType() == NodeType::Element) stack.push_back(child.get());
        }
    }
    return dropped;
}

void StyleResolver::pruneStyles(const std::unordered_set<const DOMElement*>& live) {
    for (auto it = styleCache_.begin(); it != styleCache_.end();) {
        it = live.count(it->first) ? std::next(it) : styleCache_.erase(it);
    }
    for (auto it = pseudoStyleCache_.begin(); it != pseudoStyleCache_.end();) {
        it = live.count(it->first) ? std::next(it) : pseudoStyleCache_.erase(it);
    }
}

// ============================================================================
// CSSEngine: the style pass
// ============================================================================

namespace {

// Attributes the cascade reads besides selectors: presentational hints
// (width=, bgcolor=, ...) and the style attribute; a change restyles the
// element (and its subtree, which may inherit)
bool isStyleBearingAttribute(const std::string& name) {
    static const std::unordered_set<std::string> kNames = {
        "style", "align", "valign", "bgcolor", "background", "border", "bordercolor", "cellpadding",
        "cellspacing", "color", "face", "size", "width", "height", "hspace", "vspace", "nowrap",
        "text", "link", "vlink", "alink", "marginheight", "marginwidth", "leftmargin", "topmargin",
        "rightmargin", "bottommargin", "hidden", "dir", "lang", "type", "frameborder", "start",
        "reversed", "clear", "noshade", "rules", "frame", "char", "span", "cols", "rows", "fill",
        // (SVG painting attributes, see presentationalHintCss)
        "stroke", "stroke-width", "stroke-linecap", "stroke-linejoin", "stroke-miterlimit", "stroke-dasharray",
        "stroke-dashoffset", "fill-opacity", "stroke-opacity", "fill-rule",
        "text-anchor", "dominant-baseline", "font-family", "font-size", "font-style", "font-weight", "letter-spacing",
        "word-spacing",
    };
    return kNames.count(name) > 0;
}

// The pseudo-classes whose match an attribute (or a state change) affects
const std::vector<std::string>& pseudoClassesOf(const std::string& name) {
    static const std::unordered_map<std::string, std::vector<std::string>> kMap = {
        {"checked", {"checked", "default", "indeterminate", "valid", "invalid"}},
        {"selected", {"checked", "default", "valid", "invalid"}},
        {"disabled", {"disabled", "enabled", "read-only", "read-write", "valid", "invalid"}},
        {"readonly", {"read-only", "read-write", "valid", "invalid"}},
        {"required", {"required", "optional", "valid", "invalid", "user-valid", "user-invalid"}},
        {"value", {"placeholder-shown", "valid", "invalid", "in-range", "out-of-range", "user-valid",
                   "user-invalid", "blank", "autofill", "checked", "indeterminate", "default"}},
        {"min", {"valid", "invalid", "in-range", "out-of-range"}},
        {"max", {"valid", "invalid", "in-range", "out-of-range"}},
        {"step", {"valid", "invalid"}},
        {"pattern", {"valid", "invalid"}},
        {"minlength", {"valid", "invalid"}},
        {"maxlength", {"valid", "invalid"}},
        {"multiple", {"valid", "invalid"}},
        {"type", {"checked", "default", "indeterminate", "placeholder-shown", "valid", "invalid",
                  "in-range", "out-of-range", "read-only", "read-write", "required", "optional"}},
        {"placeholder", {"placeholder-shown"}},
        {"muted", {"muted"}},
        {"open", {"open", "closed", "popover-open", "modal"}},
        {"popover", {"popover-open"}},
        {"popover-open", {"popover-open", "open"}},
        {"href", {"link", "any-link", "visited", "local-link"}},
        {"contenteditable", {"read-only", "read-write"}},
        {"id", {"target", "target-within"}},
        {"defined", {"defined"}},
        {"hover", {"hover"}},
        {"active", {"active"}},
        {"focus", {"focus", "focus-visible", "focus-within"}},
    };
    static const std::vector<std::string> kNone;
    auto it = kMap.find(name);
    return it == kMap.end() ? kNone : it->second;
}

std::vector<std::string> classTokens(const std::string& value) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < value.size()) {
        while (i < value.size() && isSpace(value[i])) i++;
        size_t j = i;
        while (j < value.size() && !isSpace(value[j])) j++;
        if (j > i) out.push_back(value.substr(i, j - i));
        i = j;
    }
    return out;
}

// Children of a node, then its shadow tree, depth first (not template contents)
template <typename F>
void walkTree(DOMNode* root, F&& visit) {
    std::vector<DOMNode*> stack{root};
    while (!stack.empty()) {
        DOMNode* node = stack.back();
        stack.pop_back();
        if (!visit(node)) continue;
        if (node->nodeType() == NodeType::Element) {
            if (DOMShadowRoot* shadow = static_cast<DOMElement*>(node)->shadowRoot()) stack.push_back(shadow);
        }
        const auto& children = node->childNodes();
        for (auto it = children.rbegin(); it != children.rend(); ++it) stack.push_back(it->get());
    }
}

// The element's parent for styles: its parent element, or a shadow root's host
DOMElement* styleParent(DOMNode* node) {
    DOMNode* parent = node ? node->parentNode() : nullptr;
    if (!parent) return nullptr;
    if (parent->nodeType() == NodeType::Element) return static_cast<DOMElement*>(parent);
    if (DOMShadowRoot* shadow = asShadowRoot(parent)) return shadow->host();
    return nullptr;
}

bool envVar(const char* name) {
    const char* v = std::getenv(name);
    return v && *v && *v != '0';
}

}  // namespace

bool CSSEngine::styleStatsEnabled() {
    static const bool on = envVar("ZEPRA_STYLE_STATS");
    return on;
}

bool selectorMatcherEvaluatesHas();   // selector_matcher.cpp

namespace {

/// Finds the elements whose :has() the changes of one pass can flip
class HasChanges {
public:
    HasChanges(HasFeatures* has, const std::unordered_set<const DOMNode*>& live, const std::vector<StyleChange>& changes,
               std::function<void(DOMNode*)> restyle)
        : has_(has), live_(live), restyle_(std::move(restyle)) {
        if (!has_) return;
        for (const StyleChange& c : changes)
            if (c.kind == StyleChange::Kind::ChildRemoved) removed_.insert(c.node);
    }

    void inserted(const StyleChange& c) {
        if (!has_ || !live_.count(c.parent) || !live_.count(c.node)) return;
        // Nothing is known of elements that are new here
        walkTree(c.node, [&](DOMNode* node) {
            if (DOMElement* e = elementOf(node)) has_->forget(e);
            return true;
        });
        for (uint32_t i : has_->reachedBy(c.node, false)) follow(i, c.parent, c.node);
    }

    void removed(const StyleChange& c) {
        if (!has_) return;
        std::unordered_set<uint32_t> reached = carried_;
        if (c.described) {
            for (const std::string& text : c.hasArguments)
                if (const uint32_t* i = has_->withText(text)) reached.insert(*i);
        } else {
            for (uint32_t i = 0; i < has_->size(); i++) reached.insert(i);
        }
        if (live_.count(c.parent))
            for (uint32_t i : reached) follow(i, c.parent, nullptr);
        if (!inPlace(c.parent)) carried_.insert(reached.begin(), reached.end());
    }

    void attribute(DOMNode* node, const std::string& name, const std::string& oldValue) {
        if (!has_) return;
        DOMElement* e = live_.count(node) ? elementOf(node) : nullptr;
        std::vector<std::string> names{"[" + name, ":" + name};
        for (const std::string& pseudo : pseudoClassesOf(name)) names.push_back(":" + pseudo);
        if (name == "id") {
            names.push_back("#" + oldValue);
            if (e) names.push_back("#" + e->getAttribute("id"));
        } else if (name == "class") {
            const std::vector<std::string> before = classTokens(oldValue);
            const std::vector<std::string> after = e ? classTokens(e->getAttribute("class")) : std::vector<std::string>();
            for (const std::string& token : before)
                if (std::find(after.begin(), after.end(), token) == after.end()) names.push_back("." + token);
            for (const std::string& token : after)
                if (std::find(before.begin(), before.end(), token) == before.end()) names.push_back("." + token);
        }
        // What is in a disabled fieldset is disabled with it
        const std::string tag = e ? lowerAscii(e->tagName()) : "";
        const bool inherited = (name == "disabled" || name == "multiple") &&
                               (tag == "fieldset" || tag == "optgroup" || tag == "select");
        if (name == "multiple") names.push_back(":checked");
        named(node, names, inherited);
    }

    void state(DOMNode* node, const std::string& name) {
        if (!has_) return;
        std::vector<std::string> names{":" + name};
        for (const std::string& pseudo : pseudoClassesOf(name)) names.push_back(":" + pseudo);
        named(node, names, false);
    }

    void interaction(const StyleChange& c) {
        if (!has_) return;
        // (more than the elements whose state flipped: they are asked again anyway)
        for (DOMNode* node : {c.node, c.parent}) {
            if (!node) continue;
            state(node, c.name);
            if (!live_.count(node)) continue;
            for (DOMElement* e = styleParent(node); e; e = styleParent(e)) {
                live_.insert(e);
                state(e, c.name);
            }
        }
    }

    void subtree(DOMNode* node) {
        if (!has_) return;
        named(node, {":empty", ":blank"}, false);
        // A select's options are :checked as it says
        DOMElement* e = live_.count(node) ? elementOf(node) : nullptr;
        if (!e || lowerAscii(e->tagName()) == "select")
            named(node, {":checked", ":valid", ":invalid"}, true);
    }

    void text(DOMNode* parent) {
        if (has_) named(parent, {":empty", ":blank"}, false);
    }

    /// Adds the elements to restyle to `roots`
    void restyleFlipped(std::unordered_set<DOMElement*>& roots) {
        // Past this many answers, restyling is cheaper than asking
        constexpr int kMostAsked = 256;
        int asked = 0;
        for (const auto& [i, e] : anchors_) {
            if (covered(e, roots) && !has_->stylesSiblings(i, e)) {
                has_->forget(i, e);
                continue;
            }
            const HasArgument& argument = has_->argument(i);
            auto& matched = matched_[i];
            const bool known = matched.count(e) > 0;
            if (argument.scoped || (!known && asked >= kMostAsked)) {
                has_->forget(i, e);
            } else {
                if (!known) asked++;
                const bool now = known || has_->ask(i, e);
                if (now && argument.descending)
                    for (DOMElement* a = e; a && (matched.insert(a).second || a == e);) a = elementOf(a->parentNode());
                if (!has_->flipped(i, e, now)) continue;
            }
            const bool root = e->parentNode()->nodeType() == NodeType::Document;
            if (!root && has_->stylesSiblings(i, e)) restyle_(e->parentNode());
            else roots.insert(e);
        }
    }

private:
    /// Still where the last pass found it (or new since)
    bool inPlace(DOMNode* node) const {
        if (!live_.count(node)) return false;
        for (; node; node = node->parentNode())
            if (removed_.count(node)) return false;
        return true;
    }

    static bool covered(DOMElement* e, const std::unordered_set<DOMElement*>& roots) {
        for (DOMElement* a = e; a; a = styleParent(a))
            if (roots.count(a)) return true;
        return false;
    }

    /// The arguments with one of the names, for a change on `node`.
    /// `inherited`: the change also reaches what is in it
    void named(DOMNode* node, const std::vector<std::string>& names, bool inherited) {
        std::unordered_set<uint32_t> reached;
        for (const std::string& name : names)
            if (const std::vector<uint32_t>* found = has_->naming(name)) reached.insert(found->begin(), found->end());
        if (reached.empty()) return;
        // The element left its place later: that removal reaches the anchor
        if (!inPlace(node)) carried_.insert(reached.begin(), reached.end());
        if (!live_.count(node)) return;
        for (uint32_t i : reached) {
            const HasArgument& argument = has_->argument(i);
            const bool below = inherited || argument.outward;
            if (below) {
                restyleBelow(i, argument.order && node->parentNode() ? node->parentNode() : node);
                // (its siblings, when the rule styles those)
                if (DOMElement* e = elementOf(node)) anchor(i, e);
            }
            follow(i, node->parentNode(), node, below);
        }
    }

    /// The anchors above (and before) `child` of `parent`; before any child
    /// of it when `child` is no longer there
    void follow(uint32_t i, DOMNode* parent, DOMNode* child, bool any = false) {
        const HasArgument& argument = has_->argument(i);
        const int levels = any ? -1 : argument.levels;
        // The siblings of what came or went, and what is in them
        if (argument.outward && argument.order && !any) restyleBelow(i, parent);
        if (!argument.siblings && !any && !followed_[i].insert(parent).second) return;
        if (argument.siblings) before(i, parent, child);
        int level = 1;
        for (DOMElement* a = elementOf(parent); a && (levels < 0 || level <= levels); a = elementOf(a->parentNode()), level++) {
            anchor(i, a);
            if (argument.siblings) before(i, a->parentNode(), a);
        }
    }

    /// Any anchor in the subtree may have flipped
    void restyleBelow(uint32_t i, DOMNode* root) {
        restyle_(root);
        walkTree(root, [&](DOMNode* node) {
            if (DOMElement* e = elementOf(node)) has_->forget(i, e);
            return true;
        });
    }

    void before(uint32_t i, DOMNode* parent, DOMNode* child) {
        if (!parent) return;
        if (has_->argument(i).order) child = nullptr;   // those after it may have moved up or down
        for (const auto& sibling : parent->childNodes()) {
            if (sibling.get() == child) break;
            if (DOMElement* e = elementOf(sibling.get())) anchor(i, e);
        }
    }

    void anchor(uint32_t i, DOMElement* e) {
        if (!seen_[i].insert(e).second) return;
        if (has_->stylesSubtree(i, e) || has_->stylesSiblings(i, e)) anchors_.push_back({i, e});
        else has_->forget(i, e);
    }

    HasFeatures* has_;
    std::unordered_set<const DOMNode*> live_;   // of the nodes the changes name
    std::function<void(DOMNode*)> restyle_;
    std::unordered_set<const DOMNode*> removed_;
    std::unordered_set<uint32_t> carried_;
    std::unordered_map<uint32_t, std::unordered_set<const DOMNode*>> followed_, seen_;
    std::unordered_map<uint32_t, std::unordered_set<const DOMElement*>> matched_;   // on these it matches now
    std::vector<std::pair<uint32_t, DOMElement*>> anchors_;   // inner ones before those around them
};

}  // namespace

void CSSEngine::applyStyleInvalidations() {
    if (!document_) return;
    auto started = std::chrono::steady_clock::now();
    StyleRecalcStats& stats = resolver_.stats();
    stats.passes++;
    static const bool alwaysFull = envVar("ZEPRA_FULL_RESTYLE");

    StyleChangeLog log = takeStyleChanges(document_);
    const uint64_t version = domMutationVersion();
    const uint64_t described = describedStyleChangeCount();
    // A version step nobody described (a bare noteDomMutation()) could be anything
    const bool undescribed = version - styledVersion_ > described - styledDescribed_;
    styledVersion_ = version;
    styledDescribed_ = described;
    const MediaEnvironment& env = mediaEnvironment();
    // Viewport units follow the viewport's size, and every rule follows its
    // media queries: a change of DPR or color scheme that flips no query
    // (mediaMatchVersion) restyles nothing
    const bool firstPass = !styledOnce_;
    const bool viewportChanged = firstPass || env.width != styledEnvironment_.width ||
                                 env.height != styledEnvironment_.height || mediaMatchVersion() != styledMatchVersion_;
    styledEnvironment_ = env;
    styledMatchVersion_ = mediaMatchVersion();
    styledOnce_ = true;
    StyleResolver::SheetChange sheets = resolver_.takeSheetChange();

    auto finish = [&](bool full, size_t dropped) {
        // The next pass needs to know what a node removed until then matched
        if (const std::shared_ptr<HasFeatures> has = resolver_.selectorFeatures().has()) {
            if (full) has->forgetAnswers();
            has->answerAhead(document_);
            setRemovedNodeDescriber(document_, [has](DOMNode* node, std::vector<std::string>& arguments) {
                for (uint32_t i : has->reachedBy(node, true)) arguments.push_back(has->text(i));
            });
        } else {
            setRemovedNodeDescriber(document_, [](DOMNode*, std::vector<std::string>&) {});
        }
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        stats.invalidationMs += ms;
        if (full) stats.fullPasses++;
        else if (dropped || !log.changes.empty() || sheets.any) stats.targetedPasses++;
        stats.stylesDropped += dropped;
        lastPassFull_ = full;
        lastPassDropped_ = dropped;
    };
    lastPassReason_ = alwaysFull ? "forced" : firstPass ? "first pass" : log.full ? "log" : undescribed ? "undescribed change"
                    : viewportChanged ? "viewport" : sheets.full ? "sheets" : "";
    if (alwaysFull || log.full || undescribed || viewportChanged || sheets.full) {
        size_t cached = resolver_.cachedStyleCount();
        resolver_.invalidateAll();
        finish(true, cached);
        return;
    }
    if (log.changes.empty() && !sheets.any) {
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        stats.invalidationMs += ms;
        lastPassFull_ = false;
        lastPassDropped_ = 0;
        return;
    }

    const SelectorFeatures& features = resolver_.selectorFeatures();
    // While the matcher takes :has() as matching, DOM changes cannot change it
    HasFeatures* const has = selectorMatcherEvaluatesHas() ? features.has().get() : nullptr;

    // Which recorded nodes are still in the document (only those are followed)
    std::unordered_set<const DOMNode*> targets;
    for (const StyleChange& c : log.changes) {
        if (c.node) targets.insert(c.node);
        if (c.parent) targets.insert(c.parent);
    }
    std::unordered_set<const DOMNode*> live;
    size_t elementCount = 0;
    walkTree(document_, [&](DOMNode* node) {
        if (node->nodeType() == NodeType::Element) elementCount++;
        if (targets.count(node)) live.insert(node);
        return true;
    });

    bool full = false;
    const char* why = "";
    std::unordered_set<DOMElement*> roots;
    auto asElement = [](DOMNode* n) -> DOMElement* {
        return n && n->nodeType() == NodeType::Element ? static_cast<DOMElement*>(n) : nullptr;
    };
    // The element and its subtree
    auto restyle = [&](DOMNode* node) {
        if (DOMElement* e = asElement(node)) roots.insert(e);
        else if (DOMShadowRoot* shadow = asShadowRoot(node)) { if (shadow->host()) roots.insert(shadow->host()); }
        else if (node) { full = true; why = "a change at the document"; }
    };
    // The element's parent's children (sibling positions)
    auto restyleSiblings = [&](DOMNode* node) {
        DOMNode* parent = node ? node->parentNode() : nullptr;
        if (parent) restyle(parent);
    };
    auto byPosition = [&](DOMElement* e, uint8_t positions) {
        if (positions & SelectorFeatures::Sibling) restyleSiblings(e);
        else if (positions & (SelectorFeatures::Subject | SelectorFeatures::Ancestor)) roots.insert(e);
    };
    auto pseudoPositions = [&](const std::string& name) {
        uint8_t p = features.pseudoClassPositions(name);
        for (const std::string& pseudo : pseudoClassesOf(name)) p |= features.pseudoClassPositions(pseudo);
        return p;
    };
    // A <form> or <fieldset> is :invalid while a control in it is
    const uint8_t validity = features.pseudoClassPositions("valid") | features.pseudoClassPositions("invalid");
    auto validityAround = [&](DOMElement* control) {
        if (!validity) return;
        for (DOMElement* e = styleParent(control); e; e = styleParent(e)) {
            const std::string tag = lowerAscii(e->tagName());
            if (tag == "form" || tag == "fieldset") byPosition(e, validity);
        }
    };
    auto decidesValidity = [](const std::string& name) {
        const std::vector<std::string>& pseudos = pseudoClassesOf(name);
        return std::find(pseudos.begin(), pseudos.end(), "valid") != pseudos.end();
    };
    HasChanges hasChanges(has, live, log.changes, restyle);
    const bool structure = features.structural() || features.siblingCombinators();
    // The first <summary> of a <details> is another one, perhaps (see the UA sheet)
    auto ordersChildren = [&](DOMNode* parent) {
        const DOMElement* e = asElement(parent);
        return e && lowerAscii(e->tagName()) == "details";
    };

    for (const StyleChange& c : log.changes) {
        if (full) break;
        switch (c.kind) {
        case StyleChange::Kind::ChildInserted: {
            if (!live.count(c.parent)) break;
            const bool element = live.count(c.node) && c.node->nodeType() == NodeType::Element;
            if (element) {
                // A node that moved here keeps no style computed for its old place
                roots.insert(static_cast<DOMElement*>(c.node));
            }
            hasChanges.inserted(c);
            if (element ? structure || ordersChildren(c.parent) : features.structural()) restyle(c.parent);
            break;
        }
        case StyleChange::Kind::ChildRemoved:
            hasChanges.removed(c);
            if (!live.count(c.parent)) break;
            if (structure || ordersChildren(c.parent)) restyle(c.parent);
            break;
        case StyleChange::Kind::Attribute: {
            DOMElement* e = live.count(c.node) ? asElement(c.node) : nullptr;
            const std::string name = lowerAscii(c.name);
            hasChanges.attribute(c.node, name, c.oldValue);
            if (!e) break;
            uint8_t positions = features.attributePositions(name);
            if (name == "class") {
                std::vector<std::string> before = classTokens(c.oldValue);
                std::vector<std::string> after = classTokens(e->getAttribute("class"));
                std::sort(before.begin(), before.end());
                std::sort(after.begin(), after.end());
                std::vector<std::string> flipped;
                std::set_symmetric_difference(before.begin(), before.end(), after.begin(), after.end(),
                                              std::back_inserter(flipped));
                for (const std::string& token : flipped) positions |= features.classPositions(token);
            } else if (name == "id") {
                positions |= features.idPositions(c.oldValue) | features.idPositions(e->getAttribute("id"));
            }
            for (const std::string& pseudo : pseudoClassesOf(name)) positions |= features.pseudoClassPositions(pseudo);
            if (isStyleBearingAttribute(name)) positions |= SelectorFeatures::Subject;
            if (features.opaque()) positions |= SelectorFeatures::Sibling;
            byPosition(e, positions);
            if (decidesValidity(name)) validityAround(e);
            break;
        }
        case StyleChange::Kind::State: {
            DOMElement* e = live.count(c.node) ? asElement(c.node) : nullptr;
            hasChanges.state(c.node, c.name);
            if (!e) break;
            uint8_t positions = pseudoPositions(c.name);
            if (features.opaque()) positions |= SelectorFeatures::Sibling;
            byPosition(e, positions);
            if (decidesValidity(c.name)) validityAround(e);
            break;
        }
        case StyleChange::Kind::Interaction: {
            hasChanges.interaction(c);
            // :focus and :focus-visible are about the two elements alone
            uint8_t positions = pseudoPositions(c.name);
            if (c.name == "focus") {
                positions = features.pseudoClassPositions("focus-within");
                const uint8_t own = features.pseudoClassPositions("focus") | features.pseudoClassPositions("focus-visible");
                for (DOMNode* node : {c.node, c.parent})
                    if (DOMElement* e = own && live.count(node) ? asElement(node) : nullptr) byPosition(e, own);
            }
            if (features.opaque()) positions |= SelectorFeatures::Sibling;
            if (!positions) break;
            // The others whose state flipped: those on one chain only
            std::vector<DOMElement*> before, after;
            for (DOMElement* e = live.count(c.node) ? asElement(c.node) : nullptr; e; e = styleParent(e)) before.push_back(e);
            for (DOMElement* e = live.count(c.parent) ? asElement(c.parent) : nullptr; e; e = styleParent(e)) after.push_back(e);
            std::unordered_set<DOMElement*> inBefore(before.begin(), before.end()), inAfter(after.begin(), after.end());
            for (DOMElement* e : before) if (!inAfter.count(e)) byPosition(e, positions);
            for (DOMElement* e : after) if (!inBefore.count(e)) byPosition(e, positions);
            break;
        }
        case StyleChange::Kind::Subtree:
            if (live.count(c.node)) {
                restyle(c.node);
                // Another option of a select may be the chosen one: its value
                if (DOMElement* e = asElement(c.node); e && lowerAscii(e->tagName()) == "select") {
                    byPosition(e, validity);
                    validityAround(e);
                }
            }
            hasChanges.subtree(c.node);
            break;
        case StyleChange::Kind::Text:
            hasChanges.text(c.parent);
            if (features.structural() && live.count(c.parent)) restyle(c.parent);
            break;
        }
    }
    if (!full) hasChanges.restyleFlipped(roots);
    // The root's font size is what rem is of: a restyled root restyles all
    if (DOMElement* html = document_->documentElement(); html && roots.count(html)) {
        full = true;
        why = "the root element restyles";
    }
    if (full) {
        lastPassReason_ = why;
        size_t cached = resolver_.cachedStyleCount();
        resolver_.invalidateAll();
        finish(true, cached);
        return;
    }

    // Drop the styles under each root (a root inside another one's subtree
    // is covered by it), and those of elements a changed sheet may match
    size_t dropped = 0;
    const bool keyed = sheets.any && !sheets.keys.empty();
    walkTree(document_, [&](DOMNode* node) {
        DOMElement* e = asElement(node);
        if (!e) return true;
        if (roots.count(e) || (keyed && sheets.keys.mayMatch(e))) {
            dropped += resolver_.invalidateSubtree(e);
            return false;
        }
        return true;
    });
    // Styles of elements no longer in the document: dropped now and then
    if (resolver_.cachedStyleCount() > elementCount + elementCount / 2 + 256) {
        std::unordered_set<const DOMElement*> elements;
        elements.reserve(elementCount);
        walkTree(document_, [&](DOMNode* node) {
            if (DOMElement* e = asElement(node)) elements.insert(e);
            return true;
        });
        resolver_.pruneStyles(elements);
    }
    finish(false, dropped);
    if (envVar("ZEPRA_STYLE_VERIFY")) verifyTargetedPass(log.changes);
}

// ZEPRA_STYLE_VERIFY=1 (debugging): after a targeted pass, every element's
// style is compared with a restyle from scratch; differences are logged
// with the changes the pass saw
void CSSEngine::verifyTargetedPass(const std::vector<StyleChange>& changes) {
    std::vector<std::pair<DOMElement*, std::vector<std::pair<std::string, std::string>>>> kept;
    walkTree(document_, [&](DOMNode* node) {
        if (node->nodeType() != NodeType::Element) return true;
        auto* e = static_cast<DOMElement*>(node);
        if (const CSSComputedStyle* style = resolver_.getComputedStyle(e)) kept.push_back({e, computedStyleProperties(*style)});
        return true;
    });
    resolver_.invalidateAll();
    int reported = 0;
    for (const auto& [element, values] : kept) {
        const CSSComputedStyle* fresh = resolver_.getComputedStyle(element);
        if (!fresh) continue;
        auto now = computedStyleProperties(*fresh);
        if (now == values) continue;
        std::string diff;
        for (size_t i = 0; i < now.size() && i < values.size(); i++) {
            if (now[i] != values[i]) diff += " " + now[i].first + ": " + values[i].second + " -> " + now[i].second;
        }
        if (reported++ < 10) {
            std::cerr << "[StyleVerify] stale <" << element->tagName() << " id=" << element->getAttribute("id")
                      << " class=" << element->getAttribute("class").substr(0, 80) << ">" << diff.substr(0, 300) << std::endl;
        }
    }
    if (reported) {
        std::cerr << "[StyleVerify] " << reported << " stale styles after a pass with " << changes.size() << " changes:";
        for (size_t i = 0; i < changes.size() && i < 12; i++) {
            const StyleChange& c = changes[i];
            std::cerr << " " << (int)c.kind << ":" << c.name;
        }
        std::cerr << std::endl;
    }
}

} // namespace Zepra::WebCore
