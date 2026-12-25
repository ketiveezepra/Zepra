// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * layout_inline.h - Lines of inline content (CSS 2.1 §9.4.2, §10.8; CSS Text 3 §5)
 */

#pragma once

#include "bidi.h"
#include "layout_flow.h"

#include <functional>
#include <list>
#include <vector>

namespace ZepraBrowser {

/**
 * @brief Breaks a run of a block's inline children into lines and places
 * them. Text breaks across element boundaries: the runs of "foo<b>bar</b>"
 * are one word. An inline box on several lines gets one fragment per line.
 */
class InlineFlow {
public:
    using Children = std::list<LayoutBox>;
    using PlaceFloat = std::function<void(LayoutBox& box, float minY)>;

    InlineFlow(LayoutBox& container, float contentWidth, float contentX, FloatContext& floats, float originX,
               float originY, PlaceFloat placeFloat)
        : container_(container), width_(contentWidth), contentX_(contentX), floats_(floats), originX_(originX),
          originY_(originY), placeFloat_(std::move(placeFloat)) {}

    /// Lays the children [first, last) out from `top` (in the container's
    /// border box); returns where the next thing goes
    float layout(Children::iterator first, Children::iterator last, float top);
    /// Whether there was a line with anything in it
    bool hasLines() const { return lineCount_ > 0; }

private:
    enum class Kind { Text, Atom, Open, Close, Break, Float, Absolute, Block };
    // Something the line breaker takes as a whole: a word, an inline-block,
    // the start or end edge of an inline box
    struct Piece {
        Kind kind;
        LayoutBox* box;
        int parent = -1;           // enclosing inline box (index into inlines_); Open, Close: the box itself
        size_t start = 0, length = 0;
        float width = 0;           // its advance, without the space before it
        float space = 0;           // collapsible space before it, dropped at a line start
        bool breakBefore = false;  // a line may end before it
        bool tab = false;          // a preserved tab: as wide as to the next tab stop
        BidiClass bidi = BidiClass::Neutral;  // its direction, where the block mixes them
        float hang = 0;            // of its width: preserved spaces that may stick out of the line's end
    };
    struct Inline {                // an inline box with content
        LayoutBox* box;
        int parent;
        float raise = 0;           // its baseline above the container's
        float startX = 0;          // of the fragment on the current line
        bool opened = false, content = false;
        float left = 0, top = 0, right = 0, bottom = 0;  // bounds, in the container's border box
        bool placed = false, hasBlock = false;
        std::vector<LayoutBox::InlineFragment> fragments;  // in the container's border box
    };
    struct Placed {                // a piece on the current line
        Piece piece;
        float x;                   // from the line's start
        bool rtl = false;          // ordered right to left
        float spaceLeft = 0, spaceRight = 0;  // of the space before it, what ended up on each side
    };
    struct Run {                   // a text run, with its lines in the container's border box
        LayoutBox* box;
        int parent;
        std::vector<LayoutBox::TextLine> lines;
    };
    struct Moved {                 // a box placed in the container's border box
        LayoutBox* box;
        int parent;
        bool absolute;
    };

    void collect(Children::iterator first, Children::iterator last, int parent);
    void collectText(LayoutBox& run, int parent);
    void collectPreserved(LayoutBox& run, int parent, bool wraps);
    void push(Piece piece, bool takesSpace);
    void startLine();
    void setBand();
    /// `last`: a forced break or the end of the content follows
    void endLine(bool last);
    void justifyLine();
    /// Puts the line's pieces in visual order (UAX #9)
    void reorderLine();
    void pushWord(Piece word);
    void place(const Piece& piece, bool dropSpace);
    void placeSplit(Piece piece);
    void layoutBlockChild(LayoutBox& box, int parent);
    void addFragment(int index, float left, float right, float baseline, bool last);
    void include(int index, float left, float top, float right, float bottom);
    void finish();
    float raiseOf(const LayoutBox& box, int parent) const;
    const LayoutBox& fontOf(int parent) const { return parent < 0 ? container_ : *inlines_[(size_t)parent].box; }
    float lineSpace() const { return lineRight_ - lineLeft_; }

    LayoutBox& container_;
    float width_, contentX_;
    FloatContext& floats_;
    float originX_, originY_;
    PlaceFloat placeFloat_;

    std::vector<Piece> pieces_;
    std::vector<Inline> inlines_;
    std::vector<Run> runs_;
    std::vector<Moved> moved_;
    float pendingSpace_ = -1;        // collapsed white space before the next piece (its width)
    bool spaceWraps_ = true;
    bool breakAfterLast_ = false;    // a line may end after the last piece

    float y_ = 0;
    float lineLeft_ = 0, lineRight_ = 0;  // within the content box
    float lineWidth_ = 0;
    bool lineHasContent_ = false;
    std::vector<Placed> line_;
    std::vector<Piece> lateFloats_;
    std::vector<int> open_;          // inline boxes open at the start of the line
    int lineCount_ = 0;
    float indent_ = 0;               // text-indent, of the first line
    bool firstLine_ = true;
    bool bidi_ = false;              // the block's lines may need reordering
    bool afterMarker_ = false;       // nothing since a marker inside: white space collapses away
    float extraSpace_ = 0;           // what justifying adds to each space of the current line
};

/// Ends a line of a text run (one of its textLines) with an ellipsis, in the
/// line's own width and the `room` after it (line-clamp)
void ellipsizeLine(LayoutBox& run, size_t index, float room);

}  // namespace ZepraBrowser
