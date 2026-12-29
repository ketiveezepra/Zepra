// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file css_engine.hpp
 * @brief CSS cascade, style resolution, and engine
 *
 * @see https://developer.mozilla.org/en-US/docs/Web/CSS/Cascade
 */

#pragma once

#include <functional>
#include "css/css_style_sheet.hpp"
#include "css/css_style_declaration.hpp"
#include "css/css_rule.hpp"
#include "css/css_selector.hpp"
#include "css/css_computed_style.hpp"
#include "css/media_query.hpp"
#include "css/style_invalidation.hpp"
#include "browser/style_change_log.hpp"
#include <cstdint>
#include <memory>
#include <vector>
#include <unordered_map>

namespace Zepra::WebCore {

// Forward declarations
class DOMDocument;
class DOMElement;
class DOMNode;
class DOMShadowRoot;
struct ComplexSelector;
struct CompoundSelector;
struct PseudoClassTest;
using ComplexSelectorList = std::vector<ComplexSelector>;

/**
 * @brief Style origin (cascade layer)
 */
enum class StyleOrigin {
    UserAgent,      // Browser default styles
    User,           // User preferences
    Author,         // Page stylesheets
    AuthorImportant,
    UserImportant,
    UserAgentImportant,
    Animation,
    Transition,
};

/**
 * @brief Pseudo-classes DevTools can force on an element (like the ":hov"
 *        panel), as bits of the mask forcedPseudoClasses() returns.
 */
enum class ForcedPseudo : unsigned {
    Hover  = 1u << 0,   // the element and its ancestors match :hover
    Active = 1u << 1,   // the element and its ancestors match :active
    Focus  = 1u << 2,   // the element matches :focus / :focus-visible, it and its ancestors :focus-within
};

/**
 * @brief Live user-interaction state consulted when matching :hover, :active,
 *        :focus and :focus-within. The browser updates it and restyles.
 */
struct InteractionState {
    DOMElement* hovered = nullptr;   // deepest element under the pointer
    DOMElement* active = nullptr;    // element under a pressed primary button
    DOMElement* focused = nullptr;   // element with keyboard focus
    /// `focused` matches :focus-visible: it got focus from the keyboard or a
    /// script, or takes text (Selectors 4 sec. 9.4)
    bool focusVisible = false;
    /// Whether it did when the styles were last computed
    bool focusStyledVisible = false;
    /// Where Tab starts from while nothing has focus: the element that had
    /// it last or was pressed (HTML "sequential focus navigation starting point")
    DOMElement* focusStart = nullptr;

    /// States DevTools forces on an element, matched in addition to the real
    /// ones above. `element` is only compared by address until the matcher
    /// has found it in the tree it is matching (by walking down from the
    /// root), so an entry whose element was destroyed matches nothing.
    struct ForcedEntry {
        DOMElement* element = nullptr;
        unsigned states = 0;                   // ForcedPseudo bits
        // Last check that `element` is in the tree under `checkedRoot`, valid
        // while domMutationVersion() is still `checkedVersion`
        mutable const DOMNode* checkedRoot = nullptr;
        mutable uint64_t checkedVersion = 0;
        mutable bool inTree = false;
    };
    std::vector<ForcedEntry> forced;   // cleared with the rest by `interactionState() = {}`
};

/// Interaction state of the current document (single document per process)
InteractionState& interactionState();

/// Forces (on = true) or stops forcing one pseudo-class on an element. When
/// that changes anything it bumps domMutationVersion(), so the browser
/// restyles and lays out again on its next frame; returns whether it changed.
bool setForcedPseudoClass(DOMElement* element, ForcedPseudo which, bool on);
/// ForcedPseudo bits forced on exactly this element (0 when none)
unsigned forcedPseudoClasses(const DOMElement* element);
/// Stops forcing every pseudo-class on every element; bumps domMutationVersion()
/// and returns true when something was forced
bool clearForcedPseudoClasses();

/**
 * @brief Matched rule with cascade info
 */
struct MatchedRule {
    const CSSStyleRule* rule;
    StyleOrigin origin;
    Selector::Specificity specificity;
    size_t order;   // Source order
    /// Cascade layer order within the origin: layers in declaration order,
    /// unlayered rules last (kUnlayered), so they win over every layer
    static constexpr unsigned kUnlayered = ~0u;
    unsigned layer = kUnlayered;
    
