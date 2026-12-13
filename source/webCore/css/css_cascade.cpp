// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * css_cascade.cpp - CSS Cascade Implementation
 * 
 * Implements the CSS cascade algorithm per W3C spec:
 * https://www.w3.org/TR/css-cascade-5/
 * 
 * 1. Collect matching rules for element
 * 2. Sort by cascade order (origin, specificity, source order)
 * 3. Resolve cascaded values
 */

#include "css/css_engine.hpp"
#include "browser/dom.hpp"
#include "dom/form_controls.hpp"
#include <algorithm>
#include <cctype>
#include <iostream>
#include <sstream>

namespace Zepra::WebCore {

// A character of a CSS name: ASCII letters, digits, - and _, and any
// non-ASCII character (each byte of its UTF-8 form): ".café", "#über"
static bool identChar(char c) {
    unsigned char u = static_cast<unsigned char>(c);
    return std::isalnum(u) || c == '-' || c == '_' || u >= 0x80;
}

InteractionState& interactionState() {
    static InteractionState state;
    return state;
}

bool setForcedPseudoClass(DOMElement* element, ForcedPseudo which, bool on) {
    if (!element) return false;
    const unsigned bit = static_cast<unsigned>(which);
    auto& forced = interactionState().forced;
    auto it = std::find_if(forced.begin(), forced.end(),
                           [element](const InteractionState::ForcedEntry& e) { return e.element == element; });
    const unsigned before = it == forced.end() ? 0u : it->states;
    const unsigned after = on ? (before | bit) : (before & ~bit);
    if (after == before) return false;
    if (it == forced.end()) {
        InteractionState::ForcedEntry entry;
        entry.element = element;
        it = forced.insert(forced.end(), entry);
    }
    it->states = after;
    if (after == 0) forced.erase(it);
    // Styles change without a DOM change: the browser restyles on a new version
    noteDomMutation();
    return true;
}

unsigned forcedPseudoClasses(const DOMElement* element) {
    if (!element) return 0;
    for (const auto& e : interactionState().forced) {
        if (e.element == element) return e.states;
    }
    return 0;
}

bool clearForcedPseudoClasses() {
    auto& forced = interactionState().forced;
    if (forced.empty()) return false;
    forced.clear();
    noteDomMutation();
    return true;
}

// Whether a forced entry's element is in the tree under `root`. Found by
// walking down from the root, so a destroyed element is never dereferenced;
// the answer holds until the DOM next changes.
static bool forcedEntryInTree(const InteractionState::ForcedEntry& entry, const DOMNode* root) {
    const uint64_t version = domMutationVersion();
    if (entry.checkedRoot != root || entry.checkedVersion != version) {
        entry.checkedRoot = root;
        entry.checkedVersion = version;
        entry.inTree = root->contains(entry.element);
    }
    return entry.inTree;
}

// ============================================================================
// MatchedRule comparison (cascade ordering)
// ============================================================================

bool MatchedRule::operator<(const MatchedRule& other) const {
    // 1. Origin (lower origins have lower priority)
    // UserAgent < User < Author (normal)
    // Author!important > User!important > UserAgent!important
    if (origin != other.origin) {
        return static_cast<int>(origin) < static_cast<int>(other.origin);
    }

    // 2. Cascade layer (CSS Cascade 5 §6.4): later layers win, unlayered last
    if (layer != other.layer) return layer < other.layer;
    
    // 2. Specificity (higher specificity wins)
    // Compare (a, b, c) tuple: IDs, Classes, Elements
    if (specificity.a != other.specificity.a) {
        return specificity.a < other.specificity.a;
    }
    if (specificity.b != other.specificity.b) {
        return specificity.b < other.specificity.b;
    }
    if (specificity.c != other.specificity.c) {
        return specificity.c < other.specificity.c;
    }
    
    // 3. Source order (later declarations win)
    return order < other.order;
}

// ============================================================================
// CSSCascade - Rule Collection and Sorting
// ============================================================================

std::vector<MatchedRule> CSSCascade::collectMatchingRules(
    DOMElement* element,
    const std::vector<CSSStyleSheet*>& stylesheets,
    StyleOrigin origin
) {
    std::vector<MatchedRule> matched;
    size_t ruleOrder = 0;
    
    if (!element) return matched;
    
    // Iterate all stylesheets
    for (const auto* sheet : stylesheets) {
        if (!sheet || !sheet->cssRules()) continue;
        
        // Iterate all rules in stylesheet
        CSSRuleList* rules = sheet->cssRules();
        for (size_t i = 0; i < rules->length(); i++) {
            const CSSRule* rule = rules->item(i);
            
            // Only process style rules
            const CSSStyleRule* styleRule = dynamic_cast<const CSSStyleRule*>(rule);
            if (!styleRule) continue;
            
            // Check if selector matches this element
            if (styleRule->mediaMatches() && styleRule->containerMatches(element) &&
                selectorMatches(element, styleRule->selectorText())) {
                MatchedRule match;
                match.rule = styleRule;
                match.origin = origin;
                match.specificity = matchingSpecificity(element, styleRule->selectorText());
                match.order = ruleOrder++;
                
                matched.push_back(match);
            }
        }
    }
    
    return matched;
}

std::vector<MatchedRule> CSSCascade::collectMatchingRulesWithOrigins(
    DOMElement* element,
    const std::vector<std::pair<CSSStyleSheet*, StyleOrigin>>& sheets
) {
    std::vector<MatchedRule> matched;
    
    if (!element) return matched;
    
    // Build index on first call (or after invalidation)
    if (!indexed_) {
        buildIndex(sheets);
    }
    
    // The rules for the element, or for the pseudo-element being matched
    const SelectorIndex* index = &index_;
    if (!pseudoElement_.empty()) {
        auto found = pseudoIndex_.find(pseudoElement_);
        if (found == pseudoIndex_.end()) return matched;
        index = &found->second;
    }

    // Each candidate is one group of a rule: a rule is matched when any of
    // its groups is, with the highest specificity among those
    std::vector<int> ownSlots;
    std::vector<uint32_t> ownTouched;
    const bool nested = matchingRules_;
    std::vector<int>& ruleSlots = nested ? ownSlots : ruleSlots_;
    std::vector<uint32_t>& touched = nested ? ownTouched : touchedSlots_;
    if (ruleSlots.size() != indexedRules_.size()) ruleSlots.assign(indexedRules_.size(), -1);
    touched.clear();
    matchingRules_ = true;
    auto tryMatch = [&](GroupRef ref) {
        if (ref.rule >= indexedRules_.size()) return;
        int at = ruleSlots[ref.rule];
        if (at == -2) return;
        const auto& ir = indexedRules_[ref.rule];
        const SelectorGroup& group = ir.groups[ref.group];
        if (at >= 0 && !(matched[at].specificity < group.specificity)) return;
        if (!groupMatches(element, group)) return;
        if (at >= 0) {
            matched[at].specificity = group.specificity;
            return;
        }
        touched.push_back(ref.rule);
        // The selector first: it rules out most candidates, and media
        // queries are evaluated anew on each call
        if (!ir.rule->mediaMatches() || !ir.rule->containerMatches(element)) {
            ruleSlots[ref.rule] = -2;
            return;
        }
        MatchedRule match;
        match.rule = ir.rule;
        match.origin = ir.origin;
        match.specificity = group.specificity;
        match.order = ir.order;
        match.layer = ir.layer;
        ruleSlots[ref.rule] = static_cast<int>(matched.size());
        matched.push_back(match);
    };
    
    // Lookup by element's classes
    const std::string& classes = element->attributeRef("class");
    if (!classes.empty() && !index->byClass.empty()) {
        std::string cls;
        for (size_t i = 0, n = classes.size(); i < n;) {
            while (i < n && std::isspace(static_cast<unsigned char>(classes[i]))) i++;
            size_t start = i;
            while (i < n && !std::isspace(static_cast<unsigned char>(classes[i]))) i++;
            if (i == start) break;
            cls.assign(classes, start, i - start);
            auto it = index->byClass.find(cls);
            if (it != index->byClass.end()) {
                for (GroupRef ref : it->second) tryMatch(ref);
            }
        }
    }
    
    // Lookup by tag name
    std::string tag = element->tagName();
    std::transform(tag.begin(), tag.end(), tag.begin(), ::tolower);
    {
        auto it = index->byTag.find(tag);
        if (it != index->byTag.end()) {
            for (GroupRef ref : it->second) tryMatch(ref);
        }
    }
    
    // Lookup by ID
    const std::string& id = element->attributeRef("id");
    if (!id.empty()) {
        auto it = index->byId.find(id);
        if (it != index->byId.end()) {
            for (GroupRef ref : it->second) tryMatch(ref);
        }
    }
    
    // Always check universal/complex selectors
    for (GroupRef ref : index->universal) tryMatch(ref);
    for (uint32_t rule : touched) ruleSlots[rule] = -1;
    matchingRules_ = nested;
    return matched;
}

void CSSCascade::buildIndex(
    const std::vector<std::pair<CSSStyleSheet*, StyleOrigin>>& sheets
) {
    index_.byClass.clear();
    index_.byTag.clear();
    index_.byId.clear();
    index_.universal.clear();
    pseudoIndex_.clear();
    indexedRules_.clear();
    
    size_t ruleOrder = 0;
    auto ranks = layerRanks(sheets);
    
    for (const auto& [sheet, origin] : sheets) {
        if (!sheet || !sheet->cssRules()) continue;
        
        CSSRuleList* rules = sheet->cssRules();
        size_t ruleCount = rules->length();
        
        for (size_t i = 0; i < ruleCount; i++) {
            const CSSRule* rule = rules->item(i);
            const CSSStyleRule* styleRule = dynamic_cast<const CSSStyleRule*>(rule);
            if (!styleRule) continue;
            
            size_t ruleIdx = indexedRules_.size();
            unsigned layer = MatchedRule::kUnlayered;
            if (!styleRule->layer().empty()) {
                auto rank = ranks.find(styleRule->layer());
                if (rank != ranks.end()) layer = rank->second;
            }
            indexedRules_.push_back({styleRule, origin, ruleOrder++, layer, {}});
            // Index every selector of a list ("td, th"), not just the last
            const std::string& text = styleRule->selectorText();
            size_t partStart = 0;
            int depth = 0;
            for (size_t c = 0; c <= text.size(); c++) {
                char ch = c < text.size() ? text[c] : ',';
                if (ch == '(' || ch == '[') depth++;
                else if ((ch == ')' || ch == ']') && depth > 0) depth--;
                else if (ch == ',' && depth == 0) {
                    std::string part = text.substr(partStart, c - partStart);
                    size_t b = part.find_first_not_of(" \t\n\r");
                    if (b != std::string::npos) {
                        size_t e = part.find_last_not_of(" \t\n\r");
                        std::string group = part.substr(b, e - b + 1);
                        SelectorGroup split;
                        split.pseudoElement = splitPseudoElement(group, split.selector);
                        // A group ending in a pseudo-element styles only that:
                        // it is looked up when that pseudo-element is matched
                        GroupRef ref{static_cast<uint32_t>(ruleIdx),
                                     static_cast<uint32_t>(indexedRules_[ruleIdx].groups.size())};
                        indexSelector(group, ref,
                                      split.pseudoElement.empty() ? index_ : pseudoIndex_[split.pseudoElement]);
                        split.specificity = calculateSpecificity(group);
                        if (!split.selector.empty())
                            split.tokens = std::make_shared<const GroupTokens>(parseGroupTokens(split.selector));
                        indexedRules_[ruleIdx].groups.push_back(std::move(split));
                    }
                    partStart = c + 1;
                }
            }
        }
    }
    
    indexed_ = true;
}

void CSSCascade::indexSelector(const std::string& selector, GroupRef ruleIdx, SelectorIndex& into) {
    // Extract the rightmost (key) compound selector for indexing.
    // For "div > .foo .bar" the key selector is ".bar".
    // We extract class, id, and tag tokens from the rightmost part.
    
    // Find rightmost compound: split by whitespace and combinators, take last
    std::string key;
    size_t last = selector.size();
    // Walk backwards past trailing whitespace
    while (last > 0 && (selector[last-1] == ' ' || selector[last-1] == '\t')) last--;
    // Walk backwards to find start of last compound selector
    size_t start = last;
    int parenDepth = 0;
    while (start > 0) {
        char c = selector[start - 1];
        if (c == ')') { parenDepth++; start--; continue; }
        if (c == '(') { parenDepth--; start--; continue; }
        if (parenDepth > 0) { start--; continue; }
        if (c == ' ' || c == '>' || c == '+' || c == '~') break;
        start--;
    }
    key = selector.substr(start, last - start);
    
    // Now extract tokens from key selector
    std::string id, klass, tag;
    size_t k = 0;
    size_t klen = key.size();
    
    while (k < klen) {
        if (key[k] == '.') {
            // Class selector
            k++;
            std::string className;
            while (k < klen) {
                if (key[k] == '\\' && k + 1 < klen) {
                    className += key[k + 1];
                    k += 2;
                } else if (identChar(key[k])) {
                    className += key[k];
                    k++;
                } else {
                    break;
                }
            }
            if (!className.empty() && klass.empty()) klass = className;
        } else if (key[k] == '#') {
            // ID selector
            k++;
            std::string idVal;
            while (k < klen && identChar(key[k])) {
                idVal += key[k++];
            }
            // An escaped id ("#a\\:b") is not read whole here: not a key
            if (!idVal.empty() && !(k < klen && key[k] == '\\')) id = idVal;
        } else if (key[k] == '[' || key[k] == ':') {
            // Attribute or pseudo selector — skip over
            if (key[k] == '[') {
                while (k < klen && key[k] != ']') k++;
                if (k < klen) k++;
            } else {
                k++;
                if (k < klen && key[k] == ':') k++; // pseudo-element
                while (k < klen && (std::isalnum(key[k]) || key[k] == '-')) k++;
                if (k < klen && key[k] == '(') {
                    int depth = 1; k++;
                    while (k < klen && depth > 0) {
                        if (key[k] == '(') depth++;
                        else if (key[k] == ')') depth--;
                        k++;
                    }
                }
            }
        } else if (key[k] == '*') {
            k++;
        } else if (identChar(key[k])) {
            // Tag selector
            std::string tagName;
            while (k < klen && identChar(key[k])) {
                tagName += key[k++];
            }
            std::transform(tagName.begin(), tagName.end(), tagName.begin(), ::tolower);
            tag = tagName;
        } else {
            k++;
        }
    }
    
    // The element must have every one of them, so one list is enough: the
    // most selective. Filed under each, a rule like "a.external" was tested
    // against every link on the page.
    if (!id.empty()) into.byId[id].push_back(ruleIdx);
    else if (!klass.empty()) into.byClass[klass].push_back(ruleIdx);
    else if (!tag.empty()) into.byTag[tag].push_back(ruleIdx);
    else into.universal.push_back(ruleIdx);
}

std::unordered_map<std::string, unsigned> CSSCascade::layerRanks(
    const std::vector<std::pair<CSSStyleSheet*, StyleOrigin>>& sheets) {
    // The layer tree in first-declaration order: a path's parents are
    // declared with it ("a.b" declares "a" first)
    struct Node {
        std::string path;
        std::vector<size_t> children;
    };
    std::vector<Node> nodes(1);  // nodes[0]: the root (unlayered)
    std::unordered_map<std::string, size_t> byPath;
    for (const auto& [sheet, origin] : sheets) {
        if (!sheet) continue;
        for (const std::string& name : sheet->layerNames()) {
            size_t parent = 0;
            size_t pos = 0;
            while (pos <= name.size()) {
                size_t dot = name.find('.', pos);
                if (dot == std::string::npos) dot = name.size();
                std::string path = name.substr(0, dot);
                auto it = byPath.find(path);
                if (it == byPath.end()) {
                    nodes.push_back({path, {}});
                    it = byPath.emplace(path, nodes.size() - 1).first;
                    nodes[parent].children.push_back(it->second);
                }
                parent = it->second;
                pos = dot + 1;
            }
        }
    }
    // Post-order: sublayers rank before the layer's own rules
    std::unordered_map<std::string, unsigned> ranks;
    unsigned next = 0;
    std::vector<std::pair<size_t, size_t>> stack = {{0, 0}};  // node, next child
    while (!stack.empty()) {
        auto& [node, child] = stack.back();
        if (child < nodes[node].children.size()) {
            size_t c = nodes[node].children[child++];
            stack.push_back({c, 0});
            continue;
        }
        if (node != 0) ranks[nodes[node].path] = next++;
        stack.pop_back();
    }
    return ranks;
}

std::vector<const MatchedRule*> CSSCascade::importantOrder(const std::vector<MatchedRule>& sorted,
                                                           StyleOrigin origin) {
    std::vector<const MatchedRule*> out;
    for (const auto& match : sorted) {
        if (match.origin == origin && match.rule && match.rule->style() && match.rule->style()->hasImportant())
            out.push_back(&match);
    }
    // Stable: within a layer the normal order (specificity, then source) stays
    std::stable_sort(out.begin(), out.end(), [](const MatchedRule* a, const MatchedRule* b) {
        return a->layer > b->layer;
    });
    return out;
}

Selector::Specificity CSSCascade::matchingSpecificity(DOMElement* element, const std::string& selectorList) {
    // Groups at top-level commas
    std::vector<std::string> groups;
    int depth = 0;
    size_t start = 0;
    for (size_t i = 0; i <= selectorList.size(); i++) {
        char c = i < selectorList.size() ? selectorList[i] : ',';
        if (c == '(' || c == '[') depth++;
        else if ((c == ')' || c == ']') && depth > 0) depth--;
        else if (c == ',' && depth == 0) {
            groups.push_back(selectorList.substr(start, i - start));
            start = i + 1;
        }
    }
    if (groups.size() <= 1) return calculateSpecificity(selectorList);
    Selector::Specificity best = {0, 0, 0};
    bool any = false;
    for (const auto& group : groups) {
        if (element && !selectorMatches(element, group)) continue;
        Selector::Specificity spec = calculateSpecificity(group);
        if (!any || best < spec) best = spec;
        any = true;
    }
    return best;
}

void CSSCascade::sortByCascade(std::vector<MatchedRule>& rules) {
    // Sort using operator< which implements cascade ordering
    std::sort(rules.begin(), rules.end());
}

std::optional<std::string> CSSCascade::cascadedValue(
    const std::string& property,
    const std::vector<MatchedRule>& rules
) {
    // Iterate rules in reverse (highest priority last due to sort order)
    for (auto it = rules.rbegin(); it != rules.rend(); ++it) {
        if (!it->rule || !it->rule->style()) continue;
        
        std::string value = it->rule->style()->getPropertyValue(property);
        if (!value.empty()) {
            return value;
        }
    }
    
    return std::nullopt;
}

// ============================================================================
// Helper: Selector Matching (simplified)
// ============================================================================

const std::vector<CSSCascade::ListGroup>& CSSCascade::selectorListGroups(const std::string& selector) {
    auto cached = selectorListCache_.find(selector);
    if (cached != selectorListCache_.end()) return cached->second;
    if (selectorListCache_.size() > 50000) selectorListCache_.clear();
    std::vector<ListGroup>& groups = selectorListCache_[selector];
    size_t start = selector.find_first_not_of(" \t\n\r");
    if (start == std::string::npos) return groups;
    size_t end = selector.find_last_not_of(" \t\n\r");
    const std::string sel = selector.substr(start, end - start + 1);
    size_t depth = 0, groupStart = 0;
    for (size_t i = 0; i <= sel.size(); i++) {
        if (i < sel.size() && sel[i] == '(') depth++;
        else if (i < sel.size() && sel[i] == ')' && depth > 0) depth--;
        else if ((i == sel.size() || sel[i] == ',') && depth == 0) {
            std::string group = sel.substr(groupStart, i - groupStart);
            size_t gs = group.find_first_not_of(" \t\n\r");
            size_t ge = group.find_last_not_of(" \t\n\r");
            if (gs != std::string::npos) {
                ListGroup entry;
                entry.group = group.substr(gs, ge - gs + 1);
                entry.pseudoElement = splitPseudoElement(entry.group, entry.rest);
                groups.push_back(std::move(entry));
            }
            groupStart = i + 1;
        }
    }
    return groups;
}

bool CSSCascade::selectorMatches(DOMElement* element, const std::string& selector) {
    if (!element) return false;
    // Each group of "div, .class, #id" is tested on its own: any one matching is a match
    for (const ListGroup& entry : selectorListGroups(selector)) {
        if (pseudoElement_.empty()) {
            if (selectorGroupMatches(element, entry.group)) return true;
            continue;
        }
        // For a pseudo-element: the group must end in it, and the rest (with
        // :is()/:not() inside it) is matched against the element as usual
        if (entry.pseudoElement != pseudoElement_) continue;
        std::string saved;
        saved.swap(pseudoElement_);
        bool matched = entry.rest.empty() || selectorGroupMatches(element, entry.rest);
        pseudoElement_.swap(saved);
        if (matched) return true;
    }
    return false;
}

bool CSSCascade::groupMatches(DOMElement* element, const SelectorGroup& group) {
    if (!element) return false;
    auto groupMatch = [&] {
        return group.tokens ? selectorGroupMatches(element, *group.tokens) : selectorGroupMatches(element, group.selector);
    };
    if (pseudoElement_.empty()) {
        // A group ending in a pseudo-element styles that, not the element
        return group.pseudoElement.empty() && !group.selector.empty() && groupMatch();
    }
    if (group.pseudoElement != pseudoElement_) return false;
    std::string saved;
    saved.swap(pseudoElement_);
    bool matched = group.selector.empty() || groupMatch();
    pseudoElement_.swap(saved);
    return matched;
}

std::string CSSCascade::splitPseudoElement(const std::string& group, std::string& rest) {
    rest = group;
    // The last colon outside brackets and parentheses
    size_t colon = std::string::npos;
    int depth = 0;
    bool inBracket = false;
    for (size_t i = 0; i < group.size(); i++) {
        char c = group[i];
        if (c == '[') inBracket = true;
        else if (c == ']') inBracket = false;
        else if (!inBracket && c == '(') depth++;
        else if (!inBracket && c == ')' && depth > 0) depth--;
        else if (!inBracket && depth == 0 && c == ':') colon = i;
    }
    if (colon == std::string::npos) return "";
    std::string name = group.substr(colon + 1);
    for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (char c : name) {
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-') return "";
    }
    bool doubleColon = colon > 0 && group[colon - 1] == ':';
    bool legacy = name == "before" || name == "after" || name == "first-line" || name == "first-letter";
    if (!doubleColon && !legacy) return "";   // a pseudo-class (p:hover)
    size_t start = doubleColon ? colon - 1 : colon;
    rest = group.substr(0, start);
    size_t e = rest.find_last_not_of(" \t\n\r");
    rest = e == std::string::npos ? "" : rest.substr(0, e + 1);
    return name;
}

// A selector group split into compound parts and combinators, parsed once
const CSSCascade::GroupTokens& CSSCascade::groupTokens(const std::string& selector) {
    auto cached = groupTokenCache_.find(selector);
    if (cached != groupTokenCache_.end()) return cached->second;
    if (groupTokenCache_.size() > 50000) groupTokenCache_.clear();
    return groupTokenCache_[selector] = parseGroupTokens(selector);
}

CSSCascade::GroupTokens CSSCascade::parseGroupTokens(const std::string& selector) {
    GroupTokens tokens;
    // Tokenize selector into parts separated by combinators
    // "div > .class p.item" → ["div", ">", ".class", " ", "p.item"]
    std::vector<std::string>& parts = tokens.parts;
    std::vector<char>& combinators = tokens.combinators; // ' ' = descendant, '>' = child
    
    size_t i = 0;
    size_t len = selector.size();
    while (i < len) {
        // Skip whitespace
        while (i < len && (selector[i] == ' ' || selector[i] == '\t')) i++;
        if (i >= len) break;
        
        // A combinator with nothing to its left (">p", "a > > b") is invalid. Without
        // this check the part reader below stopped on it without moving, and this
        // loop never ended: one such selector froze the page.
        if ((selector[i] == '>' || selector[i] == '+' || selector[i] == '~') &&
            (parts.empty() || combinators.size() >= parts.size())) {
            tokens.valid = false;
            return tokens;
        }

        // Check for combinator
        if (!parts.empty() && (selector[i] == '>' || selector[i] == '+' || selector[i] == '~')) {
            char comb = selector[i];
            i++;
            while (i < len && (selector[i] == ' ' || selector[i] == '\t')) i++;
            combinators.push_back(comb);
            continue;
        }
        
        // Read compound selector part
        size_t partStart = i;
        while (i < len && selector[i] != ' ' && selector[i] != '\t' && 
               selector[i] != '>' && selector[i] != '+' && selector[i] != '~') {
            if (selector[i] == '[') {
                while (i < len && selector[i] != ']') i++;
                if (i < len) i++;
            } else if (selector[i] == '(') {
                int depth = 1;
                i++;
                while (i < len && depth > 0) {
                    if (selector[i] == '(') depth++;
                    else if (selector[i] == ')') depth--;
                    i++;
                }
            } else {
                i++;
            }
        }
        
        if (i > partStart) {
            std::string part = selector.substr(partStart, i - partStart);
            if (!parts.empty() && combinators.size() < parts.size()) {
                combinators.push_back(' '); // implicit descendant combinator
            }
            parts.push_back(part);
        }
    }
    tokens.keys.reserve(parts.size());
    for (const std::string& part : parts) tokens.keys.push_back(parseCompoundKey(part));
    // A part followed by a descendant or child combinator is matched on an
    // ancestor of the element (a sibling's ancestors are the element's too)
    for (size_t p = 0; p + 1 < parts.size() && p < combinators.size(); p++) {
        if (combinators[p] != ' ' && combinators[p] != '>') continue;
        const CompoundKey& key = tokens.keys[p];
        if (!key.usable) continue;
        if (!key.tag.empty()) tokens.ancestorHashes.push_back(AncestorFilter::hash('t', key.tag.data(), key.tag.size()));
        if (!key.id.empty()) tokens.ancestorHashes.push_back(AncestorFilter::hash('#', key.id.data(), key.id.size()));
        for (const std::string& name : key.classes) {
            if (!name.empty()) tokens.ancestorHashes.push_back(AncestorFilter::hash('.', name.data(), name.size()));
        }
    }
    return tokens;
}

uint64_t CSSCascade::AncestorFilter::hash(char kind, const char* text, size_t length) {
    // FNV-1a over the kind and the text
    uint64_t h = 1469598103934665603ull;
    h = (h ^ static_cast<unsigned char>(kind)) * 1099511628211ull;
    for (size_t i = 0; i < length; i++) h = (h ^ static_cast<unsigned char>(text[i])) * 1099511628211ull;
    return h ^ (h >> 29);
}

const CSSCascade::AncestorFilter& CSSCascade::ancestorFilterFor(const DOMElement* element) {
    const uint64_t version = domMutationVersion();
    if (ancestorFilter_.element == element && ancestorFilter_.domVersion == version) return ancestorFilter_;
    ancestorFilter_ = AncestorFilter();
    ancestorFilter_.element = element;
    ancestorFilter_.domVersion = version;
    // The ancestors the matcher walks: parent elements up to the root
    for (DOMNode* n = element ? element->parentNode() : nullptr; n && n->nodeType() == NodeType::Element;
         n = n->parentNode()) {
        const auto* a = static_cast<const DOMElement*>(n);
        std::string tag = a->tagName();
        for (char& c : tag) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        ancestorFilter_.add(AncestorFilter::hash('t', tag.data(), tag.size()));
        const std::string& id = a->attributeRef("id");
        if (!id.empty()) ancestorFilter_.add(AncestorFilter::hash('#', id.data(), id.size()));
        const std::string& classes = a->attributeRef("class");
        for (size_t i = 0, len = classes.size(); i < len;) {
            while (i < len && std::isspace(static_cast<unsigned char>(classes[i]))) i++;
            size_t start = i;
            while (i < len && !std::isspace(static_cast<unsigned char>(classes[i]))) i++;
            if (i > start) ancestorFilter_.add(AncestorFilter::hash('.', classes.data() + start, i - start));
        }
    }
    return ancestorFilter_;
}

// The tag, id and classes a compound selector names, parsed once
const CSSCascade::CompoundKey& CSSCascade::compoundKey(const std::string& compound) {
    auto cached = compoundKeyCache_.find(compound);
    if (cached != compoundKeyCache_.end()) return cached->second;
    if (compoundKeyCache_.size() > 50000) compoundKeyCache_.clear();
    return compoundKeyCache_[compound] = parseCompoundKey(compound);
}

CSSCascade::CompoundKey CSSCascade::parseCompoundKey(const std::string& compound) {
    CompoundKey key;
    // Anything but a tag, #id and .classes (attributes, pseudo-classes, *,
    // escapes, characters outside [A-Za-z0-9_-]) needs compoundMatches
    if (compound.empty()) key.complete = false;
    auto word = identChar;
    size_t i = 0, len = compound.size();
    while (i < len) {
        char c = compound[i];
        if (c == '\\') { key.usable = false; key.complete = false; break; }
        if (c == '[') {
            key.complete = false;
            while (i < len && compound[i] != ']') i++;
            i++;
        } else if (c == '(') {
            key.complete = false;
            int depth = 0;
            for (; i < len; i++) {
                if (compound[i] == '(') depth++;
                else if (compound[i] == ')' && --depth == 0) { i++; break; }
            }
        } else if (c == '#' || c == '.') {
            size_t s0 = ++i;
            while (i < len && word(compound[i])) i++;
            if (i < len && compound[i] == '\\') { key.usable = false; key.complete = false; break; }
            std::string name = compound.substr(s0, i - s0);
            if (name.empty()) key.complete = false;
            if (c == '#') key.id = name; else key.classes.push_back(name);
        } else if (c == ':') {
            key.complete = false;
            while (i < len && compound[i] == ':') i++;
            while (i < len && word(compound[i])) i++;   // its argument: the '(' branch
        } else if (i == 0 && word(c)) {
            size_t s0 = i;
            while (i < len && word(compound[i])) i++;
            key.tag = compound.substr(s0, i - s0);
            for (char& ch : key.tag) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        } else {
            key.complete = false;
            i++;
        }
    }
    return key;
}

// Match a single selector group (no commas) — handles combinators
bool CSSCascade::selectorGroupMatches(DOMElement* element, const std::string& selector) {
    if (!element || selector.empty()) return false;
    return selectorGroupMatches(element, groupTokens(selector));
}

bool CSSCascade::selectorGroupMatches(DOMElement* element, const GroupTokens& tokens) {
    if (!element) return false;
    if (!tokens.valid) return false;
    const std::vector<std::string>& parts = tokens.parts;
    const std::vector<char>& combinators = tokens.combinators;

    if (parts.empty()) return false;
    
    // Single compound selector — no combinators
    if (parts.size() == 1) {
        return compoundSelectorMatches(element, parts[0], tokens.keys[0]);
    }
    
    // An ancestor the selector needs is missing: no walk up the tree. (In
    // a shadow tree the walk goes on to the host; it is not filtered.)
    if (!tokens.ancestorHashes.empty() && !shadowScope_) {
        const AncestorFilter& filter = ancestorFilterFor(element);
        for (uint64_t h : tokens.ancestorHashes) {
            if (!filter.mayContain(h)) return false;
        }
    }

    // Match rightmost part against element, then walk up for combinators
    if (!compoundSelectorMatches(element, parts.back(), tokens.keys.back())) return false;
    
    DOMElement* current = element;
    for (int p = (int)parts.size() - 2; p >= 0; p--) {
        char comb = (p < (int)combinators.size()) ? combinators[p] : ' ';
        
        if (comb == '>') {
            // Child combinator — parent must match
            DOMNode* parentNode = current->parentNode();
            current = parentNode ? dynamic_cast<DOMElement*>(parentNode) : nullptr;
            // From the top of a shadow tree its rules reach the host (:host > x)
            if (!current && shadowScope_ && parentNode == shadowScope_) current = shadowScope_->host();
            if (!current || !compoundSelectorMatches(current, parts[p], tokens.keys[p])) return false;
        } else if (comb == '+') {
            // Adjacent sibling combinator — previous element sibling must match
            DOMNode* prev = current->previousSibling();
            while (prev && !dynamic_cast<DOMElement*>(prev)) prev = prev->previousSibling();
            current = prev ? dynamic_cast<DOMElement*>(prev) : nullptr;
            if (!current || !compoundSelectorMatches(current, parts[p], tokens.keys[p])) return false;
        } else if (comb == '~') {
            // General sibling combinator — any preceding element sibling must match
            DOMNode* sib = current->previousSibling();
            bool found = false;
            while (sib) {
                auto* sibEl = dynamic_cast<DOMElement*>(sib);
                if (sibEl && compoundSelectorMatches(sibEl, parts[p], tokens.keys[p])) {
                    current = sibEl;
                    found = true;
                    break;
                }
                sib = sib->previousSibling();
            }
            if (!found) return false;
        } else {
            // Descendant combinator — any ancestor must match
            DOMNode* parentNode = current->parentNode();
            DOMElement* ancestor = parentNode ? dynamic_cast<DOMElement*>(parentNode) : nullptr;
            if (!ancestor && shadowScope_ && parentNode == shadowScope_) ancestor = shadowScope_->host();
            bool found = false;
            while (ancestor) {
                if (compoundSelectorMatches(ancestor, parts[p], tokens.keys[p])) {
                    current = ancestor;
                    found = true;
                    break;
                }
                // The host is the last ancestor a shadow tree's rules see
                if (shadowScope_ && ancestor == shadowScope_->host()) break;
                parentNode = ancestor->parentNode();
                ancestor = parentNode ? dynamic_cast<DOMElement*>(parentNode) : nullptr;
                if (!ancestor && shadowScope_ && parentNode == shadowScope_) ancestor = shadowScope_->host();
            }
            if (!found) return false;
        }
    }
    
    return true;
}

// :has() is among the pseudo-classes below that are not evaluated (they
// match): no DOM change can change what it matches. The targeted restyle
// (style_invalidation.cpp) asks this; it must say true once :has() is.
bool selectorMatcherEvaluatesHas() { return false; }

// Standard pseudo-classes this matcher does not evaluate: they keep matching
// (as before) rather than dropping the rule. Anything else, including every
// vendor-prefixed name, is an unknown pseudo-class and matches nothing.
// An+B (CSS Syntax 3 §6.2): "odd", "even", "7", "2n", "-n+3", "+ n - 1"...
// false when the text is not one
static bool parseAnPlusB(const std::string& text, int& a, int& b) {
    std::string t;
    for (char c : text) {
        if (!std::isspace(static_cast<unsigned char>(c))) t += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    if (t == "odd") { a = 2; b = 1; return true; }
    if (t == "even") { a = 2; b = 0; return true; }
    if (t.empty()) return false;
    size_t n = t.find('n');
    auto parseInt = [](const std::string& s, int& out) {
        if (s.empty()) return false;
        size_t i = (s[0] == '+' || s[0] == '-') ? 1 : 0;
        if (i >= s.size()) return false;
        for (size_t j = i; j < s.size(); j++) if (!std::isdigit(static_cast<unsigned char>(s[j]))) return false;
        try { out = std::stoi(s); } catch (...) { return false; }
        return true;
    };
    if (n == std::string::npos) { a = 0; return parseInt(t, b); }
    std::string coef = t.substr(0, n), rest = t.substr(n + 1);
    if (coef.empty() || coef == "+") a = 1;
    else if (coef == "-") a = -1;
    else if (!parseInt(coef, a)) return false;
    if (rest.empty()) { b = 0; return true; }
    if (rest[0] != '+' && rest[0] != '-') return false;
    return parseInt(rest, b);
}

// Whether the 1-based position `index` is a An+B one for some n >= 0
static bool anPlusBMatches(int a, int b, int index) {
    if (a == 0) return index == b;
    int diff = index - b;
    return diff % a == 0 && diff / a >= 0;
}

static bool isBlank(const std::string& text) {
    return text.find_first_not_of(" \t\n\r\f") == std::string::npos;
}

static bool knownPseudoClass(const std::string& name) {
    static const char* const known[] = {
        "first-of-type", "last-of-type", "only-of-type", "nth-of-type", "nth-last-of-type", "nth-last-child",
        "lang", "dir", "scope", "host", "host-context", "has", "defined", "valid", "invalid", "user-valid",
        "user-invalid", "required", "optional", "in-range", "out-of-range", "autofill", "fullscreen",
        "modal", "popover-open", "picture-in-picture", "playing", "paused", "open", "closed", "blank",
        "current", "past", "future", "local-link", "target-within", "focus-visible", "nth-child", "not",
        "is", "where", "matches", "any", "root", "empty", "first-child", "last-child", "only-child",
    };
    for (const char* k : known) {
        if (name == k) return true;
    }
    return false;
}

// Seen from its shadow tree, the host is featureless: only :host,
// :host() and :host-context() match it (CSS Scoping §3.1)
bool CSSCascade::compoundSelectorMatches(DOMElement* element, const std::string& compound) {
    return compoundSelectorMatches(element, compound, compoundKey(compound));
}

bool CSSCascade::compoundSelectorMatches(DOMElement* element, const std::string& compound, const CompoundKey& key) {
    if (shadowScope_ && !inHostArgument_ && element && element == shadowScope_->host() &&
        compound.find(":host") == std::string::npos) {
        return false;
    }
    if (!element) return false;
    // The tag, id and classes it names rule most elements out without parsing
    if (key.usable) {
        if (!key.id.empty() && element->attributeRef("id") != key.id) return false;
        if (!key.classes.empty()) {
            const std::string& classes = element->attributeRef("class");
            for (const std::string& name : key.classes) {
                bool found = false;
                for (size_t pos = classes.find(name); pos != std::string::npos; pos = classes.find(name, pos + 1)) {
                    bool startOK = pos == 0 || std::isspace(static_cast<unsigned char>(classes[pos - 1]));
                    size_t after = pos + name.size();
                    bool endOK = after >= classes.size() || std::isspace(static_cast<unsigned char>(classes[after]));
                    if (startOK && endOK) { found = true; break; }
                }
                if (!found) return false;
            }
        }
        if (!key.tag.empty()) {
            const std::string& tag = element->tagName();
            if (tag.size() != key.tag.size()) return false;
            for (size_t k = 0; k < tag.size(); k++) {
                if (std::tolower(static_cast<unsigned char>(tag[k])) != key.tag[k]) return false;
            }
        }
        if (key.complete) return true;
    }
    return compoundMatches(element, compound);
}

// Match a compound selector ("div.class#id[attr]") against a single element
bool CSSCascade::compoundMatches(DOMElement* element, const std::string& compound) {
    if (!element || compound.empty()) return false;
    
    // Universal selector
    if (compound == "*") return true;
    
    size_t i = 0;
    size_t len = compound.size();
    
    while (i < len) {
        if (compound[i] == '#') {
            // ID selector
            i++;
            size_t s = i;
            while (i < len && identChar(compound[i])) i++;
            std::string id = compound.substr(s, i - s);
            if (element->attributeRef("id") != id) return false;
        }
        else if (compound[i] == '.') {
            // Class selector — handle CSS escapes (e.g. Tailwind .hover\:bg-blue-500)
            i++;
            std::string className;
            while (i < len) {
                if (compound[i] == '\\' && i + 1 < len) {
                    className += compound[i + 1]; // Escaped character is literal
                    i += 2;
                } else if (identChar(compound[i])) {
                    className += compound[i];
                    i++;
                } else {
                    break;
                }
            }
            const std::string& classes = element->attributeRef("class");
            // Word boundary match
            size_t pos = 0;
            bool found = false;
            while ((pos = classes.find(className, pos)) != std::string::npos) {
                bool startOK = (pos == 0 || classes[pos-1] == ' ');
                bool endOK = (pos + className.length() >= classes.length() || 
                              classes[pos + className.length()] == ' ');
                if (startOK && endOK) { found = true; break; }
                pos++;
            }
            if (!found) return false;
        }
        else if (compound[i] == '[') {
            // Attribute selector (Selectors 4 §6): [a], [a=v], [a~=v], [a|=v],
            // [a^=v], [a$=v], [a*=v]; v quoted or bare; " i" / " s" flags
            i++;
            auto skipSpace = [&] { while (i < len && std::isspace(static_cast<unsigned char>(compound[i]))) i++; };
            skipSpace();
            size_t nameStart = i;
            while (i < len && compound[i] != ']' && compound[i] != '=' && !std::isspace(static_cast<unsigned char>(compound[i])) &&
                   !((compound[i] == '~' || compound[i] == '|' || compound[i] == '^' || compound[i] == '$' || compound[i] == '*') &&
                     i + 1 < len && compound[i + 1] == '=')) {
                i++;
            }
            std::string attrName = compound.substr(nameStart, i - nameStart);
            if (attrName.size() > 1 && attrName[0] == '|') attrName = attrName.substr(1);   // [|a]: no namespace
            for (char& c : attrName) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            skipSpace();
            if (i < len && compound[i] == ']') {
                i++;
                if (!element->hasAttribute(attrName)) return false;
                continue;
            }
            char op = '=';
            if (i < len && compound[i] != '=') op = compound[i++];
            if (i < len && compound[i] == '=') i++;
            skipSpace();
            std::string attrVal;
            if (i < len && (compound[i] == '"' || compound[i] == '\'')) {
                char q = compound[i++];
                while (i < len && compound[i] != q) {
                    if (compound[i] == '\\' && i + 1 < len) i++;
                    attrVal += compound[i++];
                }
                if (i < len) i++;
            } else {
                while (i < len && compound[i] != ']' && !std::isspace(static_cast<unsigned char>(compound[i]))) {
                    if (compound[i] == '\\' && i + 1 < len) i++;
                    attrVal += compound[i++];
                }
            }
            skipSpace();
            bool ignoreCase = false;
            if (i < len && (compound[i] == 'i' || compound[i] == 'I')) { ignoreCase = true; i++; }
            else if (i < len && (compound[i] == 's' || compound[i] == 'S')) i++;
            skipSpace();
            if (i < len && compound[i] == ']') i++;

            if (!element->hasAttribute(attrName)) return false;
            std::string actual = element->attributeRef(attrName);
            if (ignoreCase) {
                for (char& c : actual) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                for (char& c : attrVal) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            bool ok = false;
            switch (op) {
                case '=': ok = actual == attrVal; break;
                case '~': {   // one of its whitespace-separated words
                    if (attrVal.empty() || attrVal.find_first_of(" \t\n\r\f") != std::string::npos) break;
                    size_t p = 0;
                    while (p < actual.size() && !ok) {
                        while (p < actual.size() && std::isspace(static_cast<unsigned char>(actual[p]))) p++;
                        size_t e = p;
                        while (e < actual.size() && !std::isspace(static_cast<unsigned char>(actual[e]))) e++;
                        ok = e > p && actual.compare(p, e - p, attrVal) == 0;
                        p = e;
                    }
                    break;
                }
                case '|': ok = actual == attrVal || actual.compare(0, attrVal.size() + 1, attrVal + "-") == 0; break;
                case '^': ok = !attrVal.empty() && actual.compare(0, attrVal.size(), attrVal) == 0; break;
                case '$': ok = !attrVal.empty() && actual.size() >= attrVal.size() &&
                               actual.compare(actual.size() - attrVal.size(), attrVal.size(), attrVal) == 0; break;
                case '*': ok = !attrVal.empty() && actual.find(attrVal) != std::string::npos; break;
                default: ok = false;
            }
            if (!ok) return false;
        }
        else if (compound[i] == ':') {
            i++;
            bool isPseudoElement = false;
            if (i < len && compound[i] == ':') { isPseudoElement = true; i++; }
            
            // Extract pseudo name
            size_t nameStart = i;
            while (i < len && (std::isalnum(compound[i]) || compound[i] == '-')) i++;
            std::string pseudoName = compound.substr(nameStart, i - nameStart);
            
            // Extract argument if present
            std::string pseudoArg;
            if (i < len && compound[i] == '(') {
                int depth = 1;
                i++;
                size_t argStart = i;
                while (i < len && depth > 0) {
                    if (compound[i] == '(') depth++;
                    else if (compound[i] == ')') depth--;
                    if (depth > 0) i++; else break;
                }
                pseudoArg = compound.substr(argStart, i - argStart);
                if (i < len) i++; // skip ')'
            }
            
            // Pseudo-elements (::before, ::after, and the old one-colon forms)
            // style boxes that aren't generated yet, never the element itself
            if (isPseudoElement || pseudoName == "before" || pseudoName == "after" ||
                pseudoName == "first-line" || pseudoName == "first-letter") {
                return false;
            }
            
            // UI state pseudo-classes: match the live interaction state and the
            // element's attributes (see InteractionState in css_engine.hpp)
            if (pseudoName == "hover" || pseudoName == "active" ||
                pseudoName == "focus" || pseudoName == "focus-visible" ||
                pseudoName == "focus-within") {
                const InteractionState& state = interactionState();
                auto isSelfOrAncestorOf = [element](DOMElement* target) {
                    for (DOMNode* n = target; n; n = n->parentNode()) {
                        if (n == static_cast<DOMNode*>(element)) return true;
                    }
                    return false;
                };
                bool matches = false;
                if (pseudoName == "hover") {
                    matches = state.hovered && isSelfOrAncestorOf(state.hovered);
                } else if (pseudoName == "active") {
                    matches = state.active && isSelfOrAncestorOf(state.active);
                } else if (pseudoName == "focus-within") {
                    matches = state.focused && isSelfOrAncestorOf(state.focused);
                } else {
                    matches = state.focused == element;
                }
                // DevTools-forced states: :hover, :active and :focus-within
                // also match the forced element's ancestors, :focus only it
                if (!matches && !state.forced.empty()) {
                    const bool selfOnly = pseudoName == "focus" || pseudoName == "focus-visible";
                    const unsigned bit = static_cast<unsigned>(
                        pseudoName == "hover" ? ForcedPseudo::Hover :
                        pseudoName == "active" ? ForcedPseudo::Active : ForcedPseudo::Focus);
                    const DOMNode* root = element;
                    while (root->parentNode()) root = root->parentNode();
                    for (const auto& entry : state.forced) {
                        if (!(entry.states & bit)) continue;
                        if (selfOnly ? entry.element != element
                                     : !forcedEntryInTree(entry, root) || !isSelfOrAncestorOf(entry.element)) {
                            continue;
                        }
                        matches = true;
                        break;
                    }
                }
                if (!matches) return false;
                continue;
            }
            if (pseudoName == "popover-open") {
                // A popover in the showing state (showPopover())
                if (!element->hasAttribute("popover") || !element->popoverOpen()) return false;
                continue;
            }
            if (pseudoName == "link" || pseudoName == "any-link" || pseudoName == "visited" ||
                pseudoName == "enabled" || pseudoName == "disabled" ||
                pseudoName == "checked" || pseudoName == "placeholder-shown" ||
                pseudoName == "read-only" || pseudoName == "read-write" ||
                pseudoName == "target" || pseudoName == "default" ||
                pseudoName == "indeterminate" ||
                pseudoName == "placeholder" || pseudoName == "selection") {
                std::string tagLower = element->tagName();
                std::transform(tagLower.begin(), tagLower.end(), tagLower.begin(), ::tolower);
                const bool isFormControl = tagLower == "input" || tagLower == "button" ||
                    tagLower == "select" || tagLower == "textarea" ||
                    tagLower == "option" || tagLower == "optgroup" || tagLower == "fieldset";
                const bool isTextField = tagLower == "input" || tagLower == "textarea";
                bool matches = false;
                if (pseudoName == "link" || pseudoName == "any-link") {
                    matches = (tagLower == "a" || tagLower == "area") && element->hasAttribute("href");
                } else if (pseudoName == "disabled") {
                    matches = isFormControl && element->hasAttribute("disabled");
                } else if (pseudoName == "enabled") {
                    matches = isFormControl && !element->hasAttribute("disabled");
                } else if (pseudoName == "checked") {
                    matches = (tagLower == "input" && formControlChecked(element)) ||
                              (tagLower == "option" && element->hasAttribute("selected"));
                } else if (pseudoName == "placeholder-shown") {
                    matches = isTextField && element->hasAttribute("placeholder") &&
                              formControlValue(element).empty();
                } else if (pseudoName == "read-write") {
                    matches = isTextField && !element->hasAttribute("readonly") &&
                              !element->hasAttribute("disabled");
                } else if (pseudoName == "read-only") {
                    matches = !(isTextField && !element->hasAttribute("readonly") &&
                                !element->hasAttribute("disabled"));
                }
                // :visited never matches (no history styling); :target, :default,
                // :indeterminate and the legacy single-colon pseudo-elements
                // (:placeholder, :selection) are not rendered.
                if (!matches) return false;
                continue;
            }
            
            // Structural pseudo-classes — require DOM tree walks
            if (pseudoName == "first-child") {
                DOMNode* sib = element->previousSibling();
                while (sib && !dynamic_cast<DOMElement*>(sib)) sib = sib->previousSibling();
                if (sib) return false;
            } else if (pseudoName == "last-child") {
                DOMNode* sib = element->nextSibling();
                while (sib && !dynamic_cast<DOMElement*>(sib)) sib = sib->nextSibling();
                if (sib) return false;
            } else if (pseudoName == "only-child") {
                DOMNode* sib = element->previousSibling();
                while (sib && !dynamic_cast<DOMElement*>(sib)) sib = sib->previousSibling();
                if (sib) return false;
                sib = element->nextSibling();
                while (sib && !dynamic_cast<DOMElement*>(sib)) sib = sib->nextSibling();
                if (sib) return false;
            } else if (pseudoName == "nth-child" || pseudoName == "nth-last-child" ||
                       pseudoName == "nth-of-type" || pseudoName == "nth-last-of-type" ||
                       pseudoName == "first-of-type" || pseudoName == "last-of-type" ||
                       pseudoName == "only-of-type") {
                // Selectors 4 §14.4: the element's position among its element
                // siblings (of its own type for *-of-type; that match S for
                // :nth-child(An+B of S)), counted from the start or the end
                const bool ofType = pseudoName.size() > 8 && pseudoName.compare(pseudoName.size() - 8, 8, "-of-type") == 0;
                const bool fromEnd = pseudoName == "nth-last-child" || pseudoName == "nth-last-of-type" ||
                                     pseudoName == "last-of-type";
                std::string anb = pseudoArg, ofSelector;
                if (!ofType && pseudoName != "only-of-type") {
                    size_t of = anb.find(" of ");
                    if (of != std::string::npos) {
                        ofSelector = anb.substr(of + 4);
                        anb = anb.substr(0, of);
                        if (!selectorMatches(element, ofSelector)) return false;
                    }
                }
                auto sameKind = [&](DOMElement* sib) {
                    if (ofType) {
                        const std::string& x = sib->tagName();
                        const std::string& y = element->tagName();
                        return x.size() == y.size() &&
                               std::equal(x.begin(), x.end(), y.begin(), [](char p, char q) {
                                   return std::tolower(static_cast<unsigned char>(p)) ==
                                          std::tolower(static_cast<unsigned char>(q));
                               });
                    }
                    if (!ofSelector.empty()) return selectorMatches(sib, ofSelector);
                    return true;
                };
                auto position = [&](bool backwards) {
                    int idx = 1;
                    for (DOMNode* sib = backwards ? element->nextSibling() : element->previousSibling(); sib;
                         sib = backwards ? sib->nextSibling() : sib->previousSibling()) {
                        auto* el = dynamic_cast<DOMElement*>(sib);
                        if (el && sameKind(el)) idx++;
                    }
                    return idx;
                };
                if (pseudoName == "first-of-type" || pseudoName == "last-of-type") {
                    if (position(fromEnd) != 1) return false;
                } else if (pseudoName == "only-of-type") {
                    if (position(false) != 1 || position(true) != 1) return false;
                } else {
                    int a = 0, b = 0;
                    // An argument that is not An+B makes the selector invalid
                    if (!parseAnPlusB(anb, a, b)) return false;
                    if (!anPlusBMatches(a, b, position(fromEnd))) return false;
                }
            } else if (pseudoName == "root") {
                std::string tag = element->tagName();
                std::transform(tag.begin(), tag.end(), tag.begin(), ::tolower);
                if (tag != "html") return false;
            } else if (pseudoName == "host" || pseudoName == "host-context") {
                // The shadow host, only for rules of its own shadow tree
                if (!shadowScope_ || element != shadowScope_->host()) return false;
                if (!pseudoArg.empty()) {
                    bool saved = inHostArgument_;
                    inHostArgument_ = true;
                    bool ok = false;
                    if (pseudoName == "host") {
                        ok = selectorMatches(element, pseudoArg);
                    } else {
                        for (DOMElement* a = element; a && !ok; a = flatTreeParentElement(a)) ok = selectorMatches(a, pseudoArg);
                    }
                    inHostArgument_ = saved;
                    if (!ok) return false;
                }
            } else if (pseudoName == "defined") {
                // Built-in elements and upgraded custom elements
                if (!element->isDefined()) return false;
            } else if (pseudoName == "empty") {
                if (element->firstChild()) return false;
            } else if (pseudoName == "not") {
                // :not() with nothing in it is invalid: the selector matches nothing
                if (isBlank(pseudoArg) || compoundSelectorMatches(element, pseudoArg)) return false;
            } else if (pseudoName == "is" || pseudoName == "matches" || pseudoName == "any" ||
                       pseudoName == "where") {
                // :where(sel) is :is() with zero specificity. An empty list
                // matches nothing (Selectors 4 §4.2): GitHub's Primer CSS has
                // ":is(){width:100%;height:100%;position:absolute}", which
                // otherwise made every element on the page absolute and full size
                if (isBlank(pseudoArg) || !selectorMatches(element, pseudoArg)) return false;
            } else if (!knownPseudoClass(pseudoName)) {
                // A pseudo-class this engine does not know (vendor ones like
                // :-moz-focusring above all) makes the selector invalid, so it
                // matches nothing (Selectors 4 §3.9); Tailwind's preflight
                // ":-moz-focusring{outline:auto}" otherwise outlines every box
                return false;
            }
        }
        else if (identChar(compound[i])) {
            // Tag selector
            size_t s = i;
            while (i < len && identChar(compound[i])) i++;
            std::string tag = compound.substr(s, i - s);
            std::string elemTag = element->tagName();
            // Case-insensitive comparison
            std::transform(tag.begin(), tag.end(), tag.begin(), ::tolower);
            std::transform(elemTag.begin(), elemTag.end(), elemTag.begin(), ::tolower);
            if (elemTag != tag) return false;
        }
        else {
            i++;
        }
    }
    
    return true;
}

Selector::Specificity CSSCascade::calculateSpecificity(const std::string& selector) {
    Selector::Specificity spec = {0, 0, 0};
    
    size_t i = 0;
    while (i < selector.length()) {
        char c = selector[i];
        
        if (c == '#') {
            spec.a++;
            i++;
            while (i < selector.length() && 
                   (std::isalnum(selector[i]) || selector[i] == '-' || selector[i] == '_')) {
                i++;
            }
        } else if (c == '.') {
            spec.b++;
            i++;
            while (i < selector.length()) {
                if (selector[i] == '\\' && i + 1 < selector.length()) { i += 2; continue; }
                if (std::isalnum(selector[i]) || selector[i] == '-' || selector[i] == '_') { i++; continue; }
                break;
            }
        } else if (c == '[') {
            spec.b++;
            while (i < selector.length() && selector[i] != ']') i++;
            if (i < selector.length()) i++;
        } else if (c == ':') {
            i++;
            bool isPseudoElement = false;
            if (i < selector.length() && selector[i] == ':') { isPseudoElement = true; i++; }
            
            size_t nameStart = i;
            while (i < selector.length() && (std::isalnum(selector[i]) || selector[i] == '-')) i++;
            std::string pseudoName = selector.substr(nameStart, i - nameStart);
            
            std::string pseudoArg;
            if (i < selector.length() && selector[i] == '(') {
                int depth = 1;
                i++;
                size_t argStart = i;
                while (i < selector.length() && depth > 0) {
                    if (selector[i] == '(') depth++;
                    else if (selector[i] == ')') depth--;
                    if (depth > 0) i++; else break;
                }
                pseudoArg = selector.substr(argStart, i - argStart);
                if (i < selector.length()) i++;
            }
            
            std::string lowerName = pseudoName;
            for (char& ch : lowerName) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            bool legacyElement = lowerName == "before" || lowerName == "after" ||
                                 lowerName == "first-line" || lowerName == "first-letter";
            if (isPseudoElement || legacyElement) {
                spec.c++;
            } else if (pseudoName == "where") {
                // :where() contributes zero specificity (CSS Selectors L4)
            } else if (pseudoName == "not" || pseudoName == "is" || pseudoName == "matches" || pseudoName == "has") {
                // The most specific selector of the argument list
                if (!pseudoArg.empty()) {
                    auto argSpec = matchingSpecificity(nullptr, pseudoArg);
                    spec.a += argSpec.a;
                    spec.b += argSpec.b;
                    spec.c += argSpec.c;
                }
            } else {
                spec.b++;
            }
        } else if (std::isalpha(c) || c == '*') {
            if (c != '*') spec.c++;
            i++; // consume the first character ('*' or alpha)
            while (i < selector.length() && 
                   (std::isalnum(selector[i]) || selector[i] == '-')) {
                i++;
            }
        } else {
            i++;
        }
    }
    
    return spec;
}

} // namespace Zepra::WebCore
