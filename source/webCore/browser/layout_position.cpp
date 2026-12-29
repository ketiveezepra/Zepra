// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * layout_position.cpp - Absolutely positioned and fixed boxes
 * (CSS Positioned Layout 3, CSS 2.1 §10.3.7, §10.6.4)
 *
 * They do not affect the flow, so they are laid out in one pass over the
 * finished tree, top down: every containing block has its final size by then.
 */

#include "layout_engine.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace ZepraBrowser {

namespace {

struct ContainingBlock {
    float x = 0, y = 0;  // its padding box, in the root's coordinates
    float width = 0, height = 0;
};

bool given(const LayoutLength& l) { return l.isSet() && !l.isAuto(); }

// Places one axis: the box's offset from the containing block's start, and
// the auto margins (start, end) it resolves
float placeAxis(bool hasStart, float start, bool hasEnd, float end, float size, float available, bool autoStart,
                bool autoEnd, float& marginStart, float& marginEnd, float staticAt) {
    if (hasStart && hasEnd) {
        float free = available - start - end - size - (autoStart ? 0 : marginStart) - (autoEnd ? 0 : marginEnd);
        if (autoStart && autoEnd) {
            marginStart = std::max(0.0f, free) / 2;
            marginEnd = free - marginStart;
        } else if (autoStart) {
            marginStart = free;
        } else if (autoEnd) {
            marginEnd = free;
        }
        return start + marginStart;
    }
    if (autoStart) marginStart = 0;
    if (autoEnd) marginEnd = 0;
    if (hasStart) return start + marginStart;
    if (hasEnd) return available - end - marginEnd - size;
    return staticAt + marginStart;
}

// The static position of a flex container's absolutely positioned child is
// where it would be as the only item (CSS Flexbox §4.1)
void flexStaticPosition(const LayoutBox& parent, const LayoutBox& box, float& x, float& y) {
    const bool column = parent.flexDirection == 1 || parent.flexDirection == 3;
    float freeX = parent.contentWidth() - box.width - box.marginLeft - box.marginRight;
    float freeY = parent.contentHeight() - box.height - box.marginTop - box.marginBottom;
    auto share = [](int kind, float free) { return kind == 1 ? free : kind == 2 || kind == 4 || kind == 5 ? free / 2 : 0.0f; };
    int align = box.alignSelf >= 0 ? box.alignSelf : parent.alignItems;
    float alignShare = align == 2 ? 1.0f : align == 3 ? 0.5f : 0.0f;
    bool reversed = parent.flexDirection >= 2;
    float mainFree = column ? freeY : freeX, crossFree = column ? freeX : freeY;
    float mainAt = share(parent.justifyContent, mainFree);
    if (reversed) mainAt = mainFree - mainAt;
    float crossAt = crossFree * alignShare;
    x = parent.borderLeft + parent.paddingLeft + (column ? crossAt : mainAt);
    y = parent.borderTop + parent.paddingTop + (column ? mainAt : crossAt);
}

// That of a grid container's child is where it would be as the only item in
// the content box (CSS Grid 1 §9.2), or in the grid area it was given
void gridStaticPosition(const LayoutBox& parent, const LayoutBox& box, float& x, float& y) {
    auto edge = [&](float area, float content) { return box.gridAreaSet && !std::isnan(area) ? area : content; };
    const float contentX = parent.borderLeft + parent.paddingLeft, contentY = parent.borderTop + parent.paddingTop;
    x = edge(box.gridAreaLeft, contentX);
    y = edge(box.gridAreaTop, contentY);
    const float freeX = edge(box.gridAreaRight, contentX + parent.contentWidth()) - x - box.width - box.marginLeft - box.marginRight;
    const float freeY = edge(box.gridAreaBottom, contentY + parent.contentHeight()) - y - box.height - box.marginTop - box.marginBottom;
    // 2 is end, 3 center; stretch and the others are start
    auto share = [](int kind) { return kind == 2 ? 1.0f : kind == 3 ? 0.5f : 0.0f; };
    const float inlineShare = share(box.justifySelf >= 0 ? box.justifySelf : parent.justifyItems);
    x += freeX * (parent.rtl ? 1 - inlineShare : inlineShare);
    y += freeY * share(box.alignSelf >= 0 ? box.alignSelf : parent.alignItems);
}

void layoutOutOfFlow(LayoutBox& box, const LayoutBox& parent, float parentX, float parentY, const ContainingBlock& cb) {
    const float vpW = layoutViewportWidth(), vpH = layoutViewportHeight();
    auto inset = [&](const LayoutLength& l, float against, float& out) {
        if (!given(l)) return false;
        out = l.resolve(against, box.fontSize, vpW, vpH);
        return true;
    };
    float left = 0, right = 0, top = 0, bottom = 0;
    const bool hasLeft = inset(box.cssLeft, cb.width, left), hasRight = inset(box.cssRight, cb.width, right);
    const bool hasTop = inset(box.cssTop, cb.height, top), hasBottom = inset(box.cssBottom, cb.height, bottom);

    resolveBoxModelLengths(box, cb.width);  // percentages are of the containing block
    if (box.marginLeftAuto) box.marginLeft = 0;
    if (box.marginRightAuto) box.marginRight = 0;
    if (box.marginTopAuto) box.marginTop = 0;
    if (box.marginBottomAuto) box.marginBottom = 0;
    const float edgesH = box.paddingLeft + box.paddingRight + box.borderLeft + box.borderRight;
    const float edgesV = box.paddingTop + box.paddingBottom + box.borderTop + box.borderBottom;
    const float marginsH = box.marginLeft + box.marginRight, marginsV = box.marginTop + box.marginBottom;
    const float staticX = parentX + box.staticX - cb.x, staticY = parentY + box.staticY - cb.y;

    float width = 0, height = -1;
    const bool control = box.isInput || box.isSelect;
    if (box.isImage) {
        // (one with only a ratio fills what the insets leave)
        imageSize(box, box.naturalRatioOnly && !given(box.cssWidth) ? cb.width - left - right : cb.width, width, height);
        if (given(box.cssHeight) && box.cssHeight.isPercent()) {
            // A percentage height is of the containing block here (§10.5)
            float h = std::max(0.0f, box.cssHeight.resolve(cb.height, box.fontSize, vpW, vpH));
            height = box.boxSizing == 1 ? std::max(h, edgesV) : h + edgesV;
            if (!given(box.cssWidth) && !box.noNaturalRatio && box.naturalWidth > 0 && box.naturalHeight > 0)
                width = (height - edgesV) * box.naturalWidth / box.naturalHeight + edgesH;
        }
        box.width = width;
        box.height = height;
    } else {
        bool setHeight = usedHeight(box, box.cssHeight, cb.height, height);
        if (!setHeight) {
            height = -1;
            // An auto height between two insets fills the space between them
            // (a table is as high as its content: CSS Positioned Layout 3 §4.4)
            if (box.type != LayoutType::Table && hasTop && hasBottom && !control && !(box.aspectRatio > 0 && given(box.cssWidth)) &&
                !box.cssHeight.isKeyword())
                height = std::max(edgesV, cb.height - top - bottom - marginsV);
        }
        if (control && !setHeight && box.height > 0) height = box.height;
        if (!usedWidth(box, box.cssWidth, cb.width, width)) {
            if (hasLeft && hasRight && !control) {
                width = cb.width - left - right - marginsH;
            } else if (box.aspectRatio > 0 && height >= 0) {
                width = box.boxSizing == 1 ? height * box.aspectRatio : (height - edgesV) * box.aspectRatio + edgesH;
            } else {
                // Shrink to fit the space the insets (or the static position) leave
                float cmin, cmax;
                contentWidths(box, cmin, cmax);
                float available = cb.width - marginsH - (hasLeft ? left : hasRight ? 0 : staticX) - (hasRight ? right : 0);
                width = std::min(cmax, std::max(cmin, available));
            }
        }
        float limit;
        if (usedWidth(box, box.cssMaxWidth, cb.width, limit)) width = std::min(width, limit);
        if (usedWidth(box, box.cssMinWidth, cb.width, limit)) width = std::max(width, limit);
        width = std::max(width, edgesH);
        float maxHeight = -1, minHeight = -1;
        if (!usedHeight(box, box.cssMaxHeight, cb.height, maxHeight)) maxHeight = -1;
        if (!usedHeight(box, box.cssMinHeight, cb.height, minHeight)) minHeight = -1;
        auto clampHeight = [&](float h) {
            if (maxHeight >= 0) h = std::min(h, maxHeight);
            return std::max(h, minHeight);
        };
        if (height >= 0) height = clampHeight(height);
        // Its limits in percent are of the containing block's height, which
        // the layout of its content does not know: they are applied below
        const LayoutLength cssMinHeight = box.cssMinHeight, cssMaxHeight = box.cssMaxHeight;
        if (cssMinHeight.isPercent()) box.cssMinHeight = LayoutLength::none();
        if (cssMaxHeight.isPercent()) box.cssMaxHeight = LayoutLength::none();
        layoutBoxAtSize(box, width, height);
        // (its height is its grid's, the captions come on top)
        if (height >= 0 && box.type == LayoutType::Table)
            setUsedHeight(box, height + box.captionTop + box.captionBottom);
        box.cssMinHeight = cssMinHeight;
        box.cssMaxHeight = cssMaxHeight;
        if (height < 0) {
            // (of a table, the limits are the grid's too)
            const float captions = box.captionTop + box.captionBottom;
            float h = clampHeight(box.height - captions) + captions;
            if (std::fabs(h - box.height) > 0.01f) layoutBoxAtSize(box, width, h);
            setUsedHeight(box, h);
        }
    }

    float atX = staticX, atY = staticY;
    if ((parent.specType == LayoutType::Flex || parent.specType == LayoutType::Grid) &&
        (!hasLeft && !hasRight || !hasTop && !hasBottom)) {
        float fx, fy;
        if (parent.specType == LayoutType::Flex) flexStaticPosition(parent, box, fx, fy);
        else gridStaticPosition(parent, box, fx, fy);
        atX = parentX + fx - cb.x;
        atY = parentY + fy - cb.y;
    }
    float x = placeAxis(hasLeft, left, hasRight, right, box.width, cb.width, box.marginLeftAuto, box.marginRightAuto,
                        box.marginLeft, box.marginRight, atX);
    float y = placeAxis(hasTop, top, hasBottom, bottom, box.height, cb.height, box.marginTopAuto, box.marginBottomAuto,
                        box.marginTop, box.marginBottom, atY);
    if (box.positionType == 3) {
        // Viewport coordinates: paintBox draws it there
        box.x = x;
        box.y = y;
    } else {
        box.x = cb.x + x - parentX;
        box.y = cb.y + y - parentY;
    }
}

}  // namespace