    /// Compare for cascade ordering
    bool operator<(const MatchedRule& other) const;
};

/**
 * @brief CSS cascade engine
 */
class CSSCascade {
public:
    /// Collect all matching rules for element
    std::vector<MatchedRule> collectMatchingRules(
        DOMElement* element,
        const std::vector<CSSStyleSheet*>& stylesheets,
        StyleOrigin origin = StyleOrigin::Author
    );
    
    /// Collect matching rules with per-sheet origins (correct cascade)
    std::vector<MatchedRule> collectMatchingRulesWithOrigins(
        DOMElement* element,
        const std::vector<std::pair<CSSStyleSheet*, StyleOrigin>>& sheets
    );

    /// Sort by cascade order
    void sortByCascade(std::vector<MatchedRule>& rules);

    /// Compute cascaded value for property
    std::optional<std::string> cascadedValue(
        const std::string& property,
        const std::vector<MatchedRule>& rules
    );
    
    /// Check if selector matches element
    bool selectorMatches(DOMElement* element, const std::string& selector);
    /// Whether the text is a selector list this engine can read
    bool selectorValid(const std::string& selector) { return !parsedSelectorList(selector)->empty(); }
    
    /// Matching rules of a shadow tree's style sheets: :host matches its
    /// host, combinators climb from the tree's top to the host. Null (the
    /// default) for the document's sheets, where :host matches nothing.
    void setShadowScope(const DOMShadowRoot* scope) { shadowScope_ = scope; }
    
    /// Calculate specificity of a selector
    Selector::Specificity calculateSpecificity(const std::string& selector);

    /// The specificity a selector list has for an element: that of its most
    /// specific group that matches the element (Selectors 4 §17)
    Selector::Specificity matchingSpecificity(DOMElement* element, const std::string& selectorList);

    /// The order of cascade layers named by the sheets (in sheet order): each
    /// dotted path's rank, a layer's sublayers before its own rules
    /// (CSS Cascade 5 §6.4.3)
    static std::unordered_map<std::string, unsigned> layerRanks(
        const std::vector<std::pair<CSSStyleSheet*, StyleOrigin>>& sheets);

    /// The matched rules of one origin whose !important declarations apply,
    /// in the order to apply them (last wins): layer order reversed, so
    /// earlier layers win and unlayered rules lose (CSS Cascade 5 §6.4)
    static std::vector<const MatchedRule*> importantOrder(const std::vector<MatchedRule>& sorted,
                                                          StyleOrigin origin);

    /// Invalidate selector index (call when stylesheets change)
    void invalidateIndex() { indexed_ = false; }

    /// Which pseudo-element the matching is for ("before", "after", ...;
    /// empty = the element itself). With one set, a selector group matches
    /// only when it ends in that pseudo-element and the rest of the group
    /// matches the element; without one, groups ending in a pseudo-element
    /// never match.
    void setMatchPseudoElement(std::string name) { pseudoElement_ = std::move(name); }
    const std::string& matchPseudoElement() const { return pseudoElement_; }
    /// With "slotted" or "part" as the pseudo-element, the element styled:
    /// the matching is then given its slot, or its shadow tree's host
    void setPseudoTarget(DOMElement* element) { pseudoTarget_ = element; }

    /// The element :scope matches (querySelector's, matches()'s); null: the root
    void setScopeRoot(DOMElement* root) { scopeRoot_ = root; }

private:
    /// Per-rule entry for the selector index
    struct IndexedRule {
        const CSSStyleRule* rule;      // its place here is its source order
        StyleOrigin origin;
        unsigned layer = MatchedRule::kUnlayered;
        std::shared_ptr<const SharedSelector> selector;
    };
    
    /// Selector index: maps class/tag/id tokens to the selector groups
    /// (of rules) whose key compound names them
    struct GroupRef {
        uint32_t rule;    // in indexedRules_
        uint32_t group;   // in that rule's groups
    };
    struct SelectorIndex {
        std::unordered_map<std::string, std::vector<GroupRef>> byClass;
        std::unordered_map<std::string, std::vector<GroupRef>> byTag;
        std::unordered_map<std::string, std::vector<GroupRef>> byId;
        std::vector<GroupRef> universal; // complex selectors needing full match
    };

