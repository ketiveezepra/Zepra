// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file style_invalidation.hpp
 * @brief Which cached styles a DOM or style sheet change can reach
 *
 * The engine keeps a computed style per element and used to drop all of
 * them on every change. Now it asks, per change, what the selectors in use
 * can see of it (the design of Blink's and WebKit's rule feature sets,
 * written for this engine's string selectors):
 *
 *  - SelectorFeatures: every class, id, attribute name and pseudo-class
 *    some selector mentions, by where it sits in the selector: in the
 *    subject (rightmost) compound, in a compound left of a descendant or
 *    child combinator, or left of a sibling combinator.
 *    A class change on an element restyles nothing when no selector names
 *    that class, the element's subtree when one names it as subject or
 *    ancestor (styles inherit, so the subtree goes with it), the subtrees
 *    of its parent's children for a sibling position. Insertions and
 *    removals restyle the inserted subtree, and the parent's children only
 *    when structural pseudo-classes or sibling combinators are in use.
 *  - HasFeatures: every :has() argument in use, the names it mentions and
 *    how far from a change the elements are whose :has() it can flip. Those
 *    are matched again, and restyled when the answer is another one.
 *  - SubjectKeys: for a style sheet added or removed, one key per selector
 *    that every element it matches must have (its id, a class, an
 *    attribute or its tag). Elements without any key keep their styles,
 *    and a whole subtree is skipped once its root is restyled.
 */

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Zepra::WebCore {

class DOMElement;
class HasFeatures;   // style_invalidation.cpp
struct ComplexSelector;

/// The keys of the subjects of some selectors (see the file comment)
class SubjectKeys {
public:
    /// Adds a selector list's subjects; false when one has no key (`*`,
    /// a bare pseudo-class): any element may match it
    bool addSelectorList(const std::string& selectorList);
    /// Whether `element` has one of the keys (it may match a selector)
    bool mayMatch(const DOMElement* element) const;
    bool empty() const { return classes_.empty() && ids_.empty() && tags_.empty() && attributes_.empty(); }
    void merge(const SubjectKeys& other);
    /// Adds one key: a class ('.'), id ('#'), attribute ('[') or tag ('t')
    void add(char kind, const std::string& name);

private:
    std::unordered_set<std::string> classes_, ids_, tags_, attributes_;
};

class SelectorFeatures {
public:
    /// Where a feature sits, as bits (a name can be in several places)
    enum Position : uint8_t {
        Subject  = 1 << 0,   ///< the compound the rule styles
        Ancestor = 1 << 1,   ///< left of ' ' or '>'
        Sibling  = 1 << 2,   ///< left of '+' or '~'
    };

    /// Adds the features of a selector list ("a.b > c, d:hover")
    void addSelectorList(const std::string& selectorList);
    /// Adds another set's features. Without `places`, that some of them are
    /// about the place among siblings is left out
    void merge(const SelectorFeatures& other, bool places = true);
    void clear();

    uint8_t classPositions(const std::string& name) const { return lookup(classes_, name); }
    uint8_t idPositions(const std::string& name) const { return lookup(ids_, name); }
    uint8_t attributePositions(const std::string& name) const { return lookup(attributes_, name); }
    uint8_t pseudoClassPositions(const std::string& name) const { return lookup(pseudoClasses_, name); }
    /// :nth-child(), :first-child, :empty, ... are in use
    bool structural() const { return structural_; }
    /// '+' or '~' are in use
    bool siblingCombinators() const { return siblingCombinators_; }
    /// The :has() arguments in use; null without any
    const std::shared_ptr<HasFeatures>& has() const { return has_; }
    /// A selector the scanner could not take apart: every attribute or
    /// state change then restyles the element's parent's subtree
    bool opaque() const { return opaque_; }

private:
    static uint8_t lookup(const std::unordered_map<std::string, uint8_t>& map, const std::string& name) {
        auto it = map.find(name);
        return it == map.end() ? 0 : it->second;
    }
    void addComplex(const std::string& selector, uint8_t context);
    void addCompound(const std::string& compound, uint8_t position);
    /// The :has() of a parsed selector. `outer`: the keys of the compound
    /// whose :is() or :not() the selector is in, when that is one; `below`:
    /// that compound has another one on its left
    void addHas(const ComplexSelector& selector, uint8_t context,
                const std::vector<std::pair<char, std::string>>& outer, bool below = false);

    std::unordered_map<std::string, uint8_t> classes_, ids_, attributes_, pseudoClasses_;
    std::shared_ptr<HasFeatures> has_;
    bool structural_ = false;
    bool siblingCombinators_ = false;
    bool sawHas_ = false;   ///< the scanner met a :has()
    bool opaque_ = false;
};

/// Splits a selector list at its top-level commas (not inside (), [] or quotes)
std::vector<std::string> splitSelectorList(const std::string& selectorList);

/// What one style pass did, for ZEPRA_STYLE_STATS and the tests
struct StyleRecalcStats {
    uint64_t passes = 0;            ///< computeStyles() calls
    uint64_t fullPasses = 0;        ///< ... that dropped every style
    uint64_t targetedPasses = 0;    ///< ... that dropped only some
    uint64_t stylesDropped = 0;     ///< cached element styles dropped by targeted passes
    uint64_t stylesComputed = 0;    ///< element styles computed (cache misses)
    uint64_t stylesShared = 0;      ///< ... of which another element's style object was taken
    double invalidationMs = 0;      ///< time spent deciding what to drop
};

} // namespace Zepra::WebCore
