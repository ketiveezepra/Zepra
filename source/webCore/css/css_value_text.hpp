// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file css_value_text.hpp
 * @brief Specified values as text (CSSOM 1 §6.7.2 "serialize a CSS value")
 *        and the declaration block behind element.style (§6.6).
 *
 * Scripts read back what they wrote: animation libraries take their start
 * values from element.style, so "#ff0000" has to come back as
 * "rgb(255, 0, 0)" and "translate(0,0)" as "translate(0px, 0px)".
 */

#pragma once

#include "css/css_computed_style.hpp"

#include <string>
#include <utility>
#include <vector>

namespace Zepra::WebCore {

/// A colour as rgb() or rgba(), the alpha with the fewest digits that give
/// the stored one back
std::string serializeCssColor(const CSSColor& color);

/// The canonical text of a valid specified value: keywords and units in lower
/// case, numbers in their shortest form, lengths of 0 with their unit,
/// colours as rgb(), strings and url() in double quotes, one space or ", "
/// between the parts, the sum in calc() worked out. A value with var() or
/// env() stays as written.
std::string serializeCssValue(const std::string& property, const std::string& value);

/// Adds what the escape at s[i] (a backslash) stands for to `out` and moves i
/// past it: one to six hex digits and a white space are a code point, a line
/// break is nothing, any other character is itself (CSS Syntax 3 §4.3.7)
void appendCssEscape(const std::string& s, size_t& i, std::string& out);

/// `value` with the relative URLs of its url() functions resolved against
/// `base` (a stylesheet's URL, or the document's): url("https://...").
/// Fragments ("#id"), data: URLs and what does not resolve stay as written.
std::string withAbsoluteUrls(const std::string& value, const std::string& base);

/// A value whose math functions have no more to resolve ("calc(150ms * 2)",
/// "calc(45deg / 2)", "105%" of scale) as the plain times, angles and numbers
/// it computes to ("0.3s", "22.5deg", "1.05"). Others come back as they are.
std::string cssComputedMath(const std::string& property, const std::string& value);

/// The longhands of a shorthand this file takes apart ("margin", "border",
/// "transition", ...); empty for any other property
const std::vector<std::string>& cssLonghandsOf(const std::string& shorthand);

/// The value of a shorthand from the ones of its longhands, in the order of
/// cssLonghandsOf(). Empty when no value of the shorthand means the same.
std::string cssShorthandValue(const std::string& shorthand, const std::vector<std::string>& longhands);

/// Whether element.style has the property: the ones the engine applies, their
/// shorthands, and the hints a script may set without effect here
bool isKnownCssProperty(const std::string& name);

/// The declarations of a style attribute as CSSOM keeps them: shorthands are
/// their longhands, every value is canonical, and text() puts the shorthands
/// together again.
class InlineStyleBlock {
public:
    struct Entry {
        std::string name;
        std::string value;
        bool important = false;
    };

    InlineStyleBlock() = default;
    /// `quirks`: of a document in quirks mode, where "width: 10" is 10px
    explicit InlineStyleBlock(const std::string& styleAttribute, bool quirks = false);

    size_t length() const { return entries_.size(); }
    const Entry& at(size_t index) const { return entries_[index]; }

    /// "" for a property that is not declared, and for a shorthand whose
    /// longhands are not all there or have no common shorthand value
    std::string value(const std::string& property) const;
    /// "important" or ""
    std::string priority(const std::string& property) const;
    /// False (and nothing changes) for an invalid value or an unknown property
    bool set(const std::string& property, const std::string& value, bool important);
    /// The value it had; a shorthand takes its longhands with it
    std::string remove(const std::string& property);
    /// "color: red; margin: 1px 2px;"
    std::string text() const;

private:
    std::vector<Entry> entries_;
    bool quirks_ = false;

    const Entry* find(const std::string& name) const;
    void put(const std::string& name, const std::string& value, bool important);
};

} // namespace Zepra::WebCore