    /// Build the selector index from all stylesheets
    void buildIndex(const std::vector<std::pair<CSSStyleSheet*, StyleOrigin>>& sheets);
    
    /// Files a selector under the names its subject must have
    static void indexSelector(const ComplexSelector& selector, GroupRef ref, SelectorIndex& into);

    // Matching (selector_matcher.cpp). groupMatches() is for the element or
    // the pseudo-element being matched, the others for elements only
    bool groupMatches(DOMElement* element, const ComplexSelector& selector);
    bool listMatches(DOMElement* element, const ComplexSelectorList& list);
    bool complexMatches(DOMElement* element, const ComplexSelector& selector, DOMElement* anchor = nullptr);
    bool matchesLeftOf(DOMElement* element, const ComplexSelector& selector, size_t at, DOMElement* anchor);
    bool hasMatches(DOMElement* anchor, const ComplexSelectorList& arguments);
    bool compoundMatches(DOMElement* element, const CompoundSelector& compound);
    bool pseudoClassMatches(DOMElement* element, const PseudoClassTest& test);
    bool scopesMatch(DOMElement* element, const CSSStyleRule& rule);
    DOMElement* selectorParent(DOMElement* element) const;
    // Parsed selector lists by text (querySelector, matches(), @scope)
    std::shared_ptr<const ComplexSelectorList> parsedSelectorList(const std::string& selector);
    std::unordered_map<std::string, std::shared_ptr<const ComplexSelectorList>> selectorListCache_;

    // Which tags, ids and classes the element's ancestors have, as a Bloom
    // filter: a selector needing one they lack ("nav .x" on an element with
    // no nav above it) fails without walking up the tree. Built once per
    // element and DOM version.
    struct AncestorFilter {
        uint64_t bits[32] = {};
        const DOMElement* element = nullptr;
        uint64_t domVersion = 0;
        void add(const DOMElement* element);
        void add(uint64_t h) { bits[(h & 2047) >> 6] |= 1ull << (h & 63); bits[((h >> 11) & 2047) >> 6] |= 1ull << ((h >> 11) & 63); }
        bool mayContain(uint64_t h) const {
            return (bits[(h & 2047) >> 6] >> (h & 63) & 1) && (bits[((h >> 11) & 2047) >> 6] >> ((h >> 11) & 63) & 1);
        }
    };
    AncestorFilter ancestorFilter_;
    // Per rule, while one element is matched: its entry in the result (-1
    // none yet; -2 its media or container query fails). Kept between calls
    // and reset entry by entry, not reallocated for every element.
    std::vector<int> ruleSlots_;
    std::vector<uint32_t> touchedSlots_;
    bool matchingRules_ = false;   // a nested call (a container query's style) uses its own
    const AncestorFilter& ancestorFilterFor(const DOMElement* element);

    bool indexed_ = false;
    const DOMShadowRoot* shadowScope_ = nullptr;
    DOMElement* scopeRoot_ = nullptr;
    bool inHostArgument_ = false;
    bool insideHas_ = false;
    std::string pseudoElement_;
    DOMElement* pseudoTarget_ = nullptr;
    SelectorIndex index_;                                          // groups that style elements
    std::unordered_map<std::string, SelectorIndex> pseudoIndex_;   // groups ending in each pseudo-element
    std::vector<IndexedRule> indexedRules_;
};

/// Whether a property inherits by default (color, font-*, line-height, text-align, visibility...)
bool isInheritedProperty(const std::string& property);
/// Whether the style resolver applies the property (what @supports answers)
bool isAppliedProperty(const std::string& property);

/// CSS animations and transitions run over time (true: the browser's
/// CSSAnimationController samples them into each element's
/// cssAnimationStyle(), which the cascade applies) or jump to their end
/// state (false, the default: a finished, filling animation's last keyframe)
void setCssAnimationsDriven(bool driven);
bool cssAnimationsDriven();

/**
 * @brief Style resolver - computes final styles
 */
struct HiddenScrollbars {
    bool horizontal = false, vertical = false;
};

class StyleResolver {
public:
    StyleResolver();
    ~StyleResolver();

    /// Add stylesheet
    void addStyleSheet(std::shared_ptr<CSSStyleSheet> sheet, StyleOrigin origin = StyleOrigin::Author);


