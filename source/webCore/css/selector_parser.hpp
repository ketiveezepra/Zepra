// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file selector_parser.hpp
 * @brief Selectors (Selectors 4) parsed once into what matching needs
 */

#pragma once

#include "css/css_selector.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace Zepra::WebCore {

struct ComplexSelector;
using ComplexSelectorList = std::vector<ComplexSelector>;

/// [name], [name=value], [name~=value] ... with the case flag
struct AttributeTest {
    std::string name;        // lower case
    char op = 0;             // 0: present; '=', '~', '|', '^', '$', '*'
    std::string value;
    bool ignoreCase = false;
};

struct PseudoClassTest {
    std::string name;        // lower case
    std::string argument;    // raw text
    int a = 0, b = 0;        // An+B of the nth-* ones
    /// The selectors of :is(), :where(), :not(), :has(), :host(),
    /// :host-context() and :nth-child(... of S)
    std::shared_ptr<const ComplexSelectorList> selectors;
};

/// "a.b#c[d]:e": simple selectors that all apply to one element. Names have
/// their escapes resolved.
struct CompoundSelector {
    std::string tag;                     // lower case; "" for any
    std::vector<std::string> ids, classes;
    std::vector<AttributeTest> attributes;
    std::vector<PseudoClassTest> pseudoClasses;
    bool namesHost = false;              // has :host or :host-context()
    /// Nothing but a tag, ids and classes
    bool simple() const { return attributes.empty() && pseudoClasses.empty(); }
    bool empty() const { return tag.empty() && ids.empty() && classes.empty() && simple(); }
};

/// Compounds joined by combinators: compounds[i] combinators[i] compounds[i+1]
struct ComplexSelector {
    std::vector<CompoundSelector> compounds;
    std::vector<char> combinators;       // ' ', '>', '+', '~'
    char leading = 0;                    // a relative selector's (":has(> a)") combinator
    std::string pseudoElement;           // the one it ends in, lower case
    std::string pseudoElementArgument;   // ::part(x), ::slotted(x)
    Selector::Specificity specificity;
    /// Hashes of the tags, ids and classes the element's ancestors must have
    std::vector<uint64_t> ancestorHashes;
};

/// How unreadable selectors in a list are handled
enum class SelectorListKind {
    Strict,     // one makes the whole list invalid (style rules, :not())
    Forgiving,  // they are left out (:is(), :where())
};

/// Parses a selector list. False when it is invalid (`out` is then empty);
/// `relative` selectors may start with a combinator.
bool parseSelectorList(const std::string& text, ComplexSelectorList& out,
                       SelectorListKind kind = SelectorListKind::Strict, bool relative = false);

/// The parts of a selector list between its top-level commas, trimmed
std::vector<std::string> splitSelectorText(const std::string& text);

/// Hash of a tag ('t'), id ('#') or class ('.') for the ancestor filter
uint64_t selectorNameHash(char kind, const char* text, size_t length);

/// A nested rule's selector (CSS Nesting 1 §3) with `&` replaced by the
/// rule around it; "" when it can match nothing
std::string resolveNestedSelector(const std::string& nested, const std::string& parent);

} // namespace Zepra::WebCore
