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
#include "css/selector_parser.hpp"
#include "browser/dom.hpp"
#include "dom/form_controls.hpp"
#include <algorithm>
#include <cctype>
#include <iostream>
#include <sstream>

namespace Zepra::WebCore {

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
        const ComplexSelector& group = (*ir.selectors)[ref.group];
        if (at >= 0 && !(matched[at].specificity < group.specificity)) return;
        if (!groupMatches(element, group)) return;
        if (at >= 0) {
            matched[at].specificity = group.specificity;
            return;
        }
        touched.push_back(ref.rule);
        // The selector first: it rules out most candidates, and media
        // queries are evaluated anew on each call
        if (!ir.rule->mediaMatches() || !ir.rule->containerMatches(element) || !scopesMatch(element, *ir.rule)) {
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
            // One unreadable selector drops the whole rule (Selectors 4 §3.9)
            auto list = std::make_shared<ComplexSelectorList>();
            if (!parseSelectorList(styleRule->selectorText(), *list)) continue;
            for (const ComplexSelector& selector : *list) {
                // A selector ending in a pseudo-element styles only that: it
                // is looked up when that pseudo-element is matched
                indexSelector(selector, {static_cast<uint32_t>(ruleIdx), static_cast<uint32_t>(&selector - list->data())},
                              selector.pseudoElement.empty() ? index_ : pseudoIndex_[selector.pseudoElement]);
            }
            indexedRules_[ruleIdx].selectors = std::move(list);
        }
    }
    
    indexed_ = true;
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

// @scope (CSS Cascade 6 §2.5): the element is in a scope when it or an
// ancestor matches the scope's start, with nothing that matches its end from
// the element up to there
bool CSSCascade::scopesMatch(DOMElement* element, const CSSStyleRule& rule) {
    if (rule.scopes().empty()) return true;
    // Matched as elements, also for a rule that styles a pseudo-element
    std::string saved;
    saved.swap(pseudoElement_);
    struct Restore { std::string& to; std::string& from; ~Restore() { to.swap(from); } } restore{pseudoElement_, saved};
    for (const StyleScope& scope : rule.scopes()) {
        bool inside = false;
        for (DOMElement* e = element; e && !inside; e = flatTreeParentElement(e)) {
            if (scope.start.empty() ? !flatTreeParentElement(e) : selectorMatches(e, scope.start)) {
                inside = true;
                if (!scope.end.empty()) {
                    for (DOMElement* l = element; l && l != e; l = flatTreeParentElement(l)) {
                        if (selectorMatches(l, scope.end)) { inside = false; break; }
                    }
                }
            }
        }
        if (!inside) return false;
    }
    return true;
}

} // namespace Zepra::WebCore