    /// The stylesheets in the order they were added, with their origins
    struct StyleSheetEntry {
        std::shared_ptr<CSSStyleSheet> sheet;
        StyleOrigin origin;
    };
    const std::vector<StyleSheetEntry>& styleSheets() const { return stylesheets_; }
    /// Replaces every sheet (a document's sheets changed: <style>/<link>
    /// added, removed or edited), keeping the parsed sheets given
    void setStyleSheets(std::vector<StyleSheetEntry> sheets);

    /// The style rules that match an element, sorted by the cascade (lowest priority first)
    std::vector<MatchedRule> matchedRules(DOMElement* element);

    /// Compute style for element
    CSSComputedStyle computeStyle(DOMElement* element, const CSSComputedStyle* parentStyle = nullptr);
    /// The element's style without its CSS animations and transitions (the
    /// values they start from and go back to), not cached
    CSSComputedStyle computeBaseStyle(DOMElement* element, const CSSComputedStyle* parentStyle = nullptr);
    /// The last @keyframes rule called `name`, or null
    const CSSKeyframesRule* keyframesRule(const std::string& name) const { return findKeyframes(name); }

    /// Get computed style (cached)
    const CSSComputedStyle* getComputedStyle(DOMElement* element);
    /// The same as the cache holds it: a style is never changed once cached,
    /// so one that is held tells by its address whether the style is another
    const std::shared_ptr<const CSSComputedStyle>& getSharedComputedStyle(DOMElement* element) { return styleOf(element); }

    /// The computed style of one of an element's pseudo-elements ("before",
    /// "after", "marker", "first-line", "first-letter", "placeholder",
    /// "selection"), cached like getComputedStyle. It inherits from the
    /// element and takes the rules whose selectors end in that pseudo-element.
    /// ::before/::after without a `content` compute it as "none".
    /// nullptr for a name that is not one of these.
    const CSSComputedStyle* getPseudoElementStyle(DOMElement* element, const std::string& pseudo);

    /// Which scrollbars of an element the page hides: with scrollbar-width:
    /// none, or, where that is auto, with a ::-webkit-scrollbar that is
    /// display: none or has no width (the vertical one) or height
    HiddenScrollbars hiddenScrollbars(DOMElement* element);

    /// Invalidate cached styles
    void invalidateElement(DOMElement* element);
    void invalidateAll();

    // ─── Targeted restyles (style_invalidation.cpp) ──────────────────────
    /// What the sheet list did since the last call: nothing, a change that
    /// restyles everything (`full`), or sheets that came or went whose
    /// subjects have the `keys`
    struct SheetChange {
        bool any = false;
        bool full = false;
        SubjectKeys keys;
    };
    SheetChange takeSheetChange();
    /// The features of every selector of the sheets (and shadow trees' sheets)
    const SelectorFeatures& selectorFeatures();
    /// Drops the cached styles of `root` and its flat-tree descendants
    /// (shadow trees, slotted nodes); returns how many element styles went
    size_t invalidateSubtree(DOMElement* root);
    /// Drops the cached styles of elements not in `live`
    void pruneStyles(const std::unordered_set<const DOMElement*>& live);
    size_t cachedStyleCount() const { return styleCache_.size(); }
    /// How many distinct style objects the cached element styles are
    size_t distinctStyleCount() const;
    StyleRecalcStats& stats() { return stats_; }

    /// The style sheets of each shadow tree (its <style> elements), which
    /// replace the ones set before. A shadow tree's elements match only
    /// these (and the user-agent sheet); its host also matches their :host
    /// rules, below the document's own rules.
    void setShadowStyleSheets(std::vector<std::pair<const DOMShadowRoot*,
                                                    std::vector<std::shared_ptr<CSSStyleSheet>>>> scopes);
    bool hasShadowStyleSheets() const { return !shadowScopes_.empty(); }

private:
    /// A shadow tree's sheets and the cascade (selector index) over them;
    /// shared by every tree with the same sheets (instances of one component)
    struct ScopedCascade {
        std::vector<std::shared_ptr<CSSStyleSheet>> sheets;
        std::vector<std::pair<CSSStyleSheet*, StyleOrigin>> pairs;
        CSSCascade cascade;
    };
    std::unordered_map<const DOMShadowRoot*, std::shared_ptr<ScopedCascade>> shadowScopes_;
    /// The rules matching an element (or its pseudo-element), unsorted:
    /// the document's cascade, then its shadow tree's or host's
    std::vector<MatchedRule> collectRules(DOMElement* element, const std::string& pseudo);