bool isAbsoluteContainer(const LayoutBox& box) {
    return box.positionType != 0 || !box.transform.empty() || box.absoluteContainer || box.backdropBlur > 0 || !box.backdropFilter.empty();
}

void layoutPositioned(LayoutBox& root, float viewportX, float viewportY, float viewportW, float viewportH) {
    struct Entry {
        LayoutBox* box;
        float x, y;  // border-box origin in the root's parent's coordinates
        size_t absolute, fixed;  // indices into blocks
    };
    std::vector<ContainingBlock> blocks;
    blocks.push_back({viewportX, viewportY, viewportW, viewportH});                  // the initial containing block
    blocks.push_back({0, 0, std::max(0.0f, layoutFixedWidth()), viewportH});        // the viewport
    std::vector<Entry> stack{{&root, root.x, root.y, 0, 1}};
    while (!stack.empty()) {
        Entry e = stack.back();
        stack.pop_back();
        LayoutBox& box = *e.box;
        if (box.type == LayoutType::None) continue;
        if (isAbsoluteContainer(box)) {
            float w = std::max(0.0f, box.width - box.borderLeft - box.borderRight);
            float h = std::max(0.0f, box.height - box.borderTop - box.borderBottom);
            blocks.push_back({e.x + box.borderLeft, e.y + box.borderTop, w, h});
            e.absolute = blocks.size() - 1;
            // Transformed boxes also hold their fixed descendants
            if (!box.transform.empty() || box.backdropBlur > 0 || !box.backdropFilter.empty() || box.absoluteContainer) e.fixed = e.absolute;
        }
        for (LayoutBox& child : box.children) {
            if (child.type == LayoutType::None) continue;
            if (child.positionType == 2) {
                // In a grid container that holds it, its grid area is the containing block
                ContainingBlock block = blocks[e.absolute];
                if (box.type == LayoutType::Grid && isAbsoluteContainer(box))
                    gridAbsoluteArea(child, e.x, e.y, block.x, block.y, block.width, block.height);
                layoutOutOfFlow(child, box, e.x, e.y, block);
            } else if (child.positionType == 3) {
                // Held by a transformed ancestor: it scrolls and paints there
                if (e.fixed != 1) child.positionType = 2;
                layoutOutOfFlow(child, box, e.x, e.y, blocks[e.fixed]);
            }
            float cx = e.x + child.x, cy = e.y + child.y;
            if (child.positionType == 3) { cx = child.x; cy = child.y; }
            stack.push_back({&child, cx, cy, e.absolute, e.fixed});
        }
    }
}

}  // namespace ZepraBrowser
