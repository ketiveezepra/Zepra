// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * layout_geometry.cpp - Element geometry for page scripts, from the
 * LayoutBox tree (see layout_geometry.h)
 */

#include "layout_geometry.h"

#include <algorithm>

namespace ZepraBrowser {

using Zepra::WebCore::DOMElement;
using Zepra::WebCore::ElementGeometry;
using Zepra::WebCore::GeometryRect;

float documentWidth(const PageLayout& page) {
    // The browser does not scroll sideways: the page is as wide as the viewport
    return page.viewportWidth;
}

float documentHeight(const PageLayout& page) {
    float height = page.root ? pageContentHeight(*page.root) : 0;
    return std::max(page.viewportHeight, height);
}

void LayoutGeometryIndex::build(const PageLayout& page) {
    boxes_.clear();
    containers_.clear();
    stickies_.clear();
    if (!page.root) return;
    // layoutBlock puts the root at its margin (body's), and paintBox draws it there
    const float rootX = page.root->x, rootY = page.root->y;
    if (page.body) boxes_[page.body].push_back({page.root, rootX, rootY, -1});
    // Iterative walk: pages nest deeper than the stack likes
    struct Item {
        const LayoutBox* box;
        float x, y;
        const DOMElement* parentOwner;
        int container;  // innermost scroll container around the box
        bool transformed;
        Affine matrix;  // the transforms of its ancestors
        const LayoutBox* parent;
        float parentX, parentY;
        bool fixed;  // inside a position: fixed box
        int sticky;  // innermost position: sticky box around it
        // The box of its parent element and where that is, for its perspective
        const LayoutBox* holder;
        float holderX, holderY;
        int space;  // the 3D space it is in (spaces), -1: none
    };
    std::vector<Item> stack;
    // The boxes that share their 3D space with their children (sharesSpace):
    // the product of the matrices of the 3D rendering context, and the
    // transforms around that
    struct Space {
        Matrix4 matrix;
        Affine around;
    };
    std::vector<Space> spaces;
    const DOMElement* rootOwner = page.body ? page.body : page.root->domElement;
    // Children pushed in reverse so the walk keeps tree order
    auto pushChildren = [&](const LayoutBox& box, float x, float y, const DOMElement* owner, int container,
                            bool transformed, const Affine& matrix, bool fixed, int sticky,
                            const LayoutBox* holder, float holderX, float holderY, int space) {
        if (!box.anonymous) {
            holder = &box;
            holderX = x;
            holderY = y;
        }
        for (auto it = box.children.rbegin(); it != box.children.rend(); ++it) {
            stack.push_back({&*it, x + it->x, y + it->y, owner, container, transformed, matrix, &box, x, y, fixed,
                             sticky, holder, holderX, holderY, space});
        }
    };
    pushChildren(*page.root, rootX, rootY, rootOwner, -1, false, Affine(), false, -1, nullptr, 0, 0, -1);
    while (!stack.empty()) {
        Item item = stack.back();
        stack.pop_back();
        const LayoutBox& box = *item.box;
        if (box.type == LayoutType::None) continue;
        if (box.positionType == 3) {
            // position: fixed (CSS Positioned Layout 3 §2.1): its containing
            // block is the viewport. layoutPositioned left its x/y in
            // viewport coordinates, and paintBox draws it there whatever its
            // ancestors' places, scroll positions and clips are. (One held
            // by a transformed ancestor was made absolute by layout.)
            item.x = box.x;
            item.y = box.y;
            item.container = -1;
            item.transformed = false;
            item.matrix = Affine();
            item.fixed = true;
            item.sticky = -1;
            item.holder = nullptr;
            item.space = -1;
        } else if (box.positionType == 4 && item.parent) {
            stickies_.push_back({item.box, item.parent, item.parentX, item.parentY, item.container, item.sticky,
                                 item.fixed});
            item.sticky = (int)stickies_.size() - 1;
        }
        // A transform moves where the box and its content appear (CSS
        // Transforms 1 §6: getBoundingClientRect is of the transformed box)
        Affine own;
        int space = box.anonymous ? item.space : -1;
        const bool shares = sharesSpace(box);
        if (item.space >= 0 || shares ||
            (item.holder && item.holder->perspective > 0 && !box.transform.empty())) {
            Matrix4 matrix;
            const bool moved = boxMatrix(box, item.x, item.y, item.holder, item.holderX, item.holderY, matrix);
            Affine around = item.matrix;
            if (item.space >= 0) {
                around = spaces[(size_t)item.space].around;
                matrix = spaces[(size_t)item.space].matrix * matrix;
            }
            if (moved) {
                item.matrix = around * matrix.flatten();
                item.transformed = item.transformed || !item.matrix.isIdentity();
            }
            if (shares) {
                spaces.push_back({matrix, around});
                space = (int)spaces.size() - 1;
            }
        } else if (boxTransform(box, item.x, item.y, own)) {
            item.matrix = item.transformed ? item.matrix * own : own;
            item.transformed = true;
        }
        const DOMElement* owner = box.domElement;
        if (owner && !box.anonymous && owner != item.parentOwner) {
            Placed placed{item.box, item.x, item.y, item.container};
            placed.transformed = item.transformed;
            placed.matrix = item.matrix;
            placed.fixed = item.fixed;
            placed.sticky = item.sticky;
            boxes_[owner].push_back(placed);
        }
        int inner = item.container;
        if (isScrollContainer(box)) {
            containers_.push_back({item.box, item.container, item.x, item.y, item.fixed, item.sticky});
            inner = (int)containers_.size() - 1;
        }
        pushChildren(box, item.x, item.y, owner, inner, item.transformed, item.matrix, item.fixed, item.sticky,
                     item.holder, item.holderX, item.holderY, space);
    }
}

// The same rule as paintBox's (layout_engine.cpp, stickyShift): the box stays
// `top`/`bottom`/`left`/`right` inside its scrollport without leaving its
// parent's content box (CSS Positioned Layout 3 §3.4), so scripts read the
// box where it is painted.
LayoutGeometryIndex::Shift LayoutGeometryIndex::stickyShift(const PageLayout& page, int sticky) const {
    Shift total;
    if (sticky < 0) return total;
    // Outermost first: an outer sticky box carries the inner ones with it
    std::vector<int> chain;
    for (int s = sticky; s >= 0; s = stickies_[(size_t)s].outer) chain.push_back(s);
    std::unordered_map<int, Shift> done;  // the total shift of each box of the chain
    auto shiftOf = [&](int s) { return s < 0 ? Shift{} : done[s]; };
    const float vpW = layoutViewportWidth(), vpH = layoutViewportHeight();
    auto given = [](const LayoutLength& l) { return l.isSet() && !l.isAuto(); };
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        const Sticky& st = stickies_[(size_t)*it];
        const LayoutBox& child = *st.box;
        const LayoutBox& parent = *st.parent;
        const Shift outer = shiftOf(st.outer);
        const float baseX = st.fixed ? 0 : page.originX - page.scrollX;
        const float baseY = st.fixed ? 0 : page.originY - page.scrollY;
        const ScrollOffset around = scrollAround(st.container);
        const float parentX = baseX + st.parentX - around.x + outer.x;
        const float parentY = baseY + st.parentY - around.y + outer.y;
        // The scrollport: the nearest scroll container's padding box, or the viewport
        float x0 = 0, y0 = 0, x1 = page.viewportWidth, y1 = page.viewportHeight;
        if (st.container >= 0) {
            const Container& c = containers_[(size_t)st.container];
            const ScrollOffset outside = scrollAround(c.parent);
            // A container inside the chain moves with the sticky box around it
            const Shift moved = shiftOf(c.sticky);
            x0 = (c.fixed ? 0 : page.originX - page.scrollX) + c.x - outside.x + moved.x + c.box->borderLeft;
            y0 = (c.fixed ? 0 : page.originY - page.scrollY) + c.y - outside.y + moved.y + c.box->borderTop;
            x1 = x0 + std::max(0.0f, c.box->width - c.box->borderLeft - c.box->borderRight);
            y1 = y0 + std::max(0.0f, c.box->height - c.box->borderTop - c.box->borderBottom);
        }
        float parentW = parent.width, parentH = parent.height;
        if (isScrollContainer(parent)) scrollableSize(parent, parentW, parentH);
        const float cbLeft = parentX + parent.borderLeft + parent.paddingLeft;
        const float cbTop = parentY + parent.borderTop + parent.paddingTop;
        const float cbRight = parentX + parentW - parent.borderRight - parent.paddingRight;
        const float cbBottom = parentY + parentH - parent.borderBottom - parent.paddingBottom;
        const float x = parentX + child.x, y = parentY + child.y;
        float dx = 0, dy = 0;
        if (given(child.cssTop)) {
            float want = y0 + child.cssTop.resolve(y1 - y0, child.fontSize, vpW, vpH) - y;
            if (want > 0) dy = std::max(0.0f, std::min(want, cbBottom - child.marginBottom - (y + child.height)));
        }
        if (dy == 0 && given(child.cssBottom)) {
            float want = y1 - child.cssBottom.resolve(y1 - y0, child.fontSize, vpW, vpH) - (y + child.height);
            if (want < 0) dy = std::min(0.0f, std::max(want, cbTop + child.marginTop - y));
        }
        if (given(child.cssLeft)) {
            float want = x0 + child.cssLeft.resolve(x1 - x0, child.fontSize, vpW, vpH) - x;
            if (want > 0) dx = std::max(0.0f, std::min(want, cbRight - child.marginRight - (x + child.width)));
        }
        if (dx == 0 && given(child.cssRight)) {
            float want = x1 - child.cssRight.resolve(x1 - x0, child.fontSize, vpW, vpH) - (x + child.width);
            if (want < 0) dx = std::min(0.0f, std::max(want, cbLeft + child.marginLeft - x));
        }
        done[*it] = {outer.x + dx, outer.y + dy};
    }
    return done[sticky];
}

