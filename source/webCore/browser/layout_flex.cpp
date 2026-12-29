// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * layout_flex.cpp - Flex containers (CSS Flexbox 1 §9)
 *
 * Sizes in this file are border-box sizes; "outer" ones include margins.
 * Items are measured through intrinsicWidths() and boxContentHeight(), which
 * cache, and laid out once their final size is known, so nested containers
 * do not multiply the work at every level.
 */

#include "layout_engine.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <deque>
#include <vector>

namespace ZepraBrowser {

namespace {

constexpr float kFitSlop = 0.02f;  // summed float widths never wrap or overflow by rounding

struct FlexItem {
    LayoutBox* box = nullptr;
    float marginStart = 0, marginEnd = 0;            // main axis, auto ones 0
    float marginCrossStart = 0, marginCrossEnd = 0;  // cross axis, auto ones 0
    bool autoStart = false, autoEnd = false;
    bool autoCrossStart = false, autoCrossEnd = false;
    float base = 0, hypothetical = 0, minMain = 0, maxMain = FLT_MAX;
    float main = 0, cross = 0;
    float baseline = 0;  // from the item's top margin edge
    int align = 0;
    bool frozen = false;
    bool stretched = false;

    float outerMain(float size) const { return size + marginStart + marginEnd; }
    float outerCross() const { return cross + marginCrossStart + marginCrossEnd; }
};

struct FlexLine {
    std::vector<FlexItem> items;
    float cross = 0;
    float baseline = 0;
};

float edgesH(const LayoutBox& b) { return b.paddingLeft + b.paddingRight + b.borderLeft + b.borderRight; }
float edgesV(const LayoutBox& b) { return b.paddingTop + b.paddingBottom + b.borderTop + b.borderBottom; }
bool definite(const LayoutLength& l) { return l.isSet() && !l.isAuto(); }

// Resolves the flexible lengths of one line (§9.7)
void resolveFlexibleLengths(std::vector<FlexItem>& items, float available, float gaps) {
    float hypotheticalSum = gaps;
    for (const FlexItem& it : items) hypotheticalSum += it.outerMain(it.hypothetical);
    const bool growing = hypotheticalSum < available;
    for (FlexItem& it : items) {
        float factor = growing ? it.box->flexGrow : it.box->flexShrink;
        it.frozen = factor <= 0 || (growing ? it.base > it.hypothetical : it.base < it.hypothetical);
        it.main = it.frozen ? it.hypothetical : it.base;
    }
    auto freeSpace = [&] {
        float used = gaps;
        for (const FlexItem& it : items) used += it.outerMain(it.frozen ? it.main : it.base);
        return available - used;
    };
    const float initialFree = freeSpace();
    for (size_t pass = 0; pass <= items.size(); ++pass) {
        float factors = 0, scaledShrink = 0;
        bool open = false;
        for (const FlexItem& it : items) {
            if (it.frozen) continue;
            open = true;
            factors += growing ? it.box->flexGrow : it.box->flexShrink;
            scaledShrink += it.box->flexShrink * it.base;
        }
        if (!open) return;
        float remaining = freeSpace();
        // Factors that sum to less than 1 take only that share of the space
        if (factors < 1 && std::fabs(initialFree * factors) < std::fabs(remaining)) remaining = initialFree * factors;
        float violation = 0;
        std::vector<float> unclamped(items.size(), 0);
        for (size_t i = 0; i < items.size(); ++i) {
            FlexItem& it = items[i];
            if (it.frozen) continue;
            float target = it.base;
            if (growing) {
                if (remaining > 0) target += remaining * (it.box->flexGrow / factors);
            } else if (remaining < 0 && scaledShrink > 0) {
                target += remaining * (it.box->flexShrink * it.base / scaledShrink);
            }
            unclamped[i] = target;
            it.main = std::max(it.minMain, std::min(target, it.maxMain));
            violation += it.main - target;
        }
        for (size_t i = 0; i < items.size(); ++i) {
            FlexItem& it = items[i];
            if (it.frozen) continue;
            float own = it.main - unclamped[i];
            if (std::fabs(violation) < 0.001f || (violation > 0 && own > 0) || (violation < 0 && own < 0)) it.frozen = true;
        }
    }
}

// Where the free space of an axis goes: the offset before the first of
// `count` things and the extra space between them. `kind`: 0 start, 1 end,
// 2 center, 3 space-between, 4 space-around, 5 space-evenly
void distribute(int kind, float free, size_t count, float& offset, float& between) {
    offset = between = 0;
    // Overflowing content falls back to safe or plain alignment (§8.2)
    if (free < 0 && kind >= 3) kind = 0;
    float n = static_cast<float>(count);
    switch (kind) {
        case 1: offset = free; break;
        case 2: offset = free / 2; break;
        case 3: if (count > 1) between = free / (n - 1); break;
        case 4: between = free / n; offset = between / 2; break;
        case 5: between = free / (n + 1); offset = between; break;
        default: break;
    }
}

}  // namespace

bool boxBaseline(const LayoutBox& box, float& baseline) {
    if (box.type == LayoutType::None) return false;
    if (!box.text.empty() && !box.isInput) {
        float top = box.textLines.empty() ? 0 : box.textLines.front().y;
        float inner = box.type == LayoutType::Inline ? 0 : box.borderTop + box.paddingTop;
        baseline = inner + top + box.fontSize + box.halfLeadingShift();
        return true;
    }
    if (box.isImage) return false;
    if (box.firstBaseline >= 0) {
        baseline = box.firstBaseline;
        return true;
    }
    for (const LayoutBox& child : box.children) {
        if (child.type == LayoutType::None || child.positionType == 2 || child.positionType == 3 || child.floatType) continue;
        if (child.type == LayoutType::TableCaption) continue;  // a table's is its first row's (CSS Tables 3 §3.7)
        if (boxBaseline(child, baseline)) {
            baseline += child.y;
            return true;
        }
    }
    return false;
}

void takeItemBaseline(LayoutBox& container, const LayoutBox& item) {
    float baseline;
    if (!boxBaseline(item, baseline)) baseline = item.height;
    container.firstBaseline = container.lastBaseline = item.y + baseline;
}

float layoutFlex(LayoutBox& box, float innerWidth, float contentX, float contentY) {
    const float vpW = layoutViewportWidth(), vpH = layoutViewportHeight();
    const bool column = box.flexDirection == 1 || box.flexDirection == 3;
    // Right-to-left rows start at the right edge
    const bool reverse = (box.flexDirection == 2 || box.flexDirection == 3) != (!column && box.rtl);
    const bool crossReversed = box.wrapReverse != (column && box.rtl);
    const float mainGap = column ? (box.rowGap > 0 ? box.rowGap : box.gap) : (box.columnGap > 0 ? box.columnGap : box.gap);
    const float crossGap = column ? (box.columnGap > 0 ? box.columnGap : box.gap) : (box.rowGap > 0 ? box.rowGap : box.gap);

    // The container's inner height, when definite, and its limits
    const float boxEdgesV = edgesV(box);
    auto innerHeight = [&](const LayoutLength& l, float fallback) {
        if (!definite(l) || l.isPercent()) return fallback;
        float h = l.resolve(0, box.fontSize, vpW, vpH);
        return std::max(0.0f, box.boxSizing == 1 ? h - boxEdgesV : h);
    };
    const float minHeight = innerHeight(box.cssMinHeight, 0), maxHeight = innerHeight(box.cssMaxHeight, FLT_MAX);
    float height = -1;
    if (definite(box.cssHeight)) height = std::max(0.0f, box.height - boxEdgesV);
    else if (box.aspectRatio > 0 && box.height > boxEdgesV) height = box.height - boxEdgesV;
    if (height >= 0) height = std::max(minHeight, std::min(height, maxHeight));

    // Pictures are sized here, not by layoutBlock: their percentage heights
    // are of the container's height, or auto when it has none
    std::deque<PercentHeightsScope> pictureHeights;
    for (LayoutBox& child : box.children)
        if (child.isImage && child.positionType != 2 && child.positionType != 3) pictureHeights.emplace_back(child, height);

    // --- Items and their hypothetical main sizes (§9.2) ---
    std::vector<FlexItem> items;
    for (LayoutBox& child : box.children) {
        if (child.type == LayoutType::None || child.positionType == 2 || child.positionType == 3) continue;
        FlexItem it;
        it.box = &child;
        it.align = child.alignSelf >= 0 ? child.alignSelf : box.alignItems;
        float mt = child.marginTopAuto ? 0 : child.marginTop, mb = child.marginBottomAuto ? 0 : child.marginBottom;
        float ml = child.marginLeftAuto ? 0 : child.marginLeft, mr = child.marginRightAuto ? 0 : child.marginRight;
        it.marginStart = column ? mt : ml;
        it.marginEnd = column ? mb : mr;
        it.marginCrossStart = column ? ml : mt;
        it.marginCrossEnd = column ? mr : mb;
        it.autoStart = column ? child.marginTopAuto : child.marginLeftAuto;
        it.autoEnd = column ? child.marginBottomAuto : child.marginRightAuto;
        it.autoCrossStart = column ? child.marginLeftAuto : child.marginTopAuto;
        it.autoCrossEnd = column ? child.marginRightAuto : child.marginBottomAuto;

        const float eH = edgesH(child), eV = edgesV(child);
        auto borderBox = [&](const LayoutLength& l, float against, bool horizontal) {
            float v = l.resolve(against, child.fontSize, vpW, vpH);
            float e = horizontal ? eH : eV;
            return std::max(e, child.boxSizing == 1 ? v : v + e);
        };
        const bool clips = child.overflowHidden || child.overflowX != 0 || child.overflowY != 0;
        const float availableWidth = innerWidth - ml - mr;

        // Width of the item as a block in the container's width (§9.4 step 7)
        auto widthLimits = [&](float w) {
            float limit;
            if (usedWidth(child, child.cssMaxWidth, innerWidth, limit)) w = std::min(w, limit);
            if (usedWidth(child, child.cssMinWidth, innerWidth, limit)) w = std::max(w, limit);
            if (child.type == LayoutType::Table) w = std::max(w, tableMinWidth(child));
            return w;
        };

        if (!column) {
            float cmin = 0, cmax = 0;
            contentWidths(child, cmin, cmax);
            float specified = -1;
            float ratioH = 0;
            if (child.isImage) {
                imageSize(child, innerWidth, specified, ratioH);
                if (!definite(child.cssWidth)) {
                    cmin = cmax = specified;
                    if (child.naturalRatioOnly && !definite(child.cssHeight)) {
                        // It may shrink to nothing; stretched to a definite
                        // height, its width follows from that (§9.2 step 3B)
                        cmin = 0;
                        if (height >= 0 && child.naturalHeight > 0 && it.align == 0 && !it.autoCrossStart && !it.autoCrossEnd && !box.flexWrap)
                            cmax = std::max(0.0f, height - child.marginTop - child.marginBottom - eV) * child.naturalWidth /
                                       child.naturalHeight + eH;
                    }
                    specified = -1;
                }
            } else if (usedWidth(child, child.cssWidth, innerWidth, specified)) {
                // set or sizing keyword
            } else {
                specified = -1;
                if (child.aspectRatio > 0 && definite(child.cssHeight)) {
                    float h = borderBox(child.cssHeight, height, false);
                    specified = child.boxSizing == 1 ? h * child.aspectRatio : (h - eV) * child.aspectRatio + eH;
                }
            }
            float basis;
            if (definite(child.flexBasis)) it.base = borderBox(child.flexBasis, innerWidth, true);
            else if (child.flexBasis.isKeyword() && usedWidth(child, child.flexBasis, innerWidth, basis)) it.base = basis;
            else it.base = specified >= 0 ? specified : cmax;

            if (float limit; usedWidth(child, child.cssMaxWidth, innerWidth, limit)) it.maxMain = limit;
            if (float limit; usedWidth(child, child.cssMinWidth, innerWidth, limit)) {
                it.minMain = limit;
            } else if (!clips) {
                // min-width: auto (§4.5): the content's minimum, at most the
                // specified size
                it.minMain = specified >= 0 ? std::min(specified, cmin) : cmin;
                if (child.isImage && child.naturalWidth > 0 && definite(child.cssWidth))
                    it.minMain = std::min(specified, child.naturalWidth + eH);
                it.minMain = std::min(it.minMain, it.maxMain);
            }
            it.minMain = std::max(it.minMain, eH);
        } else {
            // The item's width first: its height depends on it
            float w;
            bool stretch = it.align == 0 && !it.autoCrossStart && !it.autoCrossEnd && !box.flexWrap;
            if (child.isImage) {
                float h;
                imageSize(child, innerWidth, w, h);
                it.base = h;
                if (stretch && !definite(child.cssWidth)) it.stretched = true;
            } else if (!usedWidth(child, child.cssWidth, innerWidth, w)) {
                if (stretch) {
                    w = availableWidth;
                } else {
                    float cmin, cmax;
                    contentWidths(child, cmin, cmax);
                    w = std::min(cmax, std::max(cmin, availableWidth));
                }
            }
            w = std::max(eH, child.isImage ? w : widthLimits(w));
            it.cross = w;
            float content = child.isImage ? it.base : boxContentHeight(child, w);
            bool hasHeight = definite(child.cssHeight) && (!child.cssHeight.isPercent() || height >= 0);
            float specified = child.isImage ? it.base : hasHeight ? borderBox(child.cssHeight, std::max(0.0f, height), false) : -1;
            // A table's height is its grid's, the captions come on top
            if (specified >= 0 && child.type == LayoutType::Table)
                specified = std::max(content, specified + child.captionTop + child.captionBottom);
            bool hasBasis = definite(child.flexBasis) && (!child.flexBasis.isPercent() || height >= 0);
            it.base = hasBasis ? borderBox(child.flexBasis, std::max(0.0f, height), false)
                    // (a percentage of an auto height is `content`, §7.2.3)
                    : definite(child.flexBasis) || specified < 0 ? content : specified;

            if (definite(child.cssMaxHeight) && (!child.cssMaxHeight.isPercent() || height >= 0))
                it.maxMain = borderBox(child.cssMaxHeight, std::max(0.0f, height), false);
            if (definite(child.cssMinHeight) && (!child.cssMinHeight.isPercent() || height >= 0))
                it.minMain = borderBox(child.cssMinHeight, std::max(0.0f, height), false);
            else if (!clips && !(child.isImage && child.naturalRatioOnly && !definite(child.cssHeight)))
                it.minMain = std::min(specified >= 0 ? std::min(specified, content) : content, it.maxMain);
            if (child.type == LayoutType::Table) it.minMain = std::max(it.minMain, content);  // never lower than its rows
            it.minMain = std::max(it.minMain, eV);
        }
        it.hypothetical = std::max(it.minMain, std::min(it.base, it.maxMain));
        it.main = it.hypothetical;
        items.push_back(it);
    }
    std::stable_sort(items.begin(), items.end(),
                     [](const FlexItem& a, const FlexItem& b) { return a.box->order < b.box->order; });

    // --- Lines (§9.3) ---
    const float limit = column ? (height >= 0 ? height : maxHeight) : innerWidth;
    std::vector<FlexLine> lines(1);
    float lineMain = 0;
    for (FlexItem& it : items) {
        float outer = it.outerMain(it.hypothetical);
        if (box.flexWrap && !lines.back().items.empty() && lineMain + mainGap + outer > limit + kFitSlop) {
            lines.emplace_back();
            lineMain = 0;
        }
        lineMain += outer + (lines.back().items.empty() ? 0 : mainGap);
        lines.back().items.push_back(it);
    }

    auto gapsOf = [&](const FlexLine& line) {
        return mainGap * static_cast<float>(std::max<int>(0, static_cast<int>(line.items.size()) - 1));
    };

    // The container's inner main size: an auto height is its longest line's
    float mainSize = innerWidth;
    if (column) {
        mainSize = height;
        if (height < 0) {
            mainSize = 0;
            for (const FlexLine& line : lines) {
                float sum = gapsOf(line);
                for (const FlexItem& it : line.items) sum += it.outerMain(it.hypothetical);
                mainSize = std::max(mainSize, sum);
            }
            mainSize = std::max(minHeight, std::min(mainSize, maxHeight));
        }
    }

    // --- Main sizes, then each item's cross size (§9.7, §9.4) ---
    for (FlexLine& line : lines) {
        resolveFlexibleLengths(line.items, mainSize, gapsOf(line));
        float above = 0, below = 0, tallest = 0;
        for (FlexItem& it : line.items) {
            LayoutBox& child = *it.box;
            it.main = std::max(0.0f, it.main);
            if (!column) {
                if (child.isImage) {
                    float w, h;
                    imageSize(child, innerWidth, w, h);
                    // A flexed image keeps its ratio when its height is auto
                    if (!definite(child.cssHeight) && !child.noNaturalRatio && child.naturalWidth > 0 && child.naturalHeight > 0 &&
                        std::fabs(w - it.main) > 0.5f)
                        h = (it.main - edgesH(child)) * child.naturalHeight / child.naturalWidth + edgesV(child);
                    child.width = it.main;
                    child.height = h;
                } else {
                    layoutBoxAtSize(child, it.main, -1);
                }
                it.cross = child.height;
                if (it.align == 4 && !it.autoCrossStart && !it.autoCrossEnd) {
                    float b;
                    if (!boxBaseline(child, b)) b = child.height;
                    it.baseline = it.marginCrossStart + b;
                    above = std::max(above, it.baseline);
                    below = std::max(below, it.outerCross() - it.baseline);
                }
            }
            tallest = std::max(tallest, it.outerCross());
        }
        line.baseline = above;
        line.cross = std::max(tallest, above + below);
    }

    // --- Line cross sizes (§9.4 steps 8 and 9) ---
    const float crossSize = column ? innerWidth : height;  // -1: auto
    float linesCross = crossGap * static_cast<float>(lines.size() - 1);
    if (lines.size() == 1 && !box.flexWrap) {
        FlexLine& line = lines[0];
        if (crossSize >= 0) line.cross = crossSize;
        else line.cross = std::max(minHeight, std::min(line.cross, maxHeight));
    }
    for (const FlexLine& line : lines) linesCross += line.cross;
    const float crossAvailable = crossSize >= 0 ? crossSize : std::max(minHeight, std::min(linesCross, maxHeight));
    float lineOffset = 0, lineBetween = 0;
    if (box.flexWrap) {
        float free = crossAvailable - linesCross;
        if (box.alignContent == 0) {
            if (free > 0) for (FlexLine& line : lines) line.cross += free / static_cast<float>(lines.size());
        } else {
            static const int kinds[] = {0, 0, 1, 2, 3, 4, 5};
            distribute(kinds[std::min(box.alignContent, 6)], free, lines.size(), lineOffset, lineBetween);
        }
    }

    // --- Place the items (§9.5, §9.6) ---
    float crossPos = lineOffset;
    for (FlexLine& line : lines) {
        float used = gapsOf(line);
        int autoMargins = 0;
        for (const FlexItem& it : line.items) {
            used += it.outerMain(it.main);
            autoMargins += it.autoStart + it.autoEnd;
        }
        float free = mainSize - used, offset = 0, between = 0, perAuto = 0;
        if (std::fabs(free) < kFitSlop) free = 0;
        if (autoMargins > 0 && free > 0) perAuto = free / static_cast<float>(autoMargins);
        else if (autoMargins == 0) distribute(box.justifyContent, free, line.items.size(), offset, between);

        float pos = offset;
        for (FlexItem& it : line.items) {
            LayoutBox& child = *it.box;
            float start = it.marginStart + (it.autoStart ? perAuto : 0);
            float end = it.marginEnd + (it.autoEnd ? perAuto : 0);

            // Stretch an auto cross size to the line (§9.4 step 11)
            const LayoutLength& crossLength = column ? child.cssWidth : child.cssHeight;
            bool autoCross = !definite(crossLength) && !crossLength.isKeyword();
            bool stretch = it.align == 0 && autoCross && !it.autoCrossStart && !it.autoCrossEnd &&
                           !(child.aspectRatio > 0 && !column && definite(child.cssWidth));
            if (!column) {
                float h = it.cross;
                if (stretch) {
                    h = line.cross - it.marginCrossStart - it.marginCrossEnd;
                    float v;
                    if (usedHeight(child, child.cssMaxHeight, height, v)) h = std::min(h, v);
                    if (usedHeight(child, child.cssMinHeight, height, v)) h = std::max(h, v);
                    h = std::max(h, edgesV(child));
                }
                // The stretched height is definite for the item's content
                // (§9.8): lay it out again where that shows
                if (stretch && std::fabs(h - it.cross) > 0.5f && !child.isImage && usesDefiniteHeight(child))
                    layoutBoxAtSize(child, it.main, h);
                setUsedHeight(child, h);
                it.cross = child.height;
                child.width = it.main;
            } else {
                if (stretch) {
                    float w = line.cross - it.marginCrossStart - it.marginCrossEnd, v;
                    if (usedWidth(child, child.cssMaxWidth, innerWidth, v)) w = std::min(w, v);
                    if (usedWidth(child, child.cssMinWidth, innerWidth, v)) w = std::max(w, v);
                    if (child.type == LayoutType::Table) w = std::max(w, tableMinWidth(child));
                    it.cross = std::max(w, edgesH(child));
                }
                if (child.isImage) {
                    child.width = it.cross;
                    child.height = it.main;
                } else {
                    bool flexed = std::fabs(it.main - boxContentHeight(child, it.cross)) > 0.5f;
                    // A flexed height is definite inside (§9.8); so is one
                    // that was definite to start with (a percentage of an
                    // auto height is auto)
                    bool tall = flexed || height >= 0 || (definite(child.cssHeight) && !child.cssHeight.isPercent());
                    layoutBoxAtSize(child, it.cross, tall && usesDefiniteHeight(child) ? it.main : -1);
                }
                child.width = it.cross;
                setUsedHeight(child, it.main);
            }

            float crossFree = line.cross - it.outerCross();
            float crossStart = it.marginCrossStart;
            if (it.autoCrossStart || it.autoCrossEnd) {
                float share = std::max(0.0f, crossFree) / static_cast<float>(it.autoCrossStart + it.autoCrossEnd);
                if (it.autoCrossStart) crossStart += share;
                (column ? child.marginLeft : child.marginTop) = crossStart;
                (column ? child.marginRight : child.marginBottom) = it.marginCrossEnd + (it.autoCrossEnd ? share : 0);
            } else if (it.align == 2) {
                crossStart += crossFree;
            } else if (it.align == 3) {
                crossStart += crossFree / 2;
            } else if (it.align == 4 && !column) {
                crossStart += line.baseline - it.baseline;
            }
            if (it.autoStart) (column ? child.marginTop : child.marginLeft) = start;
            if (it.autoEnd) (column ? child.marginBottom : child.marginRight) = end;

            float mainAt = pos + start;
            if (reverse) mainAt = mainSize - pos - start - it.main;
            float crossAt = crossPos + crossStart;
            if (crossReversed) crossAt = crossAvailable - crossPos - line.cross + crossStart;
            child.x = contentX + (column ? crossAt : mainAt);
            child.y = contentY + (column ? mainAt : crossAt);
            pos += start + it.main + end + mainGap + between;
            child.type = LayoutType::FlexItem;
        }
        crossPos += line.cross + crossGap + lineBetween;
    }
    // The container's baseline: the first line's, from an item aligned to it
    // or else its first item (CSS Flexbox 1 §8.5)
    if (!items.empty()) {
        const std::vector<FlexItem>& first = lines.front().items;
        const FlexItem* from = &first.front();
        if (!column) {
            for (const FlexItem& it : first)
                if (it.align == 4) { from = &it; break; }
        }
        takeItemBaseline(box, *from->box);
    }
    return items.empty() ? 0 : column ? mainSize : crossAvailable;
}

void flexIntrinsicWidths(const LayoutBox& box, float& minW, float& maxW) {
    const bool column = box.flexDirection == 1 || box.flexDirection == 3;
    const float gap = box.columnGap > 0 ? box.columnGap : box.gap;
    minW = maxW = 0;
    int count = 0;
    for (const LayoutBox& child : box.children) {
        if (child.type == LayoutType::None || child.positionType == 2 || child.positionType == 3) continue;
        float cmin, cmax;
        intrinsicWidths(child, cmin, cmax);
        float m = (child.marginLeftAuto ? 0 : child.marginLeft) + (child.marginRightAuto ? 0 : child.marginRight);
        if (column) {
            minW = std::max(minW, cmin + m);
            maxW = std::max(maxW, cmax + m);
            continue;
        }
        // A definite basis larger than the content widens the container
        if (definite(child.flexBasis) && !child.flexBasis.isPercent() && child.flexShrink <= 0) {
            float b = child.flexBasis.resolve(0, child.fontSize, layoutViewportWidth(), layoutViewportHeight());
            if (child.boxSizing != 1) b += edgesH(child);
            cmax = std::max(cmin, b);
            cmin = cmax;
        }
        float g = count > 0 ? gap : 0;
        maxW += cmax + m + g;
        minW = box.flexWrap ? std::max(minW, cmin + m) : minW + cmin + m + g;
        count++;
    }
}

}  // namespace ZepraBrowser