    /// Which declarations of a block applyDeclarations applies
    enum class Importance { Any, Normal, Important };
    /// computeStyle() runs the cascade twice: custom properties first (var()
    /// in ordinary properties needs their final values), then the rest
    /// and in between the font size and the colour (em and currentcolor in
    /// the other properties are the cascade's final ones)
    enum class Pass { All, CustomOnly, FontAndColor, SkipCustom };
    Pass pass_ = Pass::All;
    const std::string* urlBase_ = nullptr;   // of the declarations being applied (CSSStyleDeclaration::urlBase)
    /// What Pass::FontAndColor gave the style being computed
    struct EarlyValues {
        bool known = false;
        float fontSize = 16.0f;
        CSSColor color;
        bool colorFromScheme = true;
        float lineHeight = 0;
    };
    EarlyValues early_;
    void noteEarlyValues(CSSComputedStyle& style);
    CustomPropertyMap* declaredCustom_ = nullptr;  // the custom pass's winners
    RegisteredPropertyMap registered_;             // @property rules of every sheet

    std::vector<StyleSheetEntry> stylesheets_;
    using SharedStyle = std::shared_ptr<const CSSComputedStyle>;
    std::unordered_map<DOMElement*, SharedStyle> styleCache_;
    /// Each element's pseudo-element styles, by the pseudo-element's index
    std::unordered_map<DOMElement*, std::vector<std::pair<uint8_t, SharedStyle>>> pseudoStyleCache_;

    // ─── Style sharing ───────────────────────────────────────────────────
    // A computed style is a function of the style it inherits from, the
    // matched rules in cascade order and the lengths rem and viewport units
    // resolve against, unless the element adds something of its own (a style
    // attribute, presentational hints, animations, being the root). Elements
    // (and pseudo-elements) for which all of these are the same hold one
    // style object: the rows of a list or table, and everything under them.
    // A style is never changed once cached; an element whose style changes
    // gets another object.
    struct SharedStyleEntry {
        /// 0: an element; 1: ::before/::after that generates no box;
        /// 2 and up: the pseudo-element with that index
        unsigned kind = 0;
        SharedStyle inherited;              // held, so its address stays its own
        std::vector<MatchedRule> rules;     // in cascade order
        float rootFontSize = 0;
        int viewportWidth = 0, viewportHeight = 0;
        float containerWidth = -1, containerHeight = -1;  // when container units are used
        std::weak_ptr<const CSSComputedStyle> style;
        bool sameKey(const SharedStyleEntry& other) const;
        size_t hash() const;
    };
    std::unordered_multimap<size_t, SharedStyleEntry> sharedStyles_;
    size_t sharedStylesSweepAt_ = 1024;
    /// The live style cached under `key`'s inputs, or null
    SharedStyle findSharedStyle(const SharedStyleEntry& key, size_t hash) const;
    void addSharedStyle(SharedStyleEntry key, size_t hash, const SharedStyle& style);
    /// Fills in what every key has besides its kind, rules and inherited style
    SharedStyleEntry sharedStyleKey(unsigned kind, SharedStyle inherited, std::vector<MatchedRule> rules) const;
    /// What cqw and cqh mean in the element's style
    void setContainerSizes(const DOMElement* element);
    /// Custom-property maps by what they were resolved from: a component's
    /// elements declare the same values over the same inherited map, though
    /// their styles differ, and design systems' maps have hundreds of entries
    struct SharedCustomMap {
        std::shared_ptr<const CustomPropertyMap> inherited;  // held, so its address stays its own
        CustomPropertyMap declared;
        std::weak_ptr<const CustomPropertyMap> result;
    };
    std::unordered_multimap<size_t, SharedCustomMap> sharedCustomMaps_;
    size_t sharedCustomMapsSweepAt_ = 256;
    /// resolveCustomProperties() with this resolver's registrations, shared
    std::shared_ptr<const CustomPropertyMap> customPropertiesFor(
        const std::shared_ptr<const CustomPropertyMap>& inherited, CustomPropertyMap declared);
    /// Forgets what is shared: the sheets it was made from changed
    void clearShared();
    /// The element's cached style (computed on a miss), as the cache holds it
    const SharedStyle& styleOf(DOMElement* element);
    /// computeStyle() with the element's matched rules already collected and sorted
    CSSComputedStyle computeStyleWith(DOMElement* element, const CSSComputedStyle* parentStyle,
                                      std::vector<MatchedRule> matchedRules);
    /// The sheet list the cached styles were computed with
    /// (held, so a removed sheet can still be read, and no new sheet takes its address)
    std::vector<StyleSheetEntry> styledSheets_;
    SelectorFeatures features_;
    bool featuresValid_ = false;
    bool shadowScopesChanged_ = false;
    struct SheetFeatures {
        std::shared_ptr<CSSStyleSheet> sheet;
        std::shared_ptr<SelectorFeatures> features;
    };
    std::unordered_map<const CSSStyleSheet*, SheetFeatures> sheetFeatures_;
    StyleRecalcStats stats_;
    CSSCascade cascade_;
    CSSLengthContext lengthContext_;               // for math functions, set per applyProperty
    bool skipCssAnimations_ = false;               // computeBaseStyle is running
    /// What rem resolves against: the root element's font size, known once
    /// the root is styled (its own rem lengths use the initial 16px)
    float rootFontSize_ = 16.0f;
    float rootLineHeight_ = 0;