ScrollOffset LayoutGeometryIndex::scrollAround(int container) const {
    ScrollOffset sum;
    for (int c = container; c >= 0; c = containers_[c].parent) {
        ScrollOffset o = scrollOffsetOf(*containers_[c].box);
        sum.x += o.x;
        sum.y += o.y;
    }
    return sum;
}

const LayoutBox* LayoutGeometryIndex::principalBox(const DOMElement* element) const {
    auto found = boxes_.find(element);
    return found == boxes_.end() || found->second.empty() ? nullptr : found->second.front().box;
}

ScrollOffset LayoutGeometryIndex::ancestorScroll(const DOMElement* element) const {
    auto found = boxes_.find(element);
    return found == boxes_.end() || found->second.empty() ? ScrollOffset{} : scrollAround(found->second.front().container);
}

ElementGeometry LayoutGeometryIndex::geometryOf(const PageLayout& page, const DOMElement* element,
                                                bool withScrollSize) const {
    ElementGeometry g;
    if (!element || !page.root) return g;
    if (element == page.documentElement) {
        // The whole page, scrolled with it
        g.hasBox = true;
        g.rects.push_back({-page.scrollX, -page.scrollY, documentWidth(page), documentHeight(page)});
        g.scrollWidth = documentWidth(page);
        g.scrollHeight = documentHeight(page);
        return g;
    }
    auto found = boxes_.find(element);
    if (found == boxes_.end() || found->second.empty()) return g;

    g.hasBox = true;
    for (const Placed& p : found->second) {
        ScrollOffset s = scrollAround(p.container);
        // A fixed box and its content are placed in the viewport: the page's
        // origin and scroll position do not move them
        const float left = p.fixed ? 0 : page.originX - page.scrollX;
        const float top = p.fixed ? 0 : page.originY - page.scrollY;
        const Shift stuck = stickyShift(page, p.sticky);
        auto add = [&](float x, float y, float w, float h) {
            if (p.transformed) {
                // (the rects before this one were not transformed: they are their own layout rects)
                if (g.layoutRects.empty()) g.layoutRects = g.rects;
                g.layoutRects.push_back({left + x - s.x + stuck.x, top + y - s.y + stuck.y, w, h});
                p.matrix.mapRect(x, y, w, h);
            } else if (!g.layoutRects.empty()) {
                g.layoutRects.push_back({left + x - s.x + stuck.x, top + y - s.y + stuck.y, w, h});
            }
            g.rects.push_back({left + x - s.x + stuck.x, top + y - s.y + stuck.y, w, h});
        };
        // An inline box has a rectangle on each line (CSSOM View §6)
        if (p.box->fragments.empty()) add(p.x, p.y, p.box->width, p.box->height);
        for (const LayoutBox::InlineFragment& f : p.box->fragments) add(p.x + f.x, p.y + f.y, f.width, f.height);
    }
    const Placed& first = found->second.front();
    const LayoutBox& box = *first.box;
    g.inlineBox = box.type == LayoutType::Inline;
    g.boxWidth = box.width;
    g.boxHeight = box.height;
    g.position = box.positionType;
    g.borderTop = box.borderTop;
    g.borderRight = box.borderRight;
    g.borderBottom = box.borderBottom;
    g.borderLeft = box.borderLeft;
    g.scrollContainer = isScrollContainer(box);
    if (g.scrollContainer) {
        ScrollOffset at = scrollOffsetOf(box);
        g.scrollLeft = at.x;
        g.scrollTop = at.y;
    }
    if (!withScrollSize) return g;

    // Scrollable size: the padding box, grown to reach the furthest
    // descendant plus the end padding
    float w = 0, h = 0;
    scrollableSize(box, w, h);
    g.scrollWidth = w;
    g.scrollHeight = h;
    return g;
}

void placeBoxes(const LayoutBox& root, float x, float y, float scrollY) {
    struct Item {
        const LayoutBox* box;
        float x, y;
    };
    std::vector<Item> stack{{&root, x + root.x, y + root.y - scrollY}};
    while (!stack.empty()) {
        Item item = stack.back();
        stack.pop_back();
        item.box->screenX = item.x;
        item.box->screenY = item.y;
        // paintBox draws a scroll container's content moved by its position
        ScrollOffset s = scrollOffsetOf(*item.box);
        for (const LayoutBox& child : item.box->children) {
            if (child.type != LayoutType::None)
                stack.push_back({&child, item.x + child.x - s.x, item.y + child.y - s.y});
        }
    }
}

}  // namespace ZepraBrowser
