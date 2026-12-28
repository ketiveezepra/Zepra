// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file focus_navigation.hpp
 * @brief Where the Tab key goes in one document (HTML 6.6.4 "sequential
 *        focus navigation"), on the plain DOM. A frame's document has an
 *        order of its own: its element is one stop here, and the browser
 *        goes on inside of it.
 */

#pragma once

#include "browser/dom.hpp"

#include <functional>
#include <vector>

namespace Zepra::WebCore {

/// Whether the user can see an element (it has a box, and is not visibility: hidden)
using RenderedTest = std::function<bool(const DOMElement*)>;

/// The next stop after `from` (before it when `backward`), or null at the
/// end. `from` is the element with focus or where the user last pressed;
/// null: from the start of the document (its end when `backward`).
///
/// Positive tabindexes come first, in their order, then the other focusable
/// elements in tree order. A shadow tree, and what a slot shows, are scopes:
/// ordered by themselves, where the host or the slot stands. A radio group
/// is one stop.
DOMElement* nextFocusStop(const DOMDocument& document, const DOMNode* from, bool backward,
                          const RenderedTest& rendered);

} // namespace Zepra::WebCore
