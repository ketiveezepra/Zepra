// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * layout_geometry.h - Where elements are, read from the LayoutBox tree, for
 * the geometry page scripts see (getBoundingClientRect, offset*, client*,
 * scroll*; see scripting/page_geometry.hpp).
 *
 * A box's x/y are its border-box origin relative to its parent box's, and
 * paintBox puts the root box at the page origin minus the scroll position, so
 * an element's place in the viewport is that origin plus the sum of the
 * offsets down to its box. A position: fixed box is placed in the viewport
 * instead (its x/y are viewport coordinates and scrolling does not move it),
 * and a position: sticky box is moved as paintBox moves it.
 *
 * An element owns the boxes built for it (domElement) that are not inside
 * another box of its own: its principal box, or the text runs of an element
 * that has none. Anonymous boxes belong to no element; the root box is the
 * body's.
 */

#pragma once

#include "layout_engine.h"
#include "box_transform.h"
#include "scripting/page_geometry.hpp"

#include <unordered_map>
#include <vector>

namespace ZepraBrowser {

/// The painted page: its box tree and where it sits in the viewport
struct PageLayout {
    const LayoutBox* root = nullptr;
    const Zepra::WebCore::DOMElement* body = nullptr;             ///< owns the root box
    const Zepra::WebCore::DOMElement* documentElement = nullptr;  ///< <html>: the whole page
    float originX = 0, originY = 0;  ///< where paintBox puts the root box, viewport coordinates, unscrolled
    float scrollX = 0, scrollY = 0;
    float viewportWidth = 0, viewportHeight = 0;
    float scrollbarWidth = 0;        ///< what the page's vertical scrollbar takes of viewportWidth
    float viewX = 0, viewY = 0;  ///< the viewport's corner in the space of screenX/screenY
};

/// Size of the scrollable page: at least the viewport (what <html> reports
/// as scrollWidth/scrollHeight; the browser scrolls by at most height - viewport)
float documentWidth(const PageLayout& page);
float documentHeight(const PageLayout& page);

/**
 * @brief The boxes of every element, found in one walk of the tree. Holds
 * pointers into the tree: build it again after the tree is rebuilt or laid
 * out again. Scrolling needs no rebuild (positions are kept unscrolled; the
 * page's and each scroll container's position are applied when asked).
 */
class LayoutGeometryIndex {
public:
    void build(const PageLayout& page);
    void clear() { boxes_.clear(); containers_.clear(); stickies_.clear(); texts_.clear(); }

    /// The element's boxes in viewport coordinates at the page's scroll
    /// position; `withScrollSize` also measures its content (a walk of its subtree)
    Zepra::WebCore::ElementGeometry geometryOf(const PageLayout& page, const Zepra::WebCore::DOMElement* element,
                                               bool withScrollSize) const;

    /// The element's first box (its principal box), null when it has none
    const LayoutBox* principalBox(const Zepra::WebCore::DOMElement* element) const;

    /// How far the boxes of the element are moved by the scroll containers
    /// around them (the sum of their scroll positions)
    ScrollOffset ancestorScroll(const Zepra::WebCore::DOMElement* element) const;

    /// Sets screenX/screenY of every box to where paintBox draws it at the
    /// scroll positions of now: fixed and sticky boxes too, and those out of
    /// view, which are not painted
    void place(const PageLayout& page) const;

    /// The elements at a point of the viewport, the topmost first (CSSOM View
    /// §5): place() is called for it. <html> is last, when the point is in
    /// the viewport at all.
    std::vector<const Zepra::WebCore::DOMElement*> elementsAt(const PageLayout& page, float x, float y) const;

    /// The rectangles in the viewport of the bytes [start, end) of a text
    /// node, one on each line they are on; no wider than a caret for start == end
    std::vector<Zepra::WebCore::GeometryRect> textRects(const PageLayout& page, const Zepra::WebCore::DOMNode* text,
                                                        size_t start, size_t end) const;
    /// The place between two characters nearest to a point of the viewport;
    /// a null node where the point is on no element
    Zepra::WebCore::TextPosition caretAt(const PageLayout& page, float x, float y) const;

private:
    struct Placed {
        const LayoutBox* box;
        float x, y;     ///< border-box origin, relative to the root box's, unscrolled
        int container;  ///< innermost scroll container around the box (containers_), -1: none
        bool transformed = false;  ///< the box or an ancestor has a transform:
        Affine matrix;             ///< where its root-relative points appear (scrolling aside)
        /// In a position: fixed box (or the box itself): x/y are viewport
        /// coordinates, and the page's scroll position does not move it
        bool fixed = false;
        int sticky = -1;  ///< innermost position: sticky box around it or itself (stickies_), -1: none
    };
    struct Container {
        const LayoutBox* box;
        int parent;  ///< the scroll container around this one, -1: none
        float x = 0, y = 0;  ///< border-box origin, as Placed's
        bool fixed = false;
        int sticky = -1;     ///< the sticky box around the container, -1: none
    };
    /// A position: sticky box: paintBox moves it (and its content) from its
    /// in-flow place by an amount that depends on the scroll positions
    struct Sticky {
        const LayoutBox* box;
        const LayoutBox* parent;
        float parentX = 0, parentY = 0;  ///< the parent's border-box origin, as Placed's
        int container = -1;              ///< its scrollport (containers_), -1: the viewport
        int outer = -1;                  ///< the sticky box around its parent, -1: none
        bool fixed = false;
    };
    struct Shift { float x = 0, y = 0; };
    std::unordered_map<const Zepra::WebCore::DOMElement*, std::vector<Placed>> boxes_;
    std::vector<Container> containers_;
    std::vector<Sticky> stickies_;
    std::vector<Placed> texts_;  ///< the runs of text nodes (LayoutBox::textNode), in tree order

    /// A rectangle of a box's content where it appears in the viewport
    Zepra::WebCore::GeometryRect inViewport(const PageLayout& page, const Placed& p, float x, float y, float w, float h) const;

    ScrollOffset scrollAround(int container) const;
    /// How far the sticky box `sticky`, with the sticky boxes around it, is
    /// moved at the page's and the containers' scroll positions
    Shift stickyShift(const PageLayout& page, int sticky) const;
};

/**
 * @brief Sets screenX/screenY of every box the way paintBox would, without
 * painting: the root at (x + root.x, y + root.y - scrollY). Hit-testing reads
 * them, so a tree rebuilt between frames (a script read geometry after
 * changing the DOM) can be hit-tested before it is painted. The content of
 * a scroll container is moved by its scroll position, as paintBox draws it.
 */
void placeBoxes(const LayoutBox& root, float x, float y, float scrollY);

}  // namespace ZepraBrowser
