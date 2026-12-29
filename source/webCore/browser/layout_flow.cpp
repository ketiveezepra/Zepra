// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * layout_flow.cpp - Block formatting contexts: block children, margin
 * collapsing and floats (see layout_flow.h; lines are in layout_inline.cpp)
 */

#include "layout_flow.h"
#include "layout_inline.h"

#include <algorithm>
#include <cfloat>
#include <cmath>

namespace ZepraBrowser {

namespace {

constexpr float kFitSlop = 0.02f;

bool outOfFlow(const LayoutBox& box) { return box.positionType == 2 || box.positionType == 3; }

bool isLength(const LayoutLength& l) { return l.isSet() && !l.isAuto(); }

// Whether percentage heights in a box have a definite height to be of, given
// whether its own have (as layoutBlock decides it)
bool definiteInside(const LayoutBox& box, bool definite) {
    if (isLength(box.cssHeight)) return definite || !box.cssHeight.isPercent();
    return box.anonymous && definite;
}

// Height that keeps a box's own margins apart: none at all. A percentage
// min-height counts when it is of a definite height (CSS 2.1 §10.7)
bool hasNoHeight(const LayoutBox& box, bool definite) {
    if (box.borderTop > 0 || box.borderBottom > 0 || box.paddingTop > 0 || box.paddingBottom > 0) return false;
    if (isLength(box.cssHeight) && !box.cssHeight.isPercent() && box.cssHeight.value != 0) return false;
    if (isLength(box.cssMinHeight) && box.cssMinHeight.value != 0 && (definite || !box.cssMinHeight.isPercent())) return false;
    return box.aspectRatio <= 0;
}

// Whether a block has nothing of any height, so its top and bottom margins
// meet (CSS 2.1 §8.3.1). `definite`: its percentage heights are of a
// definite height
bool marginsMeet(const LayoutBox& box, bool definite) {
    if (box.type != LayoutType::Block || startsFormattingContext(box) || !hasNoHeight(box, definite) || box.isInput ||
        !box.text.empty() || box.marker)
        return false;
    for (const LayoutBox& child : box.children) {
        if (child.type == LayoutType::None || outOfFlow(child) || child.floatType) continue;
        if (!isBlockLevel(child.type) || child.inlineLevel || child.clearType) return false;
        if (!marginsMeet(child, definiteInside(box, definite))) return false;
    }
    return true;
}

}  // namespace

// =============================================================================
// FLOATS
// =============================================================================

void FloatContext::band(float y, float height, float& left, float& right) const {
    const float bottom = y + std::max(height, 0.01f);
    for (const Area& f : floats_) {
        if (f.bottom <= y + 0.001f || f.top >= bottom) continue;
        if (f.side == 1) left = std::max(left, f.right);
        else right = std::min(right, f.left);
    }
}

float FloatContext::nextBottom(float y) const {
    float next = FLT_MAX;
    for (const Area& f : floats_)
        if (f.bottom > y + 0.001f) next = std::min(next, f.bottom);
    return next == FLT_MAX ? y : next;
}

float FloatContext::clearBottom(int clear) const {
    float bottom = -FLT_MAX;
    for (const Area& f : floats_)
        if (clear & f.side) bottom = std::max(bottom, f.bottom);
    return bottom;
}

void FloatContext::place(int side, float width, float height, float minY, float left, float right, float& x, float& y) {
    y = std::max(minY, lastTop_);
    for (;;) {
        float l = left, r = right;
        band(y, 0, l, r);
        // Nothing beside it: it goes here however wide it is
        if (width <= r - l + kFitSlop || (l <= left && r >= right)) {
            x = side == 1 ? l : r - width;
            break;
        }
        float next = nextBottom(y);
        if (next <= y) { x = side == 1 ? l : r - width; break; }
        y = next;
    }
    lastTop_ = y;
    if (width > 0 && height > 0) floats_.push_back({x, y, x + width, y + height, side});
}

// =============================================================================
// BLOCKS
// =============================================================================

bool startsFormattingContext(const LayoutBox& box) {
    return box.type != LayoutType::Block || box.inlineLevel || box.flowRoot || box.floatType != 0 || outOfFlow(box) ||
           clipsContent(box) || box.isImage || box.alignContent;
}

bool collapsesThroughTop(const LayoutBox& box) {
    return !startsFormattingContext(box) && box.borderTop <= 0 && box.paddingTop <= 0;
}

bool collapsesThroughBottom(const LayoutBox& box) {
    return !startsFormattingContext(box) && box.borderBottom <= 0 && box.paddingBottom <= 0 &&
           !isLength(box.cssHeight) && !(isLength(box.cssMinHeight) && box.cssMinHeight.value != 0) &&
           box.aspectRatio <= 0;
}

CollapsedMargin collapsedTopMargin(const LayoutBox& box, bool definite) {
    CollapsedMargin m;
    const LayoutBox* at = &box;
    m.add(at->marginTopAuto ? 0 : at->marginTop);
    while (at && collapsesThroughTop(*at)) {
        const LayoutBox* next = nullptr;
        definite = definiteInside(*at, definite);
        for (const LayoutBox& child : at->children) {
            if (child.type == LayoutType::None || outOfFlow(child) || child.floatType) continue;
            if (!isBlockLevel(child.type) || child.inlineLevel || child.clearType) break;
            if (marginsMeet(child, definite)) {
                // An empty block: its margins and its children's all meet
                m.add(collapsedTopMargin(child, definite));
                m.add(child.marginBottomAuto ? 0 : child.marginBottom);
                continue;
            }
            next = &child;
            break;
        }
        if (next) m.add(next->marginTopAuto ? 0 : next->marginTop);
        at = next;
    }
    return m;
}

FlowResult layoutFlow(LayoutBox& box, float contentWidth, float contentX, float contentY, const FlowOrigin& origin,
                      bool marginsEscapeTop, bool marginsEscapeBottom) {
    FlowResult result;
    FloatContext own;
    if (!origin.floats) own.clamp.limit = box.lineClamp;
    FloatContext& floats = origin.floats ? *origin.floats : own;
    const float originX = origin.floats ? origin.x : 0, originY = origin.floats ? origin.y : 0;
    const float left = originX + contentX, right = left + contentWidth;  // in the context's coordinates

    float y = contentY;
    CollapsedMargin pending;             // margin above whatever comes next
    bool atTop = marginsEscapeTop;       // still where a margin goes through the top edge

    auto cursor = [&] { return atTop ? y : y + pending.total(); };

    auto layoutFloat = [&](LayoutBox& child, float minY) {
        layoutAtomicInline(child, contentWidth);
        if (child.clearType) minY = std::max(minY, floats.clearBottom(child.clearType) - originY);
        float fx, fy;
        floats.place(child.floatType, child.width + child.marginLeft + child.marginRight,
                     child.height + child.marginTop + child.marginBottom, originY + minY, left, right, fx, fy);
        child.x = fx - originX + child.marginLeft;
        child.y = fy - originY + child.marginTop;
    };

    for (auto it = box.children.begin(); it != box.children.end();) {
        LayoutBox& child = *it;
        if (child.type == LayoutType::None) { ++it; continue; }

        // A run of inline content, with the floats and out-of-flow boxes in it
        if (!isBlockLevel(child.type) || child.inlineLevel || child.floatType || outOfFlow(child)) {
            auto end = it;
            bool content = false;
            for (; end != box.children.end(); ++end) {
                if (end->type == LayoutType::None || end->floatType || outOfFlow(*end)) continue;
                if (isBlockLevel(end->type) && !end->inlineLevel) break;
                content = true;
            }
            if (content) {
                InlineFlow lines(box, contentWidth, contentX, floats, originX, originY, layoutFloat);
                const float top = cursor();
                float bottom = lines.layout(it, end, top);
                if (lines.hasLines()) {
                    y = bottom;
                    pending = CollapsedMargin();
                    atTop = false;
                    result.empty = false;
                }
            } else {
                for (; it != end; ++it) {
                    if (it->type == LayoutType::None) continue;
                    if (it->floatType && !outOfFlow(*it)) {
                        layoutFloat(*it, cursor());
                    } else if (outOfFlow(*it)) {
                        it->staticX = contentX;
                        it->staticY = cursor();
                    }
                }
            }
            it = end;
            continue;
        }

        // A block
        const CollapsedMargin above = collapsedTopMargin(child, percentHeightsAreDefinite());
        pending.add(above);
        if (child.clearType && !floats.empty()) {
            float below = floats.clearBottom(child.clearType) - originY;
            if (below > cursor()) {
                // Clearance: the border box starts below the floats
                y = below;
                pending = CollapsedMargin();
                atTop = false;
            }
        }
        float childY = cursor();
        const bool ownContext = startsFormattingContext(child);
        float width = contentWidth, shift = 0;
        FlowResult inner;
        if (ownContext) {
            // It may not overlap the floats beside it (§9.5): narrower, or
            // below them when it does not fit
            if (!floats.empty()) {
                float needed = 0;
                const bool autoWidth = !isLength(child.cssWidth) && !child.cssWidth.isKeyword();
                for (;;) {
                    float l = left, r = right;
                    floats.band(originY + childY, 1, l, r);
                    if (l <= left && r >= right) { width = contentWidth; shift = 0; break; }
                    width = r - l;
                    shift = l - left;
                    float used;
                    if (autoWidth) {
                        float cmax;
                        intrinsicWidths(child, needed, cmax);
                        needed += child.marginLeft + child.marginRight;
                        if (isLength(child.cssMinWidth) && usedWidth(child, child.cssMinWidth, contentWidth, used))
                            needed = std::max(needed, used);
                    } else if (usedWidth(child, child.cssWidth, contentWidth, used)) {
                        needed = used + child.marginLeft + child.marginRight;
                    }
                    if (needed <= width + kFitSlop) break;
                    float next = floats.nextBottom(originY + childY) - originY;
                    if (next <= childY) break;
                    childY = next;
                }
            }
            if (child.isImage || isLength(child.cssWidth)) {
                // Percentages stay of the containing block
                layoutBlock(child, contentWidth, 0);
            } else {
                layoutBlock(child, width, 0);
            }
            inner.empty = false;
        } else {
            inner = layoutFlowChild(child, contentWidth, floats, left, originY + childY);
        }
        float x = child.marginLeft;
        if (box.rtl && !child.marginLeftAuto && !child.marginRightAuto) x = width - child.width - child.marginRight;
        // <center> and align attributes also align narrower block children
        // whose own margins don't position them
        if (box.alignChildren >= 2 && !child.marginLeftAuto && !child.marginRightAuto) {
            float free = width - child.totalWidth();
            if (free > 0) x += box.alignChildren == 2 ? free / 2 : free;
        }
        child.x = contentX + shift + x;
        child.y = childY;
        float first = child.firstBaseline, last = child.lastBaseline;
        if (first < 0 && child.type != LayoutType::Block && boxBaseline(child, first)) last = first;
        if (first >= 0) {
            if (box.firstBaseline < 0) box.firstBaseline = childY + first;
            box.lastBaseline = childY + last;
        }

        const float marginBelow = child.marginBottomAuto ? 0 : child.marginBottom;
        if (!ownContext && inner.empty && child.height <= 0 && marginsMeet(child, percentHeightsAreDefinite())) {
            // Nothing in it: the margins above and below it are one
            pending.add(inner.after);
            pending.add(marginBelow);
            ++it;
            continue;
        }
        y = childY + child.height;
        pending = CollapsedMargin();
        pending.add(marginBelow);
        pending.add(inner.after);
        atTop = false;
        result.empty = false;
        ++it;
    }

    if (marginsEscapeBottom) {
        result.after = pending;
        result.bottom = y;
    } else {
        result.bottom = atTop ? y : y + pending.total();
    }
    // A list item without a line of its own is as tall as its marker
    if (box.marker && box.firstBaseline < 0) {
        result.bottom = std::max(result.bottom, contentY + box.marker->lineBoxHeight());
        result.empty = false;
    }
    if (own.clamp.cut()) {
        // It ends after the last line it shows; the others are laid out
        // under it (CSS Overflow 4 §5.2)
        result.bottom = own.clamp.bottom;
        if (own.clamp.run) ellipsizeLine(*own.clamp.run, own.clamp.line, own.clamp.room);
        return result;
    }
    // A formatting context's root contains its floats (§10.6.7)
    if (!origin.floats && !floats.empty()) result.bottom = std::max(result.bottom, floats.bottom());
    return result;
}

}  // namespace ZepraBrowser
