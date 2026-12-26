// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * layout_inline.cpp - Lines of inline content (see layout_inline.h)
 */

#include "layout_inline.h"

#include <algorithm>
#include <cmath>

namespace ZepraBrowser {

namespace {

constexpr float kFitSlop = 0.02f;

float textWidth(const LayoutBox& run, size_t start, size_t length) {
    return measureTextWidth(run.text.substr(start, length), run.fontSize, &run);
}

uint32_t codepointAt(const std::string& s, size_t i, size_t& next) {
    const unsigned char lead = (unsigned char)s[i];
    const size_t n = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
    next = std::min(s.size(), i + n);
    if (n == 1 || i + n > s.size()) return lead;
    uint32_t c = lead & (0x7Fu >> n);
    for (size_t k = 1; k < n; k++) c = (c << 6) | ((unsigned char)s[i + k] & 0x3F);
    return c;
}

// Scripts written without spaces: a line may break at each character
// (UAX #14 classes ID, CJ and the Hangul syllables)
bool isIdeographic(uint32_t c) {
    return (c >= 0x2E80 && c <= 0x2FDF) || (c >= 0x3001 && c <= 0x30FF) || (c >= 0x3105 && c <= 0x4DBF) ||
           (c >= 0x4E00 && c <= 0x9FFF) || (c >= 0xAC00 && c <= 0xD7A3) || (c >= 0xF900 && c <= 0xFAFF) ||
           (c >= 0xFF01 && c <= 0xFF60) || (c >= 0x20000 && c <= 0x3FFFD);
}

// Closing punctuation and small kana do not start a line, opening brackets
// do not end one (classes CL, CP, EX, NS and OP)
bool cannotStartLine(uint32_t c) {
    static const char32_t kSet[] =
        U"!),.:;?]}’”…、。々〉》」』】〕〗〙〜"
        U"ぁぃぅぇぉっゃゅょゎァィゥェォッャ"
        U"ュョヮ・ー！），．：；？］｝";
    for (const char32_t* p = kSet; *p; ++p)
        if (*p == c) return true;
    return false;
}
bool cannotEndLine(uint32_t c) {
    static const char32_t kSet[] = U"([{‘“〈《「『【〔〖〘（［｛";
    for (const char32_t* p = kSet; *p; ++p)
        if (*p == c) return true;
    return false;
}

bool breaksBetween(uint32_t before, uint32_t after, uint32_t beforeThat) {
    if (before == 0x200B) return true;  // zero width space
    if (cannotStartLine(after) || cannotEndLine(before)) return false;
    if (isIdeographic(before) || isIdeographic(after)) return before != 0xA0 && after != 0xA0;
    // After a hyphen inside a word, not before a number ("-1") or in "--"
    auto letter = [](uint32_t c) { return c > 0x7F || (c | 32) - 'a' < 26u; };
    auto digit = [](uint32_t c) { return c - '0' < 10u; };
    return (before == '-' || before == 0x2010) && letter(after) && (letter(beforeThat) || digit(beforeThat));
}

bool isAtomic(const LayoutBox& box) {
    return box.isImage || box.isInput || box.isSelect || box.inlineLevel || box.type == LayoutType::InlineBlock;
}

bool hasEdges(const LayoutBox& b) {
    return b.paddingLeft != 0 || b.paddingRight != 0 || b.borderLeft != 0 || b.borderRight != 0 ||
           b.marginLeft != 0 || b.marginRight != 0;
}

// Where an atomic inline's baseline is, from its border box's top: its last
// line's, or its bottom margin edge without one (CSS 2.1 §10.8.1); clipping
// takes away an inline-block's baseline, not an inline flex or grid box's
float atomBaseline(const LayoutBox& box) {
    if (box.isInput || box.isSelect) return box.height / 2 + box.fontSize * 0.35f;
    const bool items = box.type == LayoutType::Flex || box.type == LayoutType::Grid;
    if (!box.isImage && (items || !clipsContent(box)) && box.lastBaseline >= 0) return box.lastBaseline;
    return box.height + box.marginBottom;
}

// Whether a box's inline content has anything written right to left
bool mixesDirections(const LayoutBox& box) {
    if (box.type == LayoutType::None || isAtomic(box) || box.floatType || (isBlockLevel(box.type) && !box.inlineLevel))
        return false;
    return box.rtl || hasRightToLeft(box.text) || std::any_of(box.children.begin(), box.children.end(), mixesDirections);
}

// What of a line of text is painted before its ellipsis, in `room` for both
void cutLine(const LayoutBox& run, LayoutBox::TextLine& line, float room) {
    line.shown = line.width <= room + kFitSlop ? line.length
               : room > 0 ? std::min(line.length, fittingPrefix(run, line.start, line.length, room)) : 0;
    line.ellipsis = true;
}

float ellipsisWidth(const LayoutBox& run) {
    return measureTextWidth("\xE2\x80\xA6", run.fontSize, &run);
}

}  // namespace

// Breaks between two characters of a word without a space, also used for
// min-content widths
std::vector<size_t> wordBreaks(const LayoutBox& run, size_t start, size_t length) {
    std::vector<size_t> breaks;
    uint32_t before = 0, beforeThat = 0;
    for (size_t i = start, next; i < start + length; i = next) {
        uint32_t c = codepointAt(run.text, i, next);
        if (i > start && (run.wordBreak == 2 || breaksBetween(before, c, beforeThat))) breaks.push_back(i);
        beforeThat = before;
        before = c;
    }
    return breaks;
}

size_t fittingPrefix(const LayoutBox& run, size_t start, size_t length, float width) {
    // Widths grow with the text: search the character boundaries
    std::vector<size_t> ends;
    for (size_t i = start, next; i < start + length; i = next) {
        codepointAt(run.text, i, next);
        ends.push_back(next - start);
    }
    if (ends.empty()) return length;
    size_t low = 0, high = ends.size() - 1;
    while (low < high) {
        size_t mid = (low + high + 1) / 2;
        if (textWidth(run, start, ends[mid]) <= width + kFitSlop) low = mid;
        else high = mid - 1;
    }
    return ends[low];
}

// =============================================================================
// PIECES
// =============================================================================

// White space before a piece goes on the line with it (and a line may end
// there); the end edge of an inline box leaves it to what comes next
void InlineFlow::push(Piece piece, bool takesSpace) {
    if (piece.kind == Kind::Text || piece.kind == Kind::Atom || piece.kind == Kind::Break) afterMarker_ = piece.box->isMarker;
    if (takesSpace) {
        if (pendingSpace_ >= 0) {
            piece.space = pendingSpace_;
            piece.breakBefore = spaceWraps_;
            pendingSpace_ = -1;
        } else if (breakAfterLast_) {
            piece.breakBefore = true;
        }
        breakAfterLast_ = false;
    }
    pieces_.push_back(piece);
}

void InlineFlow::collectText(LayoutBox& run, int parent) {
    runs_.push_back({&run, parent, {}});
    const std::string& text = run.text;
    const bool wraps = !run.noWrap && !container_.noWrap;
    if (run.preserveSpaces) {
        collectPreserved(run, parent, wraps);
        return;
    }
    const float space = measureTextWidth(" ", run.fontSize, &run);
    auto addSpace = [&] {
        if (pendingSpace_ >= 0 || afterMarker_) return;  // collapses with the one before it
        pendingSpace_ = space;
        spaceWraps_ = wraps;
    };
    if (run.spaceBefore) addSpace();
    for (size_t i = 0; i < text.size();) {
        if (text[i] == ' ') { addSpace(); i++; continue; }
        if (text[i] == '\n') {
            pendingSpace_ = -1;
            push({Kind::Break, &run, parent}, false);
            i++;
            continue;
        }
        const size_t end = std::min(text.find_first_of(" \n", i), text.size());
        std::vector<size_t> breaks;
        if (wraps) breaks = wordBreaks(run, i, end - i);
        breaks.push_back(end);
        size_t from = i;
        for (size_t to : breaks) {
            Piece word{Kind::Text, &run, parent, from, to - from, textWidth(run, from, to - from)};
            if (from > i) breakAfterLast_ = true;
            pushWord(word);
            from = to;
        }
        i = end;
    }
    if (run.spaceAfter) addSpace();
}

// A word; where directions mix, each stretch of one direction by itself.
// They still hold together, and their widths add up to the word's.
void InlineFlow::pushWord(Piece word) {
    if (!bidi_) {
        push(word, true);
        return;
    }
    const size_t start = word.start;
    const float whole = word.width;
    float before = 0;
    const std::vector<BidiSpan> spans = bidiSpans(word.box->text, word.start, word.length);
    for (size_t i = 0; i < spans.size(); i++) {
        const size_t end = spans[i].start + spans[i].length;
        const float upTo = i + 1 == spans.size() ? whole : textWidth(*word.box, start, end - start);
        word.start = spans[i].start;
        word.length = spans[i].length;
        word.width = upTo - before;
        word.bidi = spans[i].kind;
        push(word, true);
        before = upTo;
    }
}

// Text whose spaces, tabs and newlines are kept (white-space: pre, pre-wrap,
// break-spaces). Where it wraps, a line may end after a tab or a sequence of
// spaces, which hang past the line's end (CSS Text 3 §4.1.2)
void InlineFlow::collectPreserved(LayoutBox& run, int parent, bool wraps) {
    const std::string& text = run.text;
    for (size_t i = 0; i < text.size();) {
        if (text[i] == '\n') {
            pendingSpace_ = -1;
            breakAfterLast_ = false;
            push({Kind::Break, &run, parent}, false);
            i++;
            continue;
        }
        if (text[i] == '\t') {
            Piece tab{Kind::Text, &run, parent, i, 1};
            tab.tab = true;
            push(tab, true);
            breakAfterLast_ = wraps;
            i++;
            continue;
        }
        const size_t end = std::min(text.find_first_of("\n\t", i), text.size());
        if (!wraps) {
            // As one piece: a right-to-left one is ordered inside as it is painted
            Piece all{Kind::Text, &run, parent, i, end - i, textWidth(run, i, end - i)};
            all.bidi = container_.rtl ? BidiClass::Right : BidiClass::Left;
            push(all, true);
            i = end;
            continue;
        }
        while (i < end) {
            const size_t wordEnd = std::min(text.find(' ', i), end);
            const size_t next = std::min(text.find_first_not_of(' ', wordEnd), end);
            std::vector<size_t> breaks = wordBreaks(run, i, wordEnd - i);
            breaks.push_back(wordEnd);
            size_t from = i;
            for (size_t to : breaks) {
                const bool atEnd = to == wordEnd;
                Piece word{Kind::Text, &run, parent, from, to - from, textWidth(run, from, to - from)};
                if (atEnd && next > wordEnd) {
                    // With the spaces after it
                    word.length = next - from;
                    const float whole = textWidth(run, from, word.length);
                    if (run.preserveSpaces == 1) word.hang = whole - word.width;
                    word.width = whole;
                }
                if (from > i) breakAfterLast_ = true;
                if (bidi_) {
                    for (const BidiSpan& span : bidiSpans(text, word.start, word.length)) {
                        if (span.kind == BidiClass::Neutral) continue;
                        word.bidi = span.kind;  // its first letter's
                        break;
                    }
                }
                push(word, true);
                from = to;
            }
            breakAfterLast_ = next > wordEnd;
            i = next;
        }
    }
}

void InlineFlow::collect(Children::iterator first, Children::iterator last, int parent) {
    for (auto it = first; it != last; ++it) {
        LayoutBox& box = *it;
        if (box.type == LayoutType::None) continue;
        // An inline box is no containing block: its children's percentages
        // are of the block around it
        if (parent >= 0) resolveBoxModelLengths(box, width_);
        const bool wraps = !fontOf(parent).noWrap && !container_.noWrap;
        auto after = [&] {
            if (box.spaceAfter && pendingSpace_ < 0 && !afterMarker_) {
                const LayoutBox& font = fontOf(parent);
                pendingSpace_ = measureTextWidth(" ", font.fontSize, &font);
                spaceWraps_ = wraps;
            }
        };
        if (box.positionType == 2 || box.positionType == 3) {
            push({Kind::Absolute, &box, parent}, false);
            after();
            continue;
        }
        if (box.floatType) {
            push({Kind::Float, &box, parent}, false);
            after();
            continue;
        }
        if (box.lineBreak) {
            if (box.lineBreak == 1) {
                pendingSpace_ = -1;
                breakAfterLast_ = false;
                push({Kind::Break, &box, parent}, false);
            } else {
                breakAfterLast_ = true;  // <wbr>
            }
            box.width = box.height = 0;
            moved_.push_back({&box, parent, false});
            continue;
        }
        if (isBlockLevel(box.type) && !box.inlineLevel) {
            pendingSpace_ = -1;
            breakAfterLast_ = false;
            push({Kind::Block, &box, parent}, false);
            continue;
        }
        if (isAtomic(box)) {
            layoutAtomicInline(box, width_);
            if (wraps) breakAfterLast_ = true;
            push({Kind::Atom, &box, parent, 0, 0, box.width + box.marginLeft + box.marginRight}, true);
            breakAfterLast_ = wraps;
            after();
            continue;
        }
        if (box.children.empty() && !box.text.empty()) {
            collectText(box, parent);
            continue;
        }
        const int index = (int)inlines_.size();
        inlines_.push_back({&box, parent});
        inlines_.back().raise = raiseOf(box, parent);
        const float leftEdge = box.marginLeft + box.borderLeft + box.paddingLeft;
        const float rightEdge = box.marginRight + box.borderRight + box.paddingRight;
        push({Kind::Open, &box, index, 0, 0, box.rtl ? rightEdge : leftEdge}, pendingSpace_ >= 0 || breakAfterLast_);
        collect(box.children.begin(), box.children.end(), index);
        push({Kind::Close, &box, index, 0, 0, box.rtl ? leftEdge : rightEdge}, false);
        after();
    }
}

// How far vertical-align raises an inline box's baseline over the block's
float InlineFlow::raiseOf(const LayoutBox& box, int parent) const {
    const LayoutBox& outer = fontOf(parent);
    const float base = parent < 0 ? 0 : inlines_[(size_t)parent].raise;
    float up, down, outerUp, outerDown;
    contentArea(box, up, down);
    contentArea(outer, outerUp, outerDown);
    switch (box.inlineAlign) {
        case InlineAlign::Sub: return base - (outer.fontSize / 5 + 1);
        case InlineAlign::Super: return base + outer.fontSize / 3 + 1;
        case InlineAlign::TextTop: return base + outerUp - up;
        case InlineAlign::TextBottom: return base - outerDown + down;
        case InlineAlign::Middle: return base + outer.fontSize * 0.25f - (up - down) / 2;
        case InlineAlign::Length:
            return base + box.inlineAlignLength.resolve(box.lineBoxHeight(), box.fontSize, layoutViewportWidth(),
                                                        layoutViewportHeight());
        default: return base;  // top and bottom align atomic inlines only
    }
}

// =============================================================================
// LINES
// =============================================================================

void InlineFlow::startLine() {
    line_.clear();
    lineWidth_ = 0;
    lineHasContent_ = false;
    setBand();
}

// The line's space: between the floats beside it, and after the first line's
// text-indent, which is as if a margin at its start (CSS Text 3 §7.1)
void InlineFlow::setBand() {
    float left = originX_ + contentX_, right = left + width_;
    if (!floats_.empty()) floats_.band(originY_ + y_, 1, left, right);
    lineLeft_ = left - originX_ - contentX_;
    lineRight_ = right - originX_ - contentX_;
    if (firstLine_) {
        if (container_.rtl) lineRight_ -= indent_;
        else lineLeft_ += indent_;
    }
}

void InlineFlow::place(const Piece& piece, bool dropSpace) {
    Placed placed{piece, 0};
    if (dropSpace) placed.piece.space = 0;
    placed.x = lineWidth_ + placed.piece.space;
    if (piece.tab) {
        const float x = lineLeft_ + placed.x;
        placed.piece.width = nextTabStop(*piece.box, x) - x;
    }
    lineWidth_ = placed.x + placed.piece.width;
    if (piece.kind == Kind::Text || piece.kind == Kind::Atom || piece.width != 0) lineHasContent_ = true;
    line_.push_back(placed);
}

// A word wider than its line, broken wherever it has to
// (overflow-wrap: break-word)
void InlineFlow::placeSplit(Piece piece) {
    piece.space = 0;
    while (piece.length > 0) {
        const float room = lineSpace() - lineWidth_;
        size_t n = piece.width <= room + kFitSlop ? piece.length
                                                  : fittingPrefix(*piece.box, piece.start, piece.length, room);
        Piece part = piece;
        part.length = n;
        part.width = n == piece.length ? piece.width : textWidth(*piece.box, piece.start, n);
        place(part, true);
        piece.start += n;
        piece.length -= n;
        if (piece.length == 0) break;
        piece.width = textWidth(*piece.box, piece.start, piece.length);
        endLine(false);
        startLine();
    }
}

void InlineFlow::include(int index, float left, float top, float right, float bottom) {
    for (; index >= 0; index = inlines_[(size_t)index].parent) {
        Inline& box = inlines_[(size_t)index];
        if (!box.placed) {
            box.left = left; box.top = top; box.right = right; box.bottom = bottom;
            box.placed = true;
        } else {
            box.left = std::min(box.left, left);
            box.top = std::min(box.top, top);
            box.right = std::max(box.right, right);
            box.bottom = std::max(box.bottom, bottom);
        }
        if (!box.hasBlock) break;  // lines of an inner box need not be inside the outer one's
    }
}

void InlineFlow::addFragment(int index, float left, float right, float baseline, bool last) {
    Inline& in = inlines_[(size_t)index];
    const LayoutBox& b = *in.box;
    float up, down;
    contentArea(b, up, down);
    LayoutBox::InlineFragment f;
    f.x = left;
    f.width = std::max(0.0f, right - left);
    f.y = baseline - in.raise - up - b.paddingTop - b.borderTop;
    f.height = up + down + b.paddingTop + b.borderTop + b.paddingBottom + b.borderBottom;
    f.first = in.fragments.empty();
    f.last = last;
    if (b.rtl) std::swap(f.first, f.last);  // its start edge is on the right
    in.fragments.push_back(f);
    include(index, f.x, f.y, f.x + f.width, f.y + f.height);
}

// text-align: justify: the line's free space, shared among its spaces
// (CSS Text 3 §6.4). Spaces that are preserved keep their width
void InlineFlow::justifyLine() {
    const float hang = line_.empty() ? 0 : line_.back().piece.hang;
    const float free = lineSpace() - lineWidth_ + hang;
    int spaces = 0;
    for (const Placed& p : line_) spaces += p.piece.space > 0;
    if (spaces == 0 || free <= 0) return;
    extraSpace_ = free / static_cast<float>(spaces);
    int before = 0;
    for (Placed& p : line_) {
        before += p.piece.space > 0;
        p.x += extraSpace_ * static_cast<float>(before);
    }
    lineWidth_ += free;
}

// Each piece, and the space before it, gets an embedding level: letters and
// numbers by the resolution of the paragraph or isolate they are in, the
// edges of an inline box by what is next to them inside it
void InlineFlow::reorderLine() {
    struct Item {
        size_t placed;
        bool space;
        BidiClass kind;
        bool edge = false;
        int level = 0;
    };
    struct Context {
        int base;
        std::vector<size_t> items;
    };
    std::vector<Item> items;
    std::vector<std::pair<size_t, int>> isolateEdges;
    std::vector<Context> contexts{{container_.rtl ? 1 : 0, {}}};
    auto enter = [&](const LayoutBox& box) {
        const int base = contexts.back().base;
        contexts.push_back({box.rtl ? (base + 1) | 1 : (base + 2) & ~1, {}});
    };
    auto leave = [&] {
        const Context context = std::move(contexts.back());
        contexts.pop_back();
        std::vector<BidiClass> kinds;
        for (size_t i : context.items) kinds.push_back(items[i].kind);
        const std::vector<int> levels = bidiLevels(kinds, context.base);
        for (size_t i = 0; i < levels.size(); i++) items[context.items[i]].level = levels[i];
    };
    for (int i : open_)
        if (inlines_[(size_t)i].box->bidiIsolate) enter(*inlines_[(size_t)i].box);
    for (size_t p = 0; p < line_.size(); p++) {
        const Piece& piece = line_[p].piece;
        if (piece.space > 0) {
            contexts.back().items.push_back(items.size());
            items.push_back({p, true, BidiClass::Neutral});
        }
        const size_t index = items.size();
        const bool edge = piece.kind == Kind::Open || piece.kind == Kind::Close;
        items.push_back({p, false, piece.kind == Kind::Text ? piece.bidi : BidiClass::Neutral, edge});
        if (!edge) {
            contexts.back().items.push_back(index);
        } else if (piece.box->bidiIsolate) {
            if (piece.kind == Kind::Open) {
                contexts.back().items.push_back(index);  // the isolate, as one neutral
                enter(*piece.box);
                isolateEdges.emplace_back(index, contexts.back().base);
            } else if (contexts.size() > 1) {
                isolateEdges.emplace_back(index, contexts.back().base);
                leave();
            }
        }
    }
    while (!contexts.empty()) leave();
    for (const auto& [index, level] : isolateEdges) items[index].level = level;
    const int base = container_.rtl ? 1 : 0;
    auto placesItself = [&](const Item& item) { return !item.edge || line_[item.placed].piece.box->bidiIsolate; };
    int level = base;
    for (size_t i = items.size(); i-- > 0;) {  // a start edge goes with what follows it
        if (placesItself(items[i])) level = items[i].level;
        else if (line_[items[i].placed].piece.kind == Kind::Open) items[i].level = level;
    }
    level = base;
    for (Item& item : items) {
        if (placesItself(item)) level = item.level;
        else if (line_[item.placed].piece.kind == Kind::Close) item.level = level;
    }

    std::vector<int> levels;
    levels.reserve(items.size());
    for (const Item& item : items) levels.push_back(item.level);
    const std::vector<size_t> order = visualOrder(levels);
    float x = 0;
    for (size_t k = 0; k < order.size(); k++) {
        const Item& item = items[order[k]];
        Placed& placed = line_[item.placed];
        if (item.space) {
            const float width = placed.piece.space + extraSpace_;
            if (k + 1 < order.size() && order[k + 1] == order[k] + 1) placed.spaceLeft = width;
            else if (k > 0 && order[k - 1] == order[k] + 1) placed.spaceRight = width;
            x += width;
            continue;
        }
        placed.x = x;
        placed.rtl = item.level & 1;
        x += placed.piece.width;
    }
}

void InlineFlow::endLine(bool last) {
    const bool content = lineHasContent_;
    extraSpace_ = 0;
    const bool justified = container_.textAlign == 3 && !last && content;
    if (justified) justifyLine();
    if (bidi_) reorderLine();

    // Heights over and under the baseline, starting with the block's own
    // (the strut, §10.8.1)
    float above = 0, below = 0;
    auto extend = [&](float up, float down) {
        above = std::max(above, up);
        below = std::max(below, down);
    };
    auto extendText = [&](const LayoutBox& b, float raise) {
        const float up = b.fontSize + b.halfLeadingShift();
        extend(up + raise, b.lineBoxHeight() - up - raise);
    };
    auto raise = [&](int parent) { return parent < 0 ? 0.0f : inlines_[(size_t)parent].raise; };
    float edgeAligned = 0;  // the tallest box aligned to the line's own edges
    if (content) {
        extendText(container_, 0);
        for (int i : open_) extendText(*inlines_[(size_t)i].box, raise(i));
        for (Placed& p : line_) {
            const LayoutBox& b = *p.piece.box;
            if (p.piece.kind == Kind::Text) {
                extendText(b, raise(p.piece.parent));
            } else if (p.piece.kind == Kind::Open) {
                extendText(b, raise(p.piece.parent));
            } else if (p.piece.kind == Kind::Atom) {
                const float height = b.height + b.marginTop + b.marginBottom;
                if (b.inlineAlign == InlineAlign::Top || b.inlineAlign == InlineAlign::Bottom) {
                    edgeAligned = std::max(edgeAligned, height);
                    continue;
                }
                const LayoutBox& outer = fontOf(p.piece.parent);
                float up = atomBaseline(b) + b.marginTop, outerUp, outerDown;
                contentArea(outer, outerUp, outerDown);
                switch (b.inlineAlign) {
                    case InlineAlign::Middle: up = height / 2 + outer.fontSize * 0.25f; break;
                    case InlineAlign::TextTop: up = outerUp; break;
                    case InlineAlign::TextBottom: up = height - outerDown; break;
                    case InlineAlign::Sub: up -= outer.fontSize / 5 + 1; break;
                    case InlineAlign::Super: up += outer.fontSize / 3 + 1; break;
                    case InlineAlign::Length:
                        up += b.inlineAlignLength.resolve(b.lineBoxHeight(), b.fontSize, layoutViewportWidth(),
                                                          layoutViewportHeight());
                        break;
                    default: break;
                }
                up += raise(p.piece.parent);
                p.piece.space = up;  // its margin box's top over the baseline, used below
                extend(up, height - up);
            }
        }
        if (edgeAligned > above + below) below = edgeAligned - above;
    }
    const float height = above + below, baseline = y_ + above;

    const float hang = line_.empty() ? 0 : line_.back().piece.hang;
    const float free = lineSpace() - lineWidth_ + hang;
    // A line that justify leaves alone is at its start side; one that does
    // not fit sticks out at its end side
    const bool toRight = container_.textAlign == 2 || (container_.textAlign == 3 && container_.rtl && !justified);
    float shift = container_.textAlign == 1 ? free / 2 : toRight ? free : 0;
    if (free < 0) shift = container_.rtl ? free : 0;
    // Whole pixels, so the glyphs aren't drawn blurred
    const float start = contentX_ + lineLeft_ + std::floor(shift);

    for (int i : open_) {
        inlines_[(size_t)i].opened = false;  // its fragment starts at its first content here
        inlines_[(size_t)i].content = false;
    }
    auto hold = [&](int parent, float x) {  // content at x: open boxes around it start there
        for (; parent >= 0; parent = inlines_[(size_t)parent].parent) {
            Inline& in = inlines_[(size_t)parent];
            in.content = true;
            if (!in.opened) { in.opened = true; in.startX = x; }
        }
    };
    // On a reordered line an inline box spans what of it is there
    struct Extent {
        float left = 0, right = 0;
        bool set = false, closed = false;
    };
    std::vector<Extent> extents(bidi_ ? inlines_.size() : 0);
    auto extendInlines = [&](int i, float left, float right) {
        for (; i >= 0; i = inlines_[(size_t)i].parent) {
            Extent& e = extents[(size_t)i];
            e.left = e.set ? std::min(e.left, left) : left;
            e.right = e.set ? std::max(e.right, right) : right;
            e.set = true;
        }
    };
    float lastRight = start;
    std::vector<std::pair<Run*, size_t>> texts;  // the text on this line: a run, and which of its lines
    for (const Placed& p : line_) {
        LayoutBox& b = *p.piece.box;
        const float x = start + p.x;
        // The space before it is the text's in front of it, or its own
        const float gap = bidi_ ? 0 : x - lastRight;
        bool ownSpace = true;
        if (gap > 0 && !texts.empty() && (p.piece.kind == Kind::Text || p.piece.kind == Kind::Atom || p.piece.kind == Kind::Open)) {
            const auto& [before, line] = texts.back();
            if (before->box != &b && before->box->spaceAfter) {
                if (before->lines[line].x + before->lines[line].width >= lastRight - kFitSlop) before->lines[line].spaceRight = gap;
                ownSpace = false;
            }
        }
        if (bidi_ && (p.piece.kind == Kind::Open || p.piece.kind == Kind::Close)) {
            const int index = p.piece.parent;
            const Inline& in = inlines_[(size_t)index];
            if (p.piece.width != 0) {
                extendInlines(in.parent, x, x + p.piece.width);
                const bool leftEdge = (p.piece.kind == Kind::Open) != b.rtl;
                extendInlines(index, x + (leftEdge ? b.marginLeft : 0),
                              x + p.piece.width - (leftEdge ? 0 : b.marginRight));
            }
            if (p.piece.kind == Kind::Open) {
                open_.push_back(index);
            } else {
                open_.erase(std::remove(open_.begin(), open_.end(), index), open_.end());
                extents[(size_t)index].closed = true;
                if (!extents[(size_t)index].set && !in.placed) include(index, x, baseline, x, baseline);
            }
            continue;
        }
        if (bidi_ && (p.piece.kind == Kind::Text || p.piece.kind == Kind::Atom))
            extendInlines(p.piece.parent, x, x + p.piece.width);
        switch (p.piece.kind) {
            case Kind::Text: {
                hold(p.piece.parent, x);
                const float top = baseline - raise(p.piece.parent) - (b.fontSize + b.halfLeadingShift());
                auto run = std::find_if(runs_.rbegin(), runs_.rend(), [&](const Run& r) { return r.box == &b; });
                auto& lines = run->lines;
                if (!bidi_ && !lines.empty() && lines.back().y == top && &p != line_.data() && (&p - 1)->piece.box == &b &&
                    !p.piece.tab && !(&p - 1)->piece.tab) {
                    lines.back().length = p.piece.start + p.piece.length - lines.back().start;
                    lines.back().width = x + p.piece.width - lines.back().x;
                } else {
                    LayoutBox::TextLine line;
                    line.start = p.piece.start;
                    line.length = p.piece.length;
                    line.x = x;
                    line.y = top;
                    line.width = p.piece.width;
                    line.wordSpacing = bidi_ ? 0 : extraSpace_;
                    line.rtl = p.rtl;
                    if (b.spaceBefore && ownSpace) line.spaceLeft = std::max(0.0f, gap);
                    if (bidi_ && (p.piece.start > 0 || b.spaceBefore)) {
                        line.spaceLeft = p.spaceLeft;
                        line.spaceRight = p.spaceRight;
                    }
                    lines.push_back(line);
                    texts.emplace_back(&*run, lines.size() - 1);
                }
                lastRight = x + p.piece.width;
                break;
            }
            case Kind::Atom: {
                hold(p.piece.parent, x);
                b.x = x + b.marginLeft;
                if (b.inlineAlign == InlineAlign::Top) b.y = y_ + b.marginTop;
                else if (b.inlineAlign == InlineAlign::Bottom) b.y = y_ + height - b.marginBottom - b.height;
                else b.y = baseline - p.piece.space + b.marginTop;
                moved_.push_back({&b, p.piece.parent, false});
                lastRight = x + p.piece.width;
                break;
            }
            case Kind::Open: {
                Inline& in = inlines_[(size_t)p.piece.parent];
                in.opened = true;
                in.content = p.piece.width != 0;
                in.startX = x + b.marginLeft;
                if (p.piece.width != 0) hold(in.parent, x);
                open_.push_back(p.piece.parent);
                lastRight = x + p.piece.width;
                break;
            }
            case Kind::Close: {
                Inline& in = inlines_[(size_t)p.piece.parent];
                if (p.piece.width != 0) hold(p.piece.parent, x);
                lastRight = x + p.piece.width;
                if (in.content) addFragment(p.piece.parent, in.startX, lastRight - b.marginRight, baseline, true);
                else if (!in.placed) include(p.piece.parent, x, baseline, x, baseline);
                open_.erase(std::remove(open_.begin(), open_.end(), p.piece.parent), open_.end());
                break;
            }
            case Kind::Absolute:
                // Where it would have been: on the line, or under it
                b.staticX = b.staticInline ? x : contentX_;
                b.staticY = b.staticInline || !content ? y_ : y_ + height;
                moved_.push_back({&b, p.piece.parent, true});
                break;
            default: break;
        }
    }
    for (size_t i = 0; i < extents.size(); i++)
        if (extents[i].set) addFragment((int)i, extents[i].left, extents[i].right, baseline, extents[i].closed);
    for (int i : open_)
        if (!bidi_ && inlines_[(size_t)i].content) addFragment(i, inlines_[(size_t)i].startX, lastRight, baseline, false);

    // text-overflow: ellipsis: text past the line's end gives way to an
    // ellipsis; its box stays as it is (CSS Overflow 3 §4)
    const float edge = contentX_ + lineRight_;
    auto lineOf = [](const std::pair<Run*, size_t>& t) -> LayoutBox::TextLine& { return t.first->lines[t.second]; };
    if (container_.textOverflowEllipsis && !container_.rtl && !texts.empty() && clipsContent(container_) &&
        lineOf(texts.back()).x + lineOf(texts.back()).width - hang > edge + kFitSlop) {
        for (size_t k = texts.size(); k-- > 0;) {
            LayoutBox::TextLine& line = lineOf(texts[k]);
            const LayoutBox& run = *texts[k].first->box;
            const float room = edge - ellipsisWidth(run) - line.x;
            if (room > 0 || k == 0) {
                cutLine(run, line, room);
                // The first thing on a line is shown, if only in part
                if (k == 0 && line.shown == 0) line.shown = fittingPrefix(run, line.start, line.length, 0);
                break;
            }
            line.shown = 0;  // the ellipsis goes before it
        }
    }

    if (FloatContext::LineClamp& clamp = floats_.clamp; content && clamp.limit > 0 && ++clamp.count == clamp.limit) {
        clamp.bottom = originY_ + y_ + height;
        clamp.run = texts.empty() ? nullptr : texts.back().first->box;
        if (clamp.run) clamp.room = edge - lineOf(texts.back()).x - lineOf(texts.back()).width;
        clamp.line = texts.empty() ? 0 : texts.back().second;
    }

    if (content) {
        firstLine_ = false;
        lineCount_++;
        if (container_.firstBaseline < 0) container_.firstBaseline = baseline;
        container_.lastBaseline = baseline;
        y_ += height;
    }
    line_.clear();
    for (const Piece& late : lateFloats_) {
        placeFloat_(*late.box, y_);
        moved_.push_back({late.box, late.parent, false});
    }
    lateFloats_.clear();
}

// A block inside an inline box splits the lines around it (§9.2.1.1)
void InlineFlow::layoutBlockChild(LayoutBox& box, int parent) {
    firstLine_ = false;
    if (box.clearType) y_ = std::max(y_, floats_.clearBottom(box.clearType) - originY_);
    const float below = layoutFlowBlock(box, width_, floats_, originX_ + contentX_, originY_ + y_);
    box.x = contentX_ + box.marginLeft;
    box.y = y_ + box.marginTop;
    moved_.push_back({&box, parent, false});
    for (int i = parent; i >= 0; i = inlines_[(size_t)i].parent) inlines_[(size_t)i].hasBlock = true;
    include(parent, box.x, box.y, box.x + box.width, box.y + box.height);
    y_ = box.y + box.height + below;
    lineCount_++;
    if (box.lastBaseline >= 0) {
        if (container_.firstBaseline < 0) container_.firstBaseline = box.y + box.firstBaseline;
        container_.lastBaseline = box.y + box.lastBaseline;
    }
}

float InlineFlow::layout(Children::iterator first, Children::iterator last, float top) {
    bidi_ = container_.rtl || std::any_of(first, last, mixesDirections);
    collect(first, last, -1);
    y_ = top;
    if (container_.textIndent.isSet()) {
        // Only a line that starts the block, not one after a block in it
        firstLine_ = std::all_of(container_.children.begin(), first, [](const LayoutBox& before) {
            return before.type == LayoutType::None || before.floatType || before.positionType == 2 ||
                   before.positionType == 3;
        });
        indent_ = container_.textIndent.resolve(width_, container_.fontSize, layoutViewportWidth(),
                                                layoutViewportHeight());
    }
    startLine();
    for (size_t i = 0; i < pieces_.size();) {
        const Piece& piece = pieces_[i];
        if (piece.kind == Kind::Break) {
            // An empty line is as tall as the block's font
            lineHasContent_ = true;
            endLine(true);
            if (piece.box->lineBreak && piece.box->clearType)
                y_ = std::max(y_, floats_.clearBottom(piece.box->clearType) - originY_);
            startLine();
            i++;
            continue;
        }
        if (piece.kind == Kind::Block) {
            endLine(true);
            layoutBlockChild(*piece.box, piece.parent);
            startLine();
            i++;
            continue;
        }
        if (piece.kind == Kind::Float) {
            LayoutBox& box = *piece.box;
            if (!lineHasContent_) {
                placeFloat_(box, y_);
                moved_.push_back({&box, piece.parent, false});
            } else {
                // Beside this line when there is room, else under it
                layoutAtomicInline(box, width_);
                if (!box.clearType && lineWidth_ + box.totalWidth() <= lineSpace() + kFitSlop) {
                    placeFloat_(box, y_);
                    moved_.push_back({&box, piece.parent, false});
                } else {
                    lateFloats_.push_back(piece);
                }
            }
            setBand();
            i++;
            continue;
        }

        // What has to stay together: up to the next place a line may end
        size_t end = i + 1;
        float width = piece.width;
        while (end < pieces_.size()) {
            const Piece& next = pieces_[end];
            if (next.breakBefore || next.kind == Kind::Break || next.kind == Kind::Block || next.kind == Kind::Float)
                break;
            width += next.space + next.width;
            end++;
        }
        width -= pieces_[end - 1].hang;
        bool dropSpace = !lineHasContent_;
        if (width > 0 && lineWidth_ + (dropSpace ? 0 : piece.space) + width > lineSpace() + kFitSlop) {
            if (lineHasContent_ && piece.breakBefore) {
                endLine(false);
                startLine();
                dropSpace = true;
            }
            // Beside floats it may have to go below them
            while (!lineHasContent_ && width > lineSpace() + kFitSlop && lineSpace() < width_ - kFitSlop) {
                const float next = floats_.nextBottom(originY_ + y_) - originY_;
                if (next <= y_) break;
                y_ = next;
                std::vector<Placed> held = line_;
                const float heldWidth = lineWidth_;
                startLine();
                line_ = std::move(held);
                lineWidth_ = heldWidth;
            }
        }
        for (size_t k = i; k < end; k++) {
            const Piece& p = pieces_[k];
            if (p.kind == Kind::Text && p.box->wordBreak && !p.box->noWrap &&
                lineWidth_ + (dropSpace ? 0 : p.space) + p.width - p.hang > lineSpace() + kFitSlop) {
                placeSplit(p);
            } else {
                place(p, dropSpace && !lineHasContent_);
            }
        }
        i = end;
    }
    endLine(true);
    finish();
    return y_;
}

// Positions so far are in the container's border box; boxes inside inline
// boxes take theirs from those
void InlineFlow::finish() {
    for (Inline& in : inlines_) {
        LayoutBox& b = *in.box;
        b.width = in.right - in.left;
        b.height = in.bottom - in.top;
        b.x = in.left;
        b.y = in.top;
        b.fragments.clear();
        if (in.fragments.size() > 1 || in.hasBlock) {
            b.fragments = std::move(in.fragments);
            for (LayoutBox::InlineFragment& f : b.fragments) {
                f.x -= in.left;
                f.y -= in.top;
            }
        }
        b.fragmented = in.hasBlock || !b.fragments.empty();
    }
    auto originX = [&](int parent) { return parent < 0 ? 0 : inlines_[(size_t)parent].left; };
    auto originY = [&](int parent) { return parent < 0 ? 0 : inlines_[(size_t)parent].top; };
    for (Run& run : runs_) {
        LayoutBox& b = *run.box;
        b.textLines.clear();
        b.height = 0;
        b.width = 0;
        if (run.lines.empty()) {
            b.x = b.y = 0;
            if (!b.text.empty()) b.textLines.push_back({});  // only newlines: nothing to paint
        } else if (run.lines.size() == 1) {
            b.x = run.lines[0].x;
            b.y = run.lines[0].y;
            b.width = run.lines[0].width;
            b.height = b.lineBoxHeight();
            // Kept when it isn't simply all of the text
            LayoutBox::TextLine& line = run.lines[0];
            if (line.start > 0 || line.length < b.text.size() || line.wordSpacing > 0 || line.ellipsis ||
                line.shown < line.length || b.text == "\t" || line.rtl ||
                (!b.decorations.empty() && (line.spaceLeft > 0 || line.spaceRight > 0))) {
                line.x = line.y = 0;
                b.textLines.push_back(line);
            }
        } else {
            // Over several lines: the box starts at the block's content edge
            b.x = contentX_;
            b.y = run.lines.front().y;
            for (LayoutBox::TextLine& line : run.lines) {
                line.x -= b.x;
                line.y -= b.y;
                b.width = std::max(b.width, line.x + line.width);
            }
            b.height = run.lines.back().y + b.lineBoxHeight();
            b.textLines = std::move(run.lines);
        }
        b.x -= originX(run.parent);
        b.y -= originY(run.parent);
    }
    for (const Moved& m : moved_) {
        (m.absolute ? m.box->staticX : m.box->x) -= originX(m.parent);
        (m.absolute ? m.box->staticY : m.box->y) -= originY(m.parent);
    }
    // From the inside out, so an outer box's own place is still the block's
    for (size_t i = inlines_.size(); i-- > 0;) {
        Inline& in = inlines_[i];
        in.box->x -= originX(in.parent);
        in.box->y -= originY(in.parent);
        for (LayoutBox& child : in.box->children)
            if (child.positionType == 1) offsetRelative(child, width_, -1);
    }
}

void ellipsizeLine(LayoutBox& run, size_t index, float room) {
    if (run.textLines.empty()) {
        LayoutBox::TextLine whole;
        whole.length = run.text.size();
        whole.width = run.width;
        run.textLines.push_back(whole);
    }
    if (index >= run.textLines.size()) return;
    LayoutBox::TextLine& line = run.textLines[index];
    cutLine(run, line, std::max(0.0f, line.width + room - ellipsisWidth(run)));
}

}  // namespace ZepraBrowser