    /// The keyframes each of the element's finished, filling CSS animations
    /// leaves it at (CSS Animations 1 §4.10: animation-fill-mode forwards
    /// or both, a finite iteration count), in animation-name order. Running
    /// animations are not sampled yet: they jump to this end state.
    std::vector<const CSSStyleDeclaration*> animationEndStates(const CSSComputedStyle& style) const;
    /// The last @keyframes rule called `name`, or null
    const CSSKeyframesRule* findKeyframes(const std::string& name) const;

    void applyDeclarations(CSSComputedStyle& style, const CSSStyleDeclaration* decl,
                           const CSSComputedStyle* parentStyle, Importance importance = Importance::Any);
    void applyProperty(CSSComputedStyle& style, const std::string& property,
                       const std::string& value, const CSSComputedStyle* parentStyle);
    CSSLength parseLength(const std::string& value);
    /// A length in px, its em against the style's own font size
    CSSLength emLengthPx(const CSSLength& length, const CSSComputedStyle& style) const;
    void applyTextDecoration(CSSComputedStyle& style, const std::string& property, const std::string& value);
    void applyTextShadow(CSSComputedStyle& style, const std::string& value);
    void applyListStyle(CSSComputedStyle& style, const std::string& property, const std::string& value);
    /// Sets a length property; an invalid value leaves it as it was
    void setLength(CSSLength& length, const std::string& value);
    bool lineWidth(const CSSComputedStyle& style, const std::string& value, float& out);
    CSSColor parseColor(const std::string& value);
};

/**
 * @brief CSS parser (enhanced)
 */
class CSSParser {
public:
    /// Parse stylesheet
    std::unique_ptr<CSSStyleSheet> parse(const std::string& css);

    /// Parse inline style
    std::unique_ptr<CSSStyleDeclaration> parseInlineStyle(const std::string& style);

    /// Parse media query
    std::unique_ptr<MediaList> parseMediaQuery(const std::string& query);

    /// Whether a length may be written without its unit ("width: 100"), as a
    /// document in quirks mode takes it (Quirks Mode Standard §3.2)
    void setQuirks(bool quirks) { quirks_ = quirks; }

private:
    bool quirks_ = true;
    bool descriptors_ = false;   // in @font-face, whose names mean something else ("font-weight: 300 700")
    size_t pos_ = 0;
    std::string input_;
    /// Query lists of the `@media` blocks being parsed, outermost first
    std::vector<std::shared_ptr<const MediaQueryList>> mediaStack_;
    std::vector<std::shared_ptr<const ContainerQuery>> containerStack_;
    std::vector<StyleScope> scopeStack_;
    int nestingDepth_ = 0;
    /// A rule other than @import was seen (later @import rules are ignored)
    bool sawRule_ = false;
    /// Path of the @layer block being parsed ("" outside any layer) and the
    /// count of anonymous layers so far (each gets a name of its own)
    std::string layerPath_;
    int anonymousLayers_ = 0;

