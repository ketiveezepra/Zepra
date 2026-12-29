// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * layout_flow.h - Flow layout: blocks, floats and lines of inline content
 * (CSS 2.1 §9.4, §9.5, §10.8, CSS Text 3 §5)
 */

#pragma once

#include "layout_engine.h"

#include <vector>

namespace ZepraBrowser {

/// Margins that collapse into one: the largest positive one plus the most
/// negative one (CSS 2.1 §8.3.1)
struct CollapsedMargin {
    float positive = 0, negative = 0;
    void add(float margin) {
        if (margin > positive) positive = margin;
        if (margin < negative) negative = margin;
    }
    void add(const CollapsedMargin& other) {
        add(other.positive);
        add(other.negative);
    }
    float total() const { return positive + negative; }
};

/// The floats of one block formatting context, as margin boxes in the
/// coordinates of the context's root box
class FloatContext {
public:
    /// The space between the floats beside [y, y + height) within [left, right)
    void band(float y, float height, float& left, float& right) const;
    /// Places a float `side` (1 left, 2 right) no higher than minY or any
    /// earlier float, where it fits within [left, right) (CSS 2.1 §9.5.1)
    void place(int side, float width, float height, float minY, float left, float right, float& x, float& y);
    /// The bottom of the floats `clear` names (bit 1 left, bit 2 right)
    float clearBottom(int clear) const;
    /// The nearest float bottom below y, or y when there is none
    float nextBottom(float y) const;
    float bottom() const { return clearBottom(3); }

    /// -webkit-line-clamp of the context's root: its lines are counted as
    /// they are laid out, those of the blocks in it too
    struct LineClamp {
        int limit = 0;             ///< lines to keep; 0: no clamping
        int count = 0;
        float bottom = 0;          ///< where the last kept line ends, in the context
        LayoutBox* run = nullptr;  ///< the last text run on that line, null without text
        size_t line = 0;           ///< which of the run's lines it is
        float room = 0;            ///< the space after it
        bool cut() const { return limit > 0 && count > limit; }
    } clamp;
    bool empty() const { return floats_.empty(); }

private:
    struct Area { float left, top, right, bottom; int side; };
    std::vector<Area> floats_;
    float lastTop_ = -1e9f;
};

/// What a box's flow needs from the box around it
struct FlowOrigin {
    FloatContext* floats = nullptr;  ///< null: the box starts a formatting context
    float x = 0, y = 0;              ///< the box's border box in the context's coordinates
};

struct FlowResult {
    float bottom = 0;          ///< where the content ends, from the box's border-box top
    CollapsedMargin after;     ///< the margin that escapes through the box's bottom edge
    bool empty = true;         ///< nothing of any height: its margins collapse through it
};

/// Whether a block's content is in its own formatting context
bool startsFormattingContext(const LayoutBox& box);

/// The margin above a block: its own and those of first children that
/// collapse through its top edge. `definite`: its percentage heights are of
/// a definite height
CollapsedMargin collapsedTopMargin(const LayoutBox& box, bool definite);
/// Whether a first child's top margin goes through the box's top edge, and a
/// last child's bottom margin through its bottom edge
bool collapsesThroughTop(const LayoutBox& box);
bool collapsesThroughBottom(const LayoutBox& box);

/// Lays out a block container's children in its content box, which starts at
/// (contentX, contentY) from its border box and is contentWidth wide
FlowResult layoutFlow(LayoutBox& box, float contentWidth, float contentX, float contentY, const FlowOrigin& origin,
                      bool marginsEscapeTop, bool marginsEscapeBottom);

/// layoutBlock for a block in a flow whose formatting context is the
/// parent's: (x, y) is where its margin box's left edge and border box's top
/// edge are in it. Returns its flow's result.
FlowResult layoutFlowChild(LayoutBox& box, float containingWidth, FloatContext& floats, float x, float y);

/// Lays out a block among the lines of inline content, its margin box's top
/// left corner at (x, y) in the context; returns the margin under it
float layoutFlowBlock(LayoutBox& box, float containingWidth, FloatContext& floats, float x, float y);

/// A line of a run of text: its length from `start` that fits in `width`
/// when it may break anywhere (at least one character)
size_t fittingPrefix(const LayoutBox& run, size_t start, size_t length, float width);

}  // namespace ZepraBrowser
