// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// Selecting text on a page with the mouse, by character.
//
// The page's painted text is collected as runs, one per line of a text box,
// in document order and at the screen positions the last paint gave them.
// A selection point is a run and a byte offset inside it. The browser keeps
// the anchor (where the press started) and the focus (where the pointer is),
// draws the runs between them highlighted, and copies their text.
#pragma once

#include "browser/layout_engine.h"

#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace ZepraBrowser::Selection {

/// The width of text in a box's font (the layout engine's own measure)
using WidthFn = std::function<float(const std::string& text, float fontSize, const LayoutBox* box)>;

/// One line of painted text
struct Run {
    const LayoutBox* box = nullptr;
    const LayoutBox* block = nullptr;   // the nearest block ancestor: lines of one block join with spaces
    std::string text;                   // this line's text
    float x = 0, y = 0, w = 0, h = 0;   // its line box on screen
    float fontSize = 16;
    float wordSpacing = 0;              // what justifying adds to each space
    bool spaceBefore = false;           // white space of the text before it, on the same line
    int newlines = 0;                   // preserved newlines (white-space: pre) right before it
};

/// The page's text runs in document order (hidden, transparent and form
/// control boxes are left out: fields keep their own selection)
std::vector<Run> collectRuns(const LayoutBox& root, const WidthFn& width);

struct Point {
    int run = -1;        // -1: nowhere
    size_t offset = 0;   // byte offset in the run's text, on a UTF-8 character boundary
    bool valid() const { return run >= 0; }
    bool operator==(const Point& o) const { return run == o.run && offset == o.offset; }
    bool operator<(const Point& o) const { return run < o.run || (run == o.run && offset < o.offset); }
};

/// The character boundary in a run nearest to screen x
size_t offsetAtX(const Run& run, float x, const WidthFn& width);
/// The screen x of a boundary in a run
float xAtOffset(const Run& run, size_t offset, const WidthFn& width);

/// The selection point for a screen position: on a line, the nearest
/// boundary; between or beside lines, the end of the line before or the
/// start of the line after
Point hitTest(const std::vector<Run>& runs, float x, float y, const WidthFn& width);

/// The word around a boundary (letters, digits, _ and any non-ASCII), as [start, end)
std::pair<size_t, size_t> wordAt(const std::string& text, size_t offset);
/// The line around a boundary, without its line break, as [start, end)
std::pair<size_t, size_t> lineAt(const std::string& text, size_t offset);

/// The text between two points (either order). Lines of one block join
/// with a space, different blocks with a newline.
std::string textBetween(const std::vector<Run>& runs, Point a, Point b);

struct Rect {
    float x = 0, y = 0, w = 0, h = 0;
};
/// The highlight rectangles between two points, one per line
std::vector<Rect> highlightRects(const std::vector<Run>& runs, Point a, Point b, const WidthFn& width);

/// The first and last points of all text
Point startOf(const std::vector<Run>& runs);
Point endOf(const std::vector<Run>& runs);

}  // namespace ZepraBrowser::Selection
