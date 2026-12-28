// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file selector_matcher.cpp
 * @brief CSSCascade: matching parsed selectors against elements (Selectors 4)
 */

#include "browser/dom.hpp"
#include "css/css_engine.hpp"
#include "css/selector_parser.hpp"
#include "dom/form_controls.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>

namespace Zepra::WebCore {

namespace {

bool isSpace(char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; }

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// `lowered` is lower case already
bool equalsIgnoringCase(const std::string& text, const std::string& lowered) {
    if (text.size() != lowered.size()) return false;
    for (size_t i = 0; i < text.size(); i++)
        if (std::tolower(static_cast<unsigned char>(text[i])) != static_cast<unsigned char>(lowered[i])) return false;
    return true;
}

bool hasWord(const std::string& list, const std::string& word) {
    if (word.empty()) return false;
    for (size_t pos = list.find(word); pos != std::string::npos; pos = list.find(word, pos + 1)) {
        size_t after = pos + word.size();
        if ((pos == 0 || isSpace(list[pos - 1])) && (after >= list.size() || isSpace(list[after]))) return true;
    }
    return false;
}

DOMElement* asElement(DOMNode* node) {
    return node && node->nodeType() == NodeType::Element ? static_cast<DOMElement*>(node) : nullptr;
}

DOMElement* previousElement(DOMNode* node) {
    for (node = node->previousSibling(); node; node = node->previousSibling())
        if (DOMElement* e = asElement(node)) return e;
    return nullptr;
}

DOMElement* nextElement(DOMNode* node) {
    for (node = node->nextSibling(); node; node = node->nextSibling())
        if (DOMElement* e = asElement(node)) return e;
    return nullptr;
}

bool anPlusBMatches(int a, int b, int index) {
    if (a == 0) return index == b;
    int diff = index - b;
    return diff % a == 0 && diff / a >= 0;
}

// Whether a forced (DevTools) entry's element is in the tree under `root`.
// Found by walking down from the root, so a destroyed element is never
// dereferenced; the answer holds until the DOM next changes.
bool forcedEntryInTree(const InteractionState::ForcedEntry& entry, const DOMNode* root) {
    const uint64_t version = domMutationVersion();
    if (entry.checkedRoot != root || entry.checkedVersion != version) {
        entry.checkedRoot = root;
        entry.checkedVersion = version;
        entry.inTree = root->contains(entry.element);
    }
    return entry.inTree;
}

// :hover, :active, :focus, :focus-visible and :focus-within match the live
// interaction state (InteractionState in css_engine.hpp)
bool matchesInteraction(DOMElement* element, const std::string& name) {
    const InteractionState& state = interactionState();
    auto isSelfOrAncestorOf = [element](DOMElement* target) {
        for (DOMNode* n = target; n; n = n->parentNode())
            if (n == static_cast<DOMNode*>(element)) return true;
        return false;
    };
    bool matches;
    if (name == "hover") matches = state.hovered && isSelfOrAncestorOf(state.hovered);
    else if (name == "active") matches = state.active && isSelfOrAncestorOf(state.active);
    else if (name == "focus-within") matches = state.focused && isSelfOrAncestorOf(state.focused);
    else matches = state.focused == element && (name != "focus-visible" || state.focusVisible);
    if (matches || state.forced.empty()) return matches;
    // DevTools-forced states: :hover, :active and :focus-within also match
    // the forced element's ancestors, :focus only it
    const bool selfOnly = name == "focus" || name == "focus-visible";
    const unsigned bit = static_cast<unsigned>(name == "hover"    ? ForcedPseudo::Hover
                                               : name == "active" ? ForcedPseudo::Active
                                                                  : ForcedPseudo::Focus);
    const DOMNode* root = element;
    while (root->parentNode()) root = root->parentNode();
    for (const auto& entry : state.forced) {
        if (!(entry.states & bit)) continue;
        if (selfOnly ? entry.element == element : forcedEntryInTree(entry, root) && isSelfOrAncestorOf(entry.element))
            return true;
    }
    return false;
}

bool isSubmittable(const std::string& tag) { return tag == "input" || tag == "select" || tag == "textarea"; }

bool isMutableTextField(DOMElement* e, const std::string& tag) {
    if (tag != "textarea" && !(tag == "input" && isTextControl(e))) return false;
    return !e->hasAttribute("readonly") && !isDisabledControl(e);
}

// The value against min and max: -1 under, 1 over, 0 in range or no limits
int rangeState(DOMElement* e, bool& limited) {
    limited = false;
    const std::string type = inputType(e);
    if (type != "number" && type != "range") return 0;
    auto number = [](const std::string& s, double& out) {
        char* end = nullptr;
        out = std::strtod(s.c_str(), &end);
        return end != s.c_str() && *end == '\0';
    };
    double value, limit;
    const bool hasValue = number(formControlValue(e), value);
    if (number(e->getAttribute("min"), limit)) {
        limited = true;
        if (hasValue && value < limit) return -1;
    }
    if (number(e->getAttribute("max"), limit)) {
        limited = true;
        if (hasValue && value > limit) return 1;
    }
    return 0;
}

// Constraint validation (HTML §4.10.21) as far as the attributes say
bool isInvalidControl(DOMElement* e, const std::string& tag) {
    if (tag == "form" || tag == "fieldset") {
        for (const auto& child : e->childNodes()) {
            DOMElement* c = asElement(child.get());
            if (!c) continue;
            const std::string childTag = lower(c->tagName());
            if (isSubmittable(childTag) ? isInvalidControl(c, childTag) : isInvalidControl(c, "form")) return true;
        }
        return false;
    }
    if (!isSubmittable(tag) || isDisabledControl(e) || e->hasAttribute("readonly")) return false;
    const std::string type = tag == "input" ? inputType(e) : tag;
    if (type == "hidden" || type == "button" || type == "reset") return false;
    const bool checkable = type == "checkbox" || type == "radio";
    const std::string value = checkable ? "" : formControlValue(e);
    if (e->hasAttribute("required")) {
        if (type == "checkbox") {
            if (!formControlChecked(e)) return true;
        } else if (type != "radio" && value.empty()) {
            return true;
        }
    }
    if (value.empty()) return false;
    if (type == "email") {
        size_t at = value.find('@');
        if (at == std::string::npos || at == 0 || at + 1 >= value.size() || value.find('@', at + 1) != std::string::npos ||
            value.find_first_of(" \t") != std::string::npos)
            return true;
    } else if (type == "url") {
        size_t colon = value.find(':');
        if (colon == std::string::npos || colon == 0 || !std::isalpha(static_cast<unsigned char>(value[0]))) return true;
    }
    bool limited;
    return rangeState(e, limited) != 0;
}

bool matchesLanguage(DOMElement* element, const std::string& ranges) {
    std::string language;
    for (DOMElement* e = element; e; e = asElement(e->parentNode())) {
        if (e->hasAttribute("lang")) { language = lower(e->getAttribute("lang")); break; }
    }
    if (language.empty()) return false;
    for (std::string range : splitSelectorText(ranges)) {
        if (range.size() >= 2 && (range[0] == '"' || range[0] == '\'')) range = range.substr(1, range.size() - 2);
        range = lower(range);
        if (range == "*") return true;
        if (!range.empty() && language.compare(0, range.size(), range) == 0 &&
            (language.size() == range.size() || language[range.size()] == '-'))
            return true;
    }
    return false;
}

bool matchesAttribute(DOMElement* element, const AttributeTest& t) {
    // The selector's name is lowercased; an SVG element's attribute keeps
    // its case (svg[viewBox]), so there the names are compared without it
    const std::string* stored = &t.name;
    if (!element->hasAttribute(t.name)) {
        if (!element->svgNamespace()) return false;
        stored = nullptr;
        for (const auto& attr : element->attributes()) {
            if (attr.first.size() == t.name.size() && lower(attr.first) == t.name) { stored = &attr.first; break; }
        }
        if (!stored) return false;
    }
    if (!t.op) return true;
    const std::string& raw = element->attributeRef(*stored);
    const std::string folded = t.ignoreCase ? lower(raw) : std::string();
    const std::string& actual = t.ignoreCase ? folded : raw;
    const std::string& v = t.value;
    switch (t.op) {
        case '=': return actual == v;
        case '~': return !v.empty() && v.find_first_of(" \t\n\r\f") == std::string::npos && hasWord(actual, v);
        case '|': return actual == v || (actual.size() > v.size() && actual[v.size()] == '-' && actual.compare(0, v.size(), v) == 0);
        case '^': return !v.empty() && actual.compare(0, v.size(), v) == 0;
        case '$': return !v.empty() && actual.size() >= v.size() && actual.compare(actual.size() - v.size(), v.size(), v) == 0;
        case '*': return !v.empty() && actual.find(v) != std::string::npos;
        default: return false;
    }
}

}  // namespace

// DOM changes can change what :has() matches: the targeted restyle
// (style_invalidation.cpp) follows them
bool selectorMatcherEvaluatesHas() { return true; }

// =============================================================================
// Lists
// =============================================================================

std::shared_ptr<const ComplexSelectorList> CSSCascade::parsedSelectorList(const std::string& selector) {
    auto cached = selectorListCache_.find(selector);
    if (cached != selectorListCache_.end()) return cached->second;
    if (selectorListCache_.size() > 50000) selectorListCache_.clear();
    auto list = std::make_shared<ComplexSelectorList>();
    parseSelectorList(selector, *list);
    return selectorListCache_[selector] = std::move(list);
}

bool CSSCascade::selectorMatches(DOMElement* element, const std::string& selector) {
    if (!element) return false;
    const auto list = parsedSelectorList(selector);
    for (const ComplexSelector& s : *list)
        if (groupMatches(element, s)) return true;
    return false;
}

bool CSSCascade::listMatches(DOMElement* element, const ComplexSelectorList& list) {
    for (const ComplexSelector& s : list)
        if (s.pseudoElement.empty() && complexMatches(element, s)) return true;
    return false;
}

bool CSSCascade::groupMatches(DOMElement* element, const ComplexSelector& selector) {
    // A selector ending in a pseudo-element styles that, not the element
    if (!element || selector.pseudoElement != pseudoElement_ || !complexMatches(element, selector)) return false;
    if (!pseudoTarget_) return true;
    // ::slotted() and ::part(): `element` is the slot or the host, and the
    // argument is about the element that gets the style
    if (!selector.pseudoArgument) return false;
    const auto& named = *selector.pseudoArgument;
    if (!named.slotted.empty()) return listMatches(pseudoTarget_, named.slotted);
    const std::string& parts = pseudoTarget_->attributeRef("part");
    for (const std::string& name : named.parts)
        if (!hasWord(parts, name)) return false;
    for (const PseudoClassTest& state : named.states)
        if (!pseudoClassMatches(pseudoTarget_, state)) return false;
    return true;
}

Selector::Specificity CSSCascade::calculateSpecificity(const std::string& selector) {
    return matchingSpecificity(nullptr, selector);
}

Selector::Specificity CSSCascade::matchingSpecificity(DOMElement* element, const std::string& selectorList) {
    Selector::Specificity best;
    const auto list = parsedSelectorList(selectorList);
    for (const ComplexSelector& s : *list) {
        if (element && list->size() > 1 && !groupMatches(element, s)) continue;
        if (best < s.specificity) best = s.specificity;
    }
    return best;
}

// =============================================================================
// Complex selectors
// =============================================================================

void CSSCascade::AncestorFilter::add(const DOMElement* element) {
    const std::string tag = lower(element->tagName());
    add(selectorNameHash('t', tag.data(), tag.size()));
    const std::string& id = element->attributeRef("id");
    if (!id.empty()) add(selectorNameHash('#', id.data(), id.size()));
    const std::string& classes = element->attributeRef("class");
    for (size_t i = 0, len = classes.size(); i < len;) {
        while (i < len && isSpace(classes[i])) i++;
        size_t start = i;
        while (i < len && !isSpace(classes[i])) i++;
        if (i > start) add(selectorNameHash('.', classes.data() + start, i - start));
    }
}

const CSSCascade::AncestorFilter& CSSCascade::ancestorFilterFor(const DOMElement* element) {
    const uint64_t version = domMutationVersion();
    if (ancestorFilter_.element == element && ancestorFilter_.domVersion == version) return ancestorFilter_;
    ancestorFilter_ = AncestorFilter();
    ancestorFilter_.element = element;
    ancestorFilter_.domVersion = version;
    // The ancestors the matcher walks: parent elements up to the root
    for (DOMElement* a = element ? asElement(element->parentNode()) : nullptr; a; a = asElement(a->parentNode()))
        ancestorFilter_.add(a);
    return ancestorFilter_;
}

DOMElement* CSSCascade::selectorParent(DOMElement* element) const {
    // The host is the last ancestor a shadow tree's rules see (:host > x)
    if (shadowScope_ && element == shadowScope_->host()) return nullptr;
    DOMNode* parent = element->parentNode();
    if (shadowScope_ && parent == shadowScope_) return shadowScope_->host();
    return asElement(parent);
}

bool CSSCascade::complexMatches(DOMElement* element, const ComplexSelector& selector, DOMElement* anchor) {
    if (!element || selector.compounds.empty()) return false;
    const size_t last = selector.compounds.size() - 1;
    // An ancestor the selector needs is missing: no walk up the tree. (In a
    // shadow tree the walk goes on to the host; it is not filtered.)
    if (!anchor && !selector.ancestorHashes.empty() && !shadowScope_) {
        if (!compoundMatches(element, selector.compounds[last])) return false;
        // Built for the element being styled, not for what :has() looks at
        if (!insideHas_) {
            const AncestorFilter& filter = ancestorFilterFor(element);
            for (uint64_t h : selector.ancestorHashes)
                if (!filter.mayContain(h)) return false;
        }
        return matchesLeftOf(element, selector, last, anchor);
    }
    return compoundMatches(element, selector.compounds[last]) && matchesLeftOf(element, selector, last, anchor);
}

// Whether what is left of compounds[at], which `element` matches, matches
// too. Every candidate is tried: the nearest ".a" may lack the parent that
// one further up has ("section > .a .b").
bool CSSCascade::matchesLeftOf(DOMElement* element, const ComplexSelector& selector, size_t at, DOMElement* anchor) {
    char combinator;
    const CompoundSelector* left = nullptr;
    if (at == 0) {
        if (!anchor) return true;
        combinator = selector.leading ? selector.leading : ' ';
    } else {
        combinator = selector.combinators[at - 1];
        left = &selector.compounds[at - 1];
    }
    auto accepts = [&](DOMElement* candidate) {
        if (!left) return candidate == anchor;
        return compoundMatches(candidate, *left) && matchesLeftOf(candidate, selector, at - 1, anchor);
    };
    switch (combinator) {
        case '>': {
            DOMElement* parent = selectorParent(element);
            return parent && accepts(parent);
        }
        case '+': {
            DOMElement* sibling = previousElement(element);
            return sibling && accepts(sibling);
        }
        case '~':
            for (DOMElement* s = previousElement(element); s; s = previousElement(s))
                if (accepts(s)) return true;
            return false;
        default:
            for (DOMElement* a = selectorParent(element); a; a = selectorParent(a))
                if (accepts(a)) return true;
            return false;
    }
}

// :has(): some element in the relation the argument names matches it
bool CSSCascade::hasMatches(DOMElement* anchor, const ComplexSelectorList& arguments) {
    struct Scope {
        bool& flag;
        bool saved;
        ~Scope() { flag = saved; }
    } scope{insideHas_, insideHas_};
    insideHas_ = true;
    auto anyDescendant = [&](auto&& self, DOMElement* parent, const ComplexSelector& s, bool childrenOnly) -> bool {
        for (const auto& node : parent->childNodes()) {
            DOMElement* child = asElement(node.get());
            if (!child) continue;
            if (complexMatches(child, s, anchor)) return true;
            if (!childrenOnly && self(self, child, s, false)) return true;
        }
        return false;
    };
    for (const ComplexSelector& s : arguments) {
        if (!s.pseudoElement.empty()) continue;
        const bool single = s.compounds.size() == 1;
        if (s.leading == '+' || s.leading == '~') {
            for (DOMElement* sibling = nextElement(anchor); sibling; sibling = nextElement(sibling)) {
                if (complexMatches(sibling, s, anchor)) return true;
                if (!single && anyDescendant(anyDescendant, sibling, s, false)) return true;
                if (single && s.leading == '+') break;
            }
        } else if (anyDescendant(anyDescendant, anchor, s, single && s.leading == '>')) {
            return true;
        }
    }
    return false;
}

// =============================================================================
// Compounds
// =============================================================================

bool CSSCascade::compoundMatches(DOMElement* element, const CompoundSelector& c) {
    // Seen from its shadow tree, the host is featureless: only :host,
    // :host() and :host-context() match it (CSS Scoping §3.1)
    if (shadowScope_ && !inHostArgument_ && !c.namesHost && element == shadowScope_->host()) return false;
    for (const std::string& id : c.ids)
        if (element->attributeRef("id") != id) return false;
    if (!c.classes.empty()) {
        const std::string& classes = element->attributeRef("class");
        for (const std::string& name : c.classes)
            if (!hasWord(classes, name)) return false;
    }
    if (!c.tag.empty() && !equalsIgnoringCase(element->tagName(), c.tag)) return false;
    for (const AttributeTest& t : c.attributes)
        if (!matchesAttribute(element, t)) return false;
    for (const PseudoClassTest& t : c.pseudoClasses)
        if (!pseudoClassMatches(element, t)) return false;
    return true;
}

bool CSSCascade::pseudoClassMatches(DOMElement* element, const PseudoClassTest& t) {
    const std::string& name = t.name;
    if (name == "is" || name == "where") return t.selectors && listMatches(element, *t.selectors);
    if (name == "not") return t.selectors && !listMatches(element, *t.selectors);
    if (name == "has") return t.selectors && hasMatches(element, *t.selectors);
    if (name == "hover" || name == "active" || name == "focus" || name == "focus-visible" || name == "focus-within")
        return matchesInteraction(element, name);

    // Position among the siblings (Selectors 4 §14)
    if (name == "first-child") return !previousElement(element);
    if (name == "last-child") return !nextElement(element);
    if (name == "only-child") return !previousElement(element) && !nextElement(element);
    auto sameType = [&](DOMElement* other) { return equalsIgnoringCase(other->tagName(), lower(element->tagName())); };
    if (name == "first-of-type" || name == "only-of-type") {
        for (DOMElement* s = previousElement(element); s; s = previousElement(s))
            if (sameType(s)) return false;
        if (name == "first-of-type") return true;
    }
    if (name == "last-of-type" || name == "only-of-type") {
        for (DOMElement* s = nextElement(element); s; s = nextElement(s))
            if (sameType(s)) return false;
        return true;
    }
    if (name.compare(0, 4, "nth-") == 0) {
        const bool ofType = name == "nth-of-type" || name == "nth-last-of-type";
        const bool fromEnd = name == "nth-last-child" || name == "nth-last-of-type";
        if (t.selectors && !listMatches(element, *t.selectors)) return false;
        int index = 1;
        for (DOMElement* s = fromEnd ? nextElement(element) : previousElement(element); s;
             s = fromEnd ? nextElement(s) : previousElement(s)) {
            if (ofType ? sameType(s) : !t.selectors || listMatches(s, *t.selectors)) index++;
        }
        return anPlusBMatches(t.a, t.b, index);
    }
    if (name == "empty") {
        // No elements and no text; comments do not count
        for (const auto& child : element->childNodes()) {
            if (child->nodeType() == NodeType::Element) return false;
            if (child->nodeType() == NodeType::Text && !child->nodeValue().empty()) return false;
        }
        return true;
    }
    if (name == "root") return equalsIgnoringCase(element->tagName(), "html") && !asElement(element->parentNode());
    if (name == "scope") {
        if (scopeRoot_) return element == scopeRoot_;
        return equalsIgnoringCase(element->tagName(), "html") && !asElement(element->parentNode());
    }
    if (name == "host" || name == "host-context") {
        // The shadow host, only for rules of its own shadow tree
        if (!shadowScope_ || element != shadowScope_->host()) return false;
        if (!t.selectors) return true;
        const bool saved = inHostArgument_;
        inHostArgument_ = true;
        bool ok = false;
        if (name == "host") {
            ok = listMatches(element, *t.selectors);
        } else {
            for (DOMElement* a = element; a && !ok; a = flatTreeParentElement(a)) ok = listMatches(a, *t.selectors);
        }
        inHostArgument_ = saved;
        return ok;
    }
    if (name == "defined") return element->isDefined();
    if (name == "popover-open") return element->hasAttribute("popover") && element->popoverOpen();
    if (name == "lang") return matchesLanguage(element, t.argument);
    if (name == "dir") {
        std::string dir = "ltr";
        for (DOMElement* e = element; e; e = asElement(e->parentNode())) {
            const std::string own = lower(e->getAttribute("dir"));
            if (own == "ltr" || own == "rtl") { dir = own; break; }
        }
        return lower(t.argument) == dir;
    }

    const std::string tag = lower(element->tagName());
    if (name == "link" || name == "any-link") return (tag == "a" || tag == "area") && element->hasAttribute("href");
    if (name == "checked") {
        if (tag == "option") {
            DOMElement* owner = optionOwner(element);
            if (!owner) return element->hasAttribute("selected");
            const long index = selectedIndex(owner);
            const auto options = selectOptions(owner);
            if (owner->hasAttribute("multiple")) return element->hasAttribute("selected");
            return index >= 0 && static_cast<size_t>(index) < options.size() && options[static_cast<size_t>(index)] == element;
        }
        return tag == "input" && isCheckable(element) && formControlChecked(element);
    }
    if (name == "disabled" || name == "enabled") {
        const bool control = isSubmittable(tag) || tag == "button" || tag == "option" || tag == "optgroup" || tag == "fieldset";
        return control && isDisabledControl(element) == (name == "disabled");
    }
    if (name == "required" || name == "optional")
        return isSubmittable(tag) && element->hasAttribute("required") == (name == "required");
    if (name == "placeholder-shown")
        return (tag == "input" || tag == "textarea") && element->hasAttribute("placeholder") && formControlValue(element).empty();
    if (name == "read-write" || name == "read-only") {
        bool editable = isMutableTextField(element, tag);
        for (DOMElement* e = element; e && !editable; e = asElement(e->parentNode())) {
            if (!e->hasAttribute("contenteditable")) continue;
            editable = lower(e->getAttribute("contenteditable")) != "false";
            break;
        }
        return editable == (name == "read-write");
    }
    if (name == "valid" || name == "invalid") {
        if (!isSubmittable(tag) && tag != "form" && tag != "fieldset") return false;
        return isInvalidControl(element, tag) == (name == "invalid");
    }
    if (name == "in-range" || name == "out-of-range") {
        if (tag != "input") return false;
        bool limited;
        const int state = rangeState(element, limited);
        return limited && (state == 0) == (name == "in-range");
    }
    if (name == "default") {
        if (tag == "option") return element->hasAttribute("selected");
        return tag == "input" && isCheckable(element) && element->hasAttribute("checked");
    }
    if (name == "open") return (tag == "details" || tag == "dialog") && element->hasAttribute("open");
    if (name == "indeterminate") return tag == "progress" && !element->hasAttribute("value");
    if (name == "muted") return (tag == "video" || tag == "audio") && element->hasAttribute("muted");
    // Known, and never so here: :visited (no history styling), :autofill,
    // :fullscreen, :target, :user-invalid, :playing ...
    return false;
}

// =============================================================================
// Index
// =============================================================================

void CSSCascade::indexSelector(const ComplexSelector& selector, GroupRef ref, SelectorIndex& into) {
    // The names the element must have: one list is enough, the most
    // selective. Filed under each, a rule like "a.external" was tested
    // against every link on the page. ":is(.a)" and ":where(.a)" with one
    // selector need that one's names as well.
    const CompoundSelector* key = selector.compounds.empty() ? nullptr : &selector.compounds.back();
    while (key) {
        if (!key->ids.empty()) return into.byId[key->ids[0]].push_back(ref);
        if (!key->classes.empty()) return into.byClass[key->classes[0]].push_back(ref);
        if (!key->tag.empty()) return into.byTag[key->tag].push_back(ref);
        const CompoundSelector* inner = nullptr;
        for (const PseudoClassTest& t : key->pseudoClasses) {
            if ((t.name == "is" || t.name == "where") && t.selectors && t.selectors->size() == 1) {
                inner = &t.selectors->front().compounds.back();
                break;
            }
        }
        key = inner;
    }
    into.universal.push_back(ref);
}

} // namespace Zepra::WebCore