    void skipWhitespace();
    void skipComment();
    char peek() const;
    char consume();
    bool match(char c);
    bool eof() const;

    void parseAtRule(CSSStyleSheet* sheet, const std::string* parent, int depth = 0);
    void parseGroupBlock(CSSStyleSheet* sheet, const std::string* parent, int depth);
    void parseScopeBlock(CSSStyleSheet* sheet, const std::string& root);
    void parseStyleBlock(CSSStyleSheet* sheet, const std::string& selector, bool emitEmpty);
    void addRule(CSSStyleSheet* sheet, std::unique_ptr<CSSRule> rule);
    static std::unique_ptr<CSSStyleRule> newStyleRule(const std::string& selector);
    bool atNestedRule() const;
    std::string parsePrelude();
    static std::string withoutComments(const std::string& css);
    void copyString(std::string& out);
    void parseDeclaration(CSSStyleDeclaration* decl);
    std::unique_ptr<CSSFontFaceRule> parseFontFaceRule();
    std::unique_ptr<CSSKeyframesRule> parseKeyframesRule();
    std::unique_ptr<CSSImportRule> parseImportRule();
    void parseRulesInto(CSSStyleSheet* sheet, int depth);
    void skipInvalidRule();
    void parsePropertyRule(CSSStyleSheet* sheet);

    std::string parseSelector_();
    std::string parseDeclarationBlock();
    void parseDeclarations(CSSStyleDeclaration* decl);
    std::string parsePropertyValue();
    std::string parseString();
    std::string parseIdentifier();
    std::string parseUrl();
};

/**
 * @brief CSS engine - main interface
 */
class CSSEngine {
public:
    CSSEngine();
    ~CSSEngine();

    /// Initialize with document
    void initialize(DOMDocument* document);

    /// Parse and add stylesheet; `href` is the URL of a <link> sheet (empty for <style>).
    /// `media`: the media query list of the sheet's element (a <link> or
    /// <style> media attribute; empty = all): its rules apply while it
    /// matches, as if the sheet were inside @media.
    void addStyleSheet(const std::string& css, StyleOrigin origin = StyleOrigin::Author,
                       const std::string& href = "", const std::string& media = "");

    /// The stylesheets in cascade order, with their origins (sheet->href() is set for <link> sheets)
    const std::vector<StyleResolver::StyleSheetEntry>& styleSheets() const { return resolver_.styleSheets(); }

    /// A usable @font-face rule. Its src URLs resolve against baseUrl: the
    /// URL of the sheet it came from, or the document URL for a <style> sheet.
    struct WebFontFace {
        FontFaceDescriptors descriptors;
        std::string baseUrl;
        StyleOrigin origin;
    };
    /// Every valid @font-face of the loaded sheets whose media match now, in
    /// cascade order (a later face for the same family and style wins)
    std::vector<WebFontFace> fontFaces() const;

    /// The style rules that match an element, sorted by the cascade (lowest priority first)
    std::vector<MatchedRule> matchedRules(DOMElement* element) { return resolver_.matchedRules(element); }

    /// Loads an @import: resolves `href` against `baseUrl`, sets `url` to the
    /// sheet's final URL and `css` to its text. False when it can't be loaded.
    using ImportFetcher = std::function<bool(const std::string& href, const std::string& baseUrl,
                                             std::string& url, std::string& css)>;
    /// Without a fetcher, @import rules are ignored
    void setImportFetcher(ImportFetcher fetcher) { importFetcher_ = std::move(fetcher); }
    /// The document URL: @import in a <style> sheet resolves against it
    void setBaseUrl(const std::string& url) { baseUrl_ = url; }

    /// Add stylesheet from link
    void addStyleSheetFromUrl(const std::string& url, StyleOrigin origin = StyleOrigin::Author);

    /// Compute styles for document
    void computeStyles();

    /// Get computed style for element
    const CSSComputedStyle* getComputedStyle(DOMElement* element);

    /// Computed style of an element's pseudo-element (see StyleResolver)
    HiddenScrollbars hiddenScrollbars(DOMElement* element) { return resolver_.hiddenScrollbars(element); }
    const CSSComputedStyle* getPseudoElementStyle(DOMElement* element, const std::string& pseudo) {
        return resolver_.getPseudoElementStyle(element, pseudo);
    }

