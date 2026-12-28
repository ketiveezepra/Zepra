// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * layout_geometry.cpp - Element geometry for page scripts, from the
 * LayoutBox tree (see layout_geometry.h)
 */

#include "layout_geometry.h"
#include "browser/dom.hpp"

#include <algorithm>
#include <cmath>

namespace ZepraBrowser {

using Zepra::WebCore::DOMElement;
using Zepra::WebCore::DOMNode;
using Zepra::WebCore::ElementGeometry;
using Zepra::WebCore::GeometryRect;

float documentWidth(const PageLayout& page) {
    // The browser does not scroll sideways: the page is as wide as the viewport beside its scrollbar
    return std::max(0.0f, page.viewportWidth - page.scrollbarWidth);
}

float documentHeight(const PageLayout& page) {
    float height = page.root ? pageContentHeight(*page.root) : 0;
    return std::max(page.viewportHeight, height);
}

void LayoutGeometryIndex::build(const PageLayout& page) {
    boxes_.clear();
    containers_.clear();
    stickies_.clear();
    texts_.clear();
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
        if (box.textNode) {
            Placed placed{item.box, item.x, item.y, item.container};
            placed.transformed = item.transformed;
            placed.matrix = item.matrix;
            placed.fixed = item.fixed;
            placed.sticky = item.sticky;
            texts_.push_back(placed);
        }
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
    g.gridTracks = box.gridTracks;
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

void LayoutGeometryIndex::place(const PageLayout& page) const {
    if (!page.root) return;
    // How far each sticky box is moved from its place in its parent
    std::unordered_map<const LayoutBox*, Shift> moved;
    for (size_t s = 0; s < stickies_.size(); s++) {
        const Shift total = stickyShift(page, (int)s), outer = stickyShift(page, stickies_[s].outer);
        moved[stickies_[s].box] = {total.x - outer.x, total.y - outer.y};
    }
    struct Item {
        const LayoutBox* box;
        float x, y;
    };
    std::vector<Item> stack{{page.root, page.viewX + page.originX - page.scrollX + page.root->x,
                             page.viewY + page.originY - page.scrollY + page.root->y}};
    while (!stack.empty()) {
        const Item item = stack.back();
        stack.pop_back();
        item.box->screenX = item.x;
        item.box->screenY = item.y;
        const ScrollOffset s = scrollOffsetOf(*item.box);
        for (const LayoutBox& child : item.box->children) {
            if (child.type == LayoutType::None) continue;
            float x = item.x + child.x - s.x, y = item.y + child.y - s.y;
            if (child.positionType == 3) {
                x = page.viewX + child.x;
                y = page.viewY + child.y;
            } else if (child.positionType == 4) {
                if (auto by = moved.find(&child); by != moved.end()) {
                    x += by->second.x;
                    y += by->second.y;
                }
            }
            stack.push_back({&child, x, y});
        }
    }
}

std::vector<const DOMElement*> LayoutGeometryIndex::elementsAt(const PageLayout& page, float x, float y) const {
    std::vector<const DOMElement*> elements;
    if (!page.root || !(x >= 0) || !(y >= 0) || x >= page.viewportWidth || y >= page.viewportHeight) return elements;
    place(page);
    auto add = [&](const DOMElement* element) {
        // (an element and its text are two boxes)
        if (element && std::find(elements.begin(), elements.end(), element) == elements.end()) elements.push_back(element);
    };
    for (const LayoutBox* box : boxesAtPoint(*page.root, page.viewX + x, page.viewY + y))
        add(box == page.root ? page.body : box->domElement);
    add(page.documentElement);
    return elements;
}

GeometryRect LayoutGeometryIndex::inViewport(const PageLayout& page, const Placed& p, float x, float y, float w,
                                             float h) const {
    if (p.transformed) p.matrix.mapRect(x, y, w, h);
    const ScrollOffset s = scrollAround(p.container);
    const Shift stuck = stickyShift(page, p.sticky);
    return {(p.fixed ? 0 : page.originX - page.scrollX) + x - s.x + stuck.x,
            (p.fixed ? 0 : page.originY - page.scrollY) + y - s.y + stuck.y, w, h};
}

namespace {

size_t characterLength(const std::string& s, size_t i) {
    const auto lead = static_cast<unsigned char>(s[i]);
    const size_t n = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
    return std::min(n, s.size() - i);
}

bool isWhiteSpace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }

// Where in the run's text (its white space collapsed, its case transformed)
// each byte of the node's data went: a character is a character in both, and
// of a run of white space the first ones are what is left of it
std::vector<size_t> runOffsets(const std::string& data, const std::string& text) {
    std::vector<size_t> at(data.size() + 1, 0);
    size_t to = 0;
    for (size_t i = 0; i < data.size();) {
        const size_t length = characterLength(data, i);
        for (size_t k = 0; k < length; k++) at[i + k] = to;
        if (to < text.size() && (!isWhiteSpace(data[i]) || isWhiteSpace(text[to]))) to += characterLength(text, to);
        i += length;
    }
    at[data.size()] = to;
    return at;
}

// One painted line of a text run, relative to its box
struct RunLine {
    size_t start = 0, length = 0;
    float x = 0, y = 0, width = 0, wordSpacing = 0, spaceLeft = 0, spaceRight = 0;
    bool rtl = false;
};

std::vector<RunLine> linesOf(const LayoutBox& box) {
    std::vector<RunLine> lines;
    for (const LayoutBox::TextLine& l : box.textLines) {
        if (l.start > box.text.size()) continue;
        lines.push_back({l.start, std::min(l.length, box.text.size() - l.start), l.x, l.y, l.width, l.wordSpacing,
                         l.spaceLeft, l.spaceRight, l.rtl});
    }
    if (!lines.empty()) return lines;
    // One line at the content edge, aligned as it is painted
    RunLine line;
    line.length = box.text.size();
    line.width = measureTextWidth(box.text, box.fontSize, &box);
    line.x = box.textAlign == 1 ? (box.width - line.width) / 2
           : box.textAlign == 2 ? box.width - box.paddingRight - line.width : box.paddingLeft;
    line.y = box.paddingTop;
    lines.push_back(line);
    return lines;
}

// From the line's start to the byte `at` of the run's text
float advanceTo(const LayoutBox& box, const RunLine& line, size_t at) {
    if (at <= line.start) return 0;
    if (at >= line.start + line.length) return line.width;
    const std::string part = box.text.substr(line.start, at - line.start);
    return measureTextWidth(part, box.fontSize, &box) +
           line.wordSpacing * static_cast<float>(std::count(part.begin(), part.end(), ' '));
}

// The glyphs' part of a line: from the font's ascent to its descent
void glyphExtent(const LayoutBox& box, float& top, float& height) {
    const bool known = box.fontAscent > 0;
    const float ascent = known ? box.fontAscent : 0.93f * box.fontSize, descent = known ? box.fontDescent : 0.24f * box.fontSize;
    top = box.fontSize + box.halfLeadingShift() - ascent;
    height = ascent + descent;
}

}  // namespace

std::vector<GeometryRect> LayoutGeometryIndex::textRects(const PageLayout& page, const DOMNode* text, size_t start,
                                                         size_t end) const {
    std::vector<GeometryRect> rects;
    if (!text) return rects;
    for (const Placed& p : texts_) {
        if (p.box->textNode != text) continue;
        const LayoutBox& box = *p.box;
        const std::string data = text->nodeValue();
        const std::vector<size_t> offsets = runOffsets(data, box.text);
        start = std::min(start, data.size());
        end = std::clamp(end, start, data.size());
        const size_t from = offsets[start], to = offsets[end];
        float top = 0, height = 0;
        glyphExtent(box, top, height);
        const std::vector<RunLine> lines = linesOf(box);
        for (size_t i = 0; i < lines.size(); i++) {
            const RunLine& line = lines[i];
            const size_t lineEnd = line.start + line.length;
            const bool caret = start == end;
            // A caret between two lines is at the start of the second
            if (caret ? from > lineEnd || (i + 1 < lines.size() && from >= lines[i + 1].start) : from >= lineEnd || to <= line.start)
                continue;
            float x0 = advanceTo(box, line, from), x1 = caret ? x0 : advanceTo(box, line, to);
            if (line.rtl) {
                const float width = line.width;
                std::swap(x0, x1);
                x0 = width - x0;
                x1 = width - x1;
            }
            if (start == 0 && !caret) x0 -= line.spaceLeft;
            if (end == data.size() && !caret) x1 += line.spaceRight;
            rects.push_back(inViewport(page, p, p.x + line.x + x0, p.y + line.y + top, x1 - x0, height));
            if (caret) break;
        }
        break;
    }
    return rects;
}

Zepra::WebCore::TextPosition LayoutGeometryIndex::caretAt(const PageLayout& page, float x, float y) const {
    const std::vector<const DOMElement*> elements = elementsAt(page, x, y);
    if (elements.empty()) return {};
    // The nearest line of the text in the topmost element there: by its
    // height first, then along it
    const Placed* nearest = nullptr;
    const DOMNode* node = nullptr;
    RunLine at;
    float bestY = INFINITY, bestX = INFINITY, along = 0;
    for (const Placed& p : texts_) {
        // Which nodes are still there is what the tree under the element says
        const DOMElement* owner = p.box->domElement;
        const DOMNode* inside = owner;
        while (inside && inside != elements.front()) inside = inside->parentNode();
        if (!inside) continue;
        const float lineHeight = p.box->lineBoxHeight();
        for (const RunLine& line : linesOf(*p.box)) {
            const GeometryRect r = inViewport(page, p, p.x + line.x, p.y + line.y, line.width, lineHeight);
            const auto away = [](double v, double low, double size) {
                return static_cast<float>(v < low ? low - v : v > low + size ? v - low - size : 0);
            };
            const float dy = away(y, r.y, r.height), dx = away(x, r.x, r.width);
            if (dy > bestY || (dy == bestY && dx >= bestX)) continue;
            bestY = dy;
            bestX = dx;
            nearest = &p;
            node = p.box->textNode;
            at = line;
            along = r.width > 0 ? static_cast<float>((x - r.x) / r.width) * line.width : 0;
        }
    }
    if (!nearest) return {elements.front(), 0};
    const LayoutBox& box = *nearest->box;
    if (at.rtl) along = at.width - along;
    size_t hit = at.start;
    float before = 0;
    while (hit < at.start + at.length) {
        const size_t next = hit + characterLength(box.text, hit);
        const float after = advanceTo(box, at, next);
        if (along < (before + after) / 2) break;
        before = after;
        hit = next;
    }
    // Back to the node's data: past collapsed white space, except at the end
    const std::string data = node->nodeValue();
    const std::vector<size_t> offsets = runOffsets(data, box.text);
    size_t byte = 0;
    while (byte < data.size() && offsets[byte] < hit) byte++;
    while (hit < box.text.size() && byte < data.size() && isWhiteSpace(data[byte]) && offsets[byte + 1] == hit) byte++;
    return {node, byte};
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