    /// `count` changes nobody described (a bare noteDomMutation()) belong to
    /// another page than this engine's: the next pass does not restyle
    /// everything because of them
    void ignoreUndescribedChanges(uint64_t count) { styledVersion_ += count; }

    /// Invalidate styles
    void invalidate(DOMElement* element = nullptr);

    /// What the style passes did (computeStyles drops only the styles the
    /// recorded DOM and sheet changes can reach; style_invalidation.hpp)
    const StyleRecalcStats& styleStats() { return resolver_.stats(); }
    bool lastPassFull() const { return lastPassFull_; }
    size_t lastPassDropped() const { return lastPassDropped_; }
    /// Why the last pass restyled everything ("" for a targeted pass)
    const char* lastPassReason() const { return lastPassReason_; }
    /// ZEPRA_STYLE_STATS=1: the browser logs each pass
    static bool styleStatsEnabled();

    /// Parser access
    CSSParser& parser() { return parser_; }

    /// Style resolver
    StyleResolver& resolver() { return resolver_; }

    /// Gives every shadow tree in the document its own <style> sheets
    /// (call before computing styles; a page without shadow trees costs
    /// nothing). Sheets are parsed once per distinct text.
    void syncShadowStyles(DOMDocument* document);

    /// Whether any loaded stylesheet uses :hover / :active / :focus, i.e.
    /// whether a change of interaction state can change computed styles
    bool usesHoverSelectors() const { return usesHover_; }
    bool usesActiveSelectors() const { return usesActive_; }
    bool usesFocusSelectors() const { return usesFocus_; }
    /// Whether any sheet given to the engine has an attribute selector on
    /// `style` ([style], [style*=...]): then adding or removing the style
    /// attribute can change what matches (it stays true once seen)
    bool usesStyleAttributeSelectors() const { return usesStyleAttribute_; }
    /// Whether any sheet given to the engine has a ::before / ::after rule
    /// (or the CSS 2 :before / :after spelling), so that the layout asks for
    /// generated content only on pages that can have it (stays true once seen)
    bool usesGeneratedContentSelectors() const { return usesGeneratedContent_; }
    /// Whether any style sheet mentions ::marker
    bool usesMarkerSelectors() const { return usesMarkers_; }

    /// Check @supports condition
    bool supports(const std::string& property, const std::string& value);
    bool supportsCondition(const std::string& condition);

    /// CSS namespace
    static std::string escape(const std::string& ident);
    static bool supportsPropertySyntax(const std::string& syntax);

private:
    DOMDocument* document_ = nullptr;
    CSSParser parser_;
    StyleResolver resolver_;
    std::unordered_map<std::string, std::shared_ptr<CSSStyleSheet>> shadowSheetCache_;
    std::vector<std::shared_ptr<CSSStyleSheet>> stylesheets_;
    bool usesHover_ = false;
    bool usesActive_ = false;
    bool usesFocus_ = false;
    bool usesStyleAttribute_ = false;
    bool usesGeneratedContent_ = false;
    bool usesMarkers_ = false;
    void noteStyleAttributeSelectors(const std::string& css);
    ImportFetcher importFetcher_;
    std::string baseUrl_;

    /// Adds a sheet after the sheets its @import rules load. `media` are the
    /// query lists of the @import rules that led here (applied to every rule);
    /// `chain` holds the URLs being imported, to stop import cycles.
    void addSheetWithImports(const std::string& css, StyleOrigin origin, const std::string& href,
                             const std::vector<std::shared_ptr<const MediaQueryList>>& media,
                             std::vector<std::string>& chain);

    /// The DOM version, described-change count and media environment the
    /// cached styles saw (see applyStyleInvalidations)
    uint64_t styledVersion_ = 0;
    uint64_t styledDescribed_ = 0;
    MediaEnvironment styledEnvironment_;
    uint64_t styledMatchVersion_ = 0;
    bool styledOnce_ = false;
    bool lastPassFull_ = false;
    size_t lastPassDropped_ = 0;
    const char* lastPassReason_ = "";
    /// The style pass: drops the cached styles the changes since the last
    /// pass can reach (all of them for an undescribed change, a new
    /// viewport or a sheet change that needs it)
    void applyStyleInvalidations();
    void verifyTargetedPass(const std::vector<StyleChange>& changes);
};

} // namespace Zepra::WebCore
