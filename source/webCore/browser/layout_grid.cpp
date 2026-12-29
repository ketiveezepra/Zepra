// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file layout_grid.cpp
 * @brief CSS Grid layout (https://www.w3.org/TR/css-grid-1/): track lists
 *        (lengths, %, fr, auto, min/max-content, minmax(), fit-content(),
 *        repeat() with counts, auto-fill and auto-fit, line names),
 *        grid-template-areas, line-based and named placement, auto
 *        placement (row or column flow, sparse or dense), implicit tracks,
 *        gaps, item and content alignment, right-to-left columns and the
 *        grid areas of absolutely positioned children. Tracks are sized in
 *        layout_grid_tracks.cpp.
 *
 * Simplifications: subgrid and masonry are not supported; baseline
 * alignment is start.
 */

#include "browser/layout_engine.h"
#include "scripting/page_geometry.hpp"
#include "browser/layout_grid_tracks.h"
#include "css/css_computed_style.hpp"

#include <algorithm>
#include <cctype>
#include <climits>
#include <cmath>
#include <limits>
#include <map>
#include <string>
#include <vector>

namespace ZepraBrowser {

namespace {

using Zepra::WebCore::CSSLength;

// --- Track lists -----------------------------------------------------------

struct TrackSize {
    enum Kind { Length, Fr, Auto, MinContent, MaxContent, FitContent };
    Kind kind = Auto;
    CSSLength length;  // for Length and FitContent: px or a percentage
    float fr = 0;
};

struct Track {
    TrackSize min, max;
};

struct TrackList {
    std::vector<Track> tracks;
    std::vector<std::vector<std::string>> names;  // names[i]: names of line i (tracks.size() + 1)
    // repeat(auto-fill | auto-fit, ...), expanded once the count is known
    int autoAt = -1;  // index in `tracks` where the repetition goes
    bool autoFit = false;
    std::vector<Track> autoTracks;
    std::vector<std::vector<std::string>> autoNames;  // names before each repeated track, + after the last
    int autoCount = 0;  // tracks the repetition became (set by expandAutoRepeat)
};

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// Splits on whitespace (and commas when `commas`), keeping (...) and [...] together
std::vector<std::string> splitTop(const std::string& s, bool commas = false) {
    std::vector<std::string> out;
    std::string cur;
    int depth = 0;
    for (char c : s) {
        if (c == '(' || c == '[') depth++;
        if (c == ')' || c == ']') depth = std::max(0, depth - 1);
        bool sep = depth == 0 && (std::isspace(static_cast<unsigned char>(c)) || (commas && c == ','));
        if (sep) {
            if (!cur.empty()) out.push_back(cur);
            cur.clear();
        } else {
            cur += c;
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

// A length or percentage, math functions included; false for anything else.
// Every unit but % becomes px
bool parseTrackLength(const std::string& token, float fontSize, CSSLength& out) {
    Zepra::WebCore::CSSLengthContext context;
    context.fontSize = fontSize;
    context.viewportWidth = layoutViewportWidth();
    context.viewportHeight = layoutViewportHeight();
    out = CSSLength::parse(token, context);
    if (out.isAuto()) return false;
    if (!out.isPercent())
        out = CSSLength::px(std::max(0.0f, out.toPx(fontSize, 16.0f, context.viewportWidth, context.viewportHeight, 0)));
    return true;
}

bool parseBreadth(const std::string& raw, float fontSize, TrackSize& out) {
    std::string t = lower(raw);
    out = TrackSize();
    if (t == "auto") return true;
    if (t == "min-content") { out.kind = TrackSize::MinContent; return true; }
    if (t == "max-content") { out.kind = TrackSize::MaxContent; return true; }
    if (t.size() > 2 && t.compare(t.size() - 2, 2, "fr") == 0) {
        char* end = nullptr;
        const float factor = std::strtof(t.c_str(), &end);
        if (end != t.c_str() + t.size() - 2 || !(factor >= 0)) return false;
        out.kind = TrackSize::Fr;
        out.fr = factor;
        return true;
    }
    out.kind = TrackSize::Length;
    return parseTrackLength(t, fontSize, out.length);
}

std::string inside(const std::string& token, size_t open) {
    size_t close = token.rfind(')');
    if (close == std::string::npos || close <= open) return "";
    return token.substr(open + 1, close - open - 1);
}

bool parseTrack(const std::string& token, float fontSize, Track& out) {
    std::string t = lower(token);
    if (t.rfind("minmax(", 0) == 0) {
        auto args = splitTop(inside(token, 6), true);
        if (args.size() != 2) return false;
        if (!parseBreadth(args[0], fontSize, out.min) || !parseBreadth(args[1], fontSize, out.max)) return false;
        if (out.min.kind == TrackSize::Fr) out.min = TrackSize();  // a flexible minimum is invalid; auto
        return true;
    }
    if (t.rfind("fit-content(", 0) == 0) {
        out.min = out.max = TrackSize();
        out.max.kind = TrackSize::FitContent;
        return parseTrackLength(lower(inside(token, 11)), fontSize, out.max.length);
    }
    TrackSize s;
    if (!parseBreadth(token, fontSize, s)) return false;
    // A bare fr track is minmax(auto, Nfr)
    out.min = s.kind == TrackSize::Fr ? TrackSize() : s;
    out.max = s;
    return true;
}

std::vector<std::string> lineNames(const std::string& token) {
    std::vector<std::string> out;
    for (const auto& n : splitTop(token.substr(1, token.size() - 2))) out.push_back(n);
    return out;
}

// grid-template-columns / -rows (and grid-auto-* without names or repeat)
TrackList parseTrackList(const std::string& text, float fontSize) {
    TrackList list;
    list.names.emplace_back();
    std::string t = lower(text);
    if (t.empty() || t == "none") return list;
    for (const auto& token : splitTop(text)) {
        std::string lt = lower(token);
        if (token.front() == '[' && token.back() == ']') {
            for (auto& n : lineNames(token)) list.names.back().push_back(n);
            continue;
        }
        if (lt.rfind("repeat(", 0) == 0) {
            std::string body = inside(token, 6);
            size_t comma = std::string::npos;
            int depth = 0;
            for (size_t i = 0; i < body.size(); ++i) {
                if (body[i] == '(' || body[i] == '[') depth++;
                else if (body[i] == ')' || body[i] == ']') depth--;
                else if (body[i] == ',' && depth == 0) { comma = i; break; }
            }
            if (comma == std::string::npos) continue;
            std::string countText = lower(splitTop(body.substr(0, comma)).empty() ? "" : splitTop(body.substr(0, comma))[0]);
            std::vector<Track> tracks;
            std::vector<std::vector<std::string>> names(1);
            for (const auto& part : splitTop(body.substr(comma + 1))) {
                if (part.front() == '[' && part.back() == ']') {
                    for (auto& n : lineNames(part)) names.back().push_back(n);
                    continue;
                }
                Track tr;
                if (!parseTrack(part, fontSize, tr)) continue;
                tracks.push_back(tr);
                names.emplace_back();
            }
            if (tracks.empty()) continue;
            if (countText == "auto-fill" || countText == "auto-fit") {
                if (list.autoAt >= 0) continue;  // only one auto repetition is allowed
                list.autoAt = static_cast<int>(list.tracks.size());
                list.autoFit = countText == "auto-fit";
                list.autoTracks = tracks;
                list.autoNames = names;
                continue;
            }
            int count = 0;
            try { count = std::stoi(countText); } catch (...) { count = 0; }
            count = std::clamp(count, 0, 10000);
            for (int r = 0; r < count; ++r) {
                for (auto& n : names[0]) list.names.back().push_back(n);
                for (size_t k = 0; k < tracks.size(); ++k) {
                    list.tracks.push_back(tracks[k]);
                    list.names.push_back(names[k + 1]);
                }
            }
            continue;
        }
        Track tr;
        if (!parseTrack(token, fontSize, tr)) continue;
        list.tracks.push_back(tr);
        list.names.emplace_back();
    }
    return list;
}

// Its px against the container's size (< 0: indefinite); -1 when that is
// not a definite size
float definiteSize(const TrackSize& s, float available) {
    if (s.kind != TrackSize::Length || (s.length.isPercent() && available < 0)) return -1;
    if (!s.length.isPercent()) return s.length.value;
    return std::max(0.0f, s.length.toPx(16.0f, 16.0f, layoutViewportWidth(), layoutViewportHeight(), available));
}

// Percentages of an indefinite size are auto (§7.2.1)
GridTrack resolveTrack(const Track& t, float available) {
    GridTrack out;
    const float min = definiteSize(t.min, available), max = definiteSize(t.max, available);
    if (min >= 0) { out.min = GridTrack::Min::Fixed; out.minPx = min; }
    else if (t.min.kind == TrackSize::MinContent) out.min = GridTrack::Min::MinContent;
    else if (t.min.kind == TrackSize::MaxContent) out.min = GridTrack::Min::MaxContent;
    if (max >= 0) { out.max = GridTrack::Max::Fixed; out.maxPx = max; }
    else if (t.max.kind == TrackSize::Fr) { out.max = GridTrack::Max::Flex; out.flex = t.max.fr; }
    else if (t.max.kind == TrackSize::MinContent) out.max = GridTrack::Max::MinContent;
    else if (t.max.kind == TrackSize::MaxContent) out.max = GridTrack::Max::MaxContent;
    else if (t.max.kind == TrackSize::FitContent) {
        TrackSize limit = t.max;
        limit.kind = TrackSize::Length;
        const float px = definiteSize(limit, available);
        if (px >= 0) { out.max = GridTrack::Max::FitContent; out.maxPx = px; }
        else out.max = GridTrack::Max::MaxContent;
    }
    return out;
}

// Expands an auto repetition (CSS Grid §7.2.3.2): as many repetitions as
// fit `available` (the container's size or maximum size), or with `atLeast`
// the fewest that fill it (its minimum size); one when it is indefinite
void expandAutoRepeat(TrackList& list, float available, float gap, bool atLeast = false) {
    if (list.autoAt < 0) return;
    int count = 1;
    if (available >= 0) {
        float others = 0;
        for (const Track& t : list.tracks) {
            float s = definiteSize(t.max, available);
            if (s < 0) s = definiteSize(t.min, available);
            others += std::max(0.0f, s);
        }
        float repeatSize = 0;
        bool ok = true;
        for (const Track& t : list.autoTracks) {
            float s = definiteSize(t.max, available);
            float m = definiteSize(t.min, available);
            if (s < 0 || (m >= 0 && m > s)) s = m;
            if (s < 0) { ok = false; break; }
            repeatSize += s;
        }
        size_t n = list.autoTracks.size();
        size_t fixedCount = list.tracks.size();
        if (ok && repeatSize > 0) {
            // Largest count whose tracks and gaps fit
            float free = available - others - gap * static_cast<float>(fixedCount);
            float per = repeatSize + gap * static_cast<float>(n);
            const float fit = (free + gap) / per;
            count = std::max(1, static_cast<int>(atLeast ? std::ceil(fit) : std::floor(fit)));
            count = std::min(count, 10000);
        }
    }
    std::vector<Track> tracks(list.tracks.begin(), list.tracks.begin() + list.autoAt);
    std::vector<std::vector<std::string>> names(list.names.begin(), list.names.begin() + list.autoAt + 1);
    for (int r = 0; r < count; ++r) {
        for (auto& n : list.autoNames[0]) names.back().push_back(n);
        for (size_t k = 0; k < list.autoTracks.size(); ++k) {
            tracks.push_back(list.autoTracks[k]);
            names.push_back(list.autoNames[k + 1]);
        }
    }
    for (auto& n : list.names[list.autoAt]) names.back().push_back(n);
    for (size_t i = static_cast<size_t>(list.autoAt); i < list.tracks.size(); ++i) {
        tracks.push_back(list.tracks[i]);
        names.push_back(list.names[i + 1]);
    }
    list.autoCount = count * static_cast<int>(list.autoTracks.size());
    list.tracks = std::move(tracks);
    list.names = std::move(names);
}

// --- Areas and placement ---------------------------------------------------

struct Area {
    int rowStart, rowEnd, colStart, colEnd;  // 0-based lines
};

// grid-template-areas: "a a b" "c c b"
bool parseAreas(const std::string& text, std::map<std::string, Area>& areas, int& rows, int& cols) {
    rows = cols = 0;
    std::vector<std::vector<std::string>> grid;
    size_t i = 0;
    while (i < text.size()) {
        char q = text[i];
        if (q != '"' && q != '\'') { ++i; continue; }
        size_t end = text.find(q, i + 1);
        if (end == std::string::npos) break;
        std::vector<std::string> cells;
        std::string row = text.substr(i + 1, end - i - 1), cell;
        for (char c : row) {
            if (std::isspace(static_cast<unsigned char>(c))) {
                if (!cell.empty()) cells.push_back(cell);
                cell.clear();
            } else if (c == '.' && (cell.empty() || cell.find_first_not_of('.') == std::string::npos)) {
                cell += c;  // a run of dots is one null cell token
            } else {
                if (!cell.empty() && cell.find_first_not_of('.') == std::string::npos) {
                    cells.push_back(cell);
                    cell.clear();
                }
                cell += c;
            }
        }
        if (!cell.empty()) cells.push_back(cell);
        grid.push_back(cells);
        i = end + 1;
    }
    if (grid.empty()) return false;
    cols = static_cast<int>(grid[0].size());
    for (const auto& r : grid) {
        if (static_cast<int>(r.size()) == cols && cols > 0) continue;
        cols = 0;  // rows must match and have cells, else the value is invalid
        return false;
    }
    rows = static_cast<int>(grid.size());
    for (int r = 0; r < rows; ++r) {
        for (int c = 0; c < cols; ++c) {
            const std::string& name = grid[r][c];
            if (name[0] == '.') continue;
            auto it = areas.find(name);
            if (it == areas.end()) areas[name] = {r, r + 1, c, c + 1};
            else {
                it->second.rowEnd = std::max(it->second.rowEnd, r + 1);
                it->second.colStart = std::min(it->second.colStart, c);
                it->second.colEnd = std::max(it->second.colEnd, c + 1);
            }
        }
    }
    // Every area is one rectangle of its own cells, else the value is invalid (§7.3)
    for (const auto& [name, a] : areas) {
        int cells = 0;
        for (int r = 0; r < rows; ++r)
            for (int c = 0; c < cols; ++c) cells += grid[r][c] == name;
        bool filled = cells == (a.rowEnd - a.rowStart) * (a.colEnd - a.colStart);
        for (int r = a.rowStart; r < a.rowEnd && filled; ++r)
            for (int c = a.colStart; c < a.colEnd && filled; ++c) filled = grid[r][c] == name;
        if (!filled) {
            areas.clear();
            rows = cols = 0;
            return false;
        }
    }
    return true;
}

struct LineSpec {
    bool isAuto = true;
    int line = 0;        // 1-based, negative from the end; 0 when not a number
    int span = 0;        // > 0 for span N
    std::string name;
};

LineSpec parseLine(const std::string& text) {
    LineSpec s;
    auto parts = splitTop(text);
    if (parts.empty() || lower(parts[0]) == "auto") return s;
    bool span = false;
    for (const auto& p : parts) {
        std::string lp = lower(p);
        if (lp == "span") { span = true; continue; }
        int n = 0;
        bool isNum = !p.empty() && (std::isdigit(static_cast<unsigned char>(p[0])) || p[0] == '-' || p[0] == '+');
        if (isNum) {
            try { n = std::stoi(p); } catch (...) { isNum = false; }
        }
        if (isNum) {
            if (span) s.span = std::max(1, n);
            else s.line = n;
        } else {
            s.name = p;
        }
    }
    if (span && s.span == 0) s.span = 1;
    s.isAuto = !span && s.line == 0 && s.name.empty();
    if (span) s.line = 0;
    return s;
}

constexpr int kAutoLine = INT_MIN;  // no definite line: auto, or a span
constexpr int kMaxLine = 10000;     // lines past this are clamped (§7.9 allows a limit)
constexpr int kMaxSpan = 1000;

struct Item {
    LayoutBox* box;
    // 0-based tracks of the implicit grid; a start is -1 until auto placement sets it
    int rowStart = -1, rowSpan = 1, colStart = -1, colSpan = 1;
};

// The explicit lines of one axis with their names, those the areas give
// (name-start and name-end, §7.3.2) included
struct AxisLines {
    int explicitTracks = 0;
    std::vector<std::vector<std::string>> names;  // names[i]: line i (explicitTracks + 1 of them)
};

AxisLines axisLines(const TrackList& tracks, int explicitTracks, const std::map<std::string, Area>& areas,
                    bool rowsAxis) {
    AxisLines ax;
    ax.explicitTracks = explicitTracks;
    ax.names = tracks.names;
    ax.names.resize(static_cast<size_t>(explicitTracks) + 1);
    for (const auto& [name, a] : areas) {
        ax.names[static_cast<size_t>(rowsAxis ? a.rowStart : a.colStart)].push_back(name + "-start");
        ax.names[static_cast<size_t>(rowsAxis ? a.rowEnd : a.colEnd)].push_back(name + "-end");
    }
    return ax;
}

// The explicit lines called `name`, first to last
std::vector<int> linesNamed(const AxisLines& ax, const std::string& name) {
    std::vector<int> out;
    for (size_t i = 0; i < ax.names.size(); ++i)
        if (std::find(ax.names[i].begin(), ax.names[i].end(), name) != ax.names[i].end()) out.push_back(static_cast<int>(i));
    return out;
}

// The nth line called `name` (negative: counted from the end). Where the
// explicit grid has too few, every implicit line has the name (§8.3)
int nthLine(const AxisLines& ax, const std::string& name, int n) {
    const std::vector<int> lines = linesNamed(ax, name);
    const int count = static_cast<int>(lines.size());
    if (n > 0) return n <= count ? lines[static_cast<size_t>(n - 1)] : ax.explicitTracks + (n - count);
    return -n <= count ? lines[static_cast<size_t>(count + n)] : -(-n - count);
}

// span <name> <count>: the count-th line called `name` after `from` (before
// it for a start line); implicit lines on that side all have the name
int spanToNamed(const AxisLines& ax, const std::string& name, int count, int from, bool forward) {
    const std::vector<int> lines = linesNamed(ax, name);
    if (forward) {
        for (int l : lines)
            if (l > from && --count == 0) return l;
        return std::max(ax.explicitTracks, from) + count;
    }
    for (auto it = lines.rbegin(); it != lines.rend(); ++it)
        if (*it < from && --count == 0) return *it;
    return std::min(0, from) - count;
}

// The 0-based line a start or end value names (negative: before the
// explicit grid); kAutoLine for auto and spans (§8.3)
int definiteLine(const LineSpec& s, bool isStart, const AxisLines& ax) {
    if (s.isAuto || s.span > 0) return kAutoLine;
    int line;
    if (s.name.empty()) {
        line = s.line > 0 ? s.line - 1 : ax.explicitTracks + 1 + s.line;
    } else if (s.line != 0) {
        line = nthLine(ax, s.name, s.line);
    } else {
        // A name alone is its area's edge when there is one, else the first line of that name
        const std::vector<int> edge = linesNamed(ax, s.name + (isStart ? "-start" : "-end"));
        line = edge.empty() ? nthLine(ax, s.name, 1) : edge.front();
    }
    return std::clamp(line, -kMaxLine, kMaxLine);
}

// Resolves one axis of an item against the explicit grid: its first track
// (negative: before the explicit grid) and span; the start is kAutoLine
// when it is to be auto-placed (§8.3.1)
void resolveAxis(const LineSpec& start, const LineSpec& end, const AxisLines& ax, int& outStart, int& outSpan) {
    int a = definiteLine(start, true, ax), b = definiteLine(end, false, ax);
    if (a != kAutoLine && b != kAutoLine) {
        if (b < a) std::swap(a, b);
        if (a == b) b = a + 1;
    } else if (a != kAutoLine) {
        b = end.span > 0 && !end.name.empty() ? spanToNamed(ax, end.name, end.span, a, true)
                                              : a + std::clamp(end.span, 1, kMaxSpan);
    } else if (b != kAutoLine) {
        a = start.span > 0 && !start.name.empty() ? spanToNamed(ax, start.name, start.span, b, false)
                                                  : b - std::clamp(start.span, 1, kMaxSpan);
    } else {
        // Two spans: the end one is dropped; a span to a named line is 1
        const LineSpec& s = start.span > 0 ? start : end;
        outStart = kAutoLine;
        outSpan = s.span > 0 && s.name.empty() ? std::min(s.span, kMaxSpan) : 1;
        return;
    }
    a = std::clamp(a, -kMaxLine, kMaxLine - 1);
    b = std::clamp(b, a + 1, kMaxLine);
    outStart = a;
    outSpan = b - a;
}

// Occupied cells; the implicit grid grows on either axis as needed
struct Occupancy {
    std::vector<std::vector<bool>> rows;  // rows[major][minor]
    bool free(int major, int minor, int majorSpan, int minorSpan) const {
        for (int r = major; r < major + majorSpan && r < static_cast<int>(rows.size()); ++r)
            for (int c = minor; c < minor + minorSpan && c < static_cast<int>(rows[r].size()); ++c)
                if (rows[r][c]) return false;
        return true;
    }
    void mark(int major, int minor, int majorSpan, int minorSpan) {
        if (static_cast<int>(rows.size()) < major + majorSpan) rows.resize(static_cast<size_t>(major + majorSpan));
        for (int r = major; r < major + majorSpan; ++r) {
            if (static_cast<int>(rows[r].size()) < minor + minorSpan) rows[r].resize(static_cast<size_t>(minor + minorSpan), false);
            for (int c = minor; c < minor + minorSpan; ++c) rows[r][c] = true;
        }
    }
};

// Auto placement (CSS Grid §8.5) along rows or columns. Dense packing looks
// for a hole from the start for every item; sparse never goes back
void placeItems(std::vector<Item>& items, bool columnFlow, bool dense, int& rowCount, int& colCount) {
    auto majorStart = [&](Item& it) -> int& { return columnFlow ? it.colStart : it.rowStart; };
    auto minorStart = [&](Item& it) -> int& { return columnFlow ? it.rowStart : it.colStart; };
    auto majorSpan = [&](Item& it) { return columnFlow ? it.colSpan : it.rowSpan; };
    auto minorSpan = [&](Item& it) { return columnFlow ? it.rowSpan : it.colSpan; };
    Occupancy occ;

    // 1. Fully placed items
    for (Item& it : items)
        if (majorStart(it) >= 0 && minorStart(it) >= 0) occ.mark(majorStart(it), minorStart(it), majorSpan(it), minorSpan(it));

    // 2. Items locked to a major track (row in row flow); sparse: after the
    // ones this step put there before
    std::map<int, int> after;
    for (Item& it : items) {
        if (majorStart(it) < 0 || minorStart(it) >= 0) continue;
        int m = dense ? 0 : after[majorStart(it)];
        while (!occ.free(majorStart(it), m, majorSpan(it), minorSpan(it))) ++m;
        minorStart(it) = m;
        after[majorStart(it)] = m + minorSpan(it);
        occ.mark(majorStart(it), m, majorSpan(it), minorSpan(it));
    }

    // 3. The minor axis is as wide as the explicit grid and every item needs
    int minorCount = std::max(1, columnFlow ? rowCount : colCount);
    for (Item& it : items) minorCount = std::max(minorCount, std::max(0, minorStart(it)) + minorSpan(it));

    // 4. The rest, with a cursor
    int curMajor = 0, curMinor = 0;
    for (Item& it : items) {
        if (majorStart(it) >= 0) continue;
        const int ms = majorSpan(it), ns = minorSpan(it);
        if (dense) curMajor = curMinor = 0;
        if (minorStart(it) >= 0) {
            // Locked to a minor track: advance the major axis until it fits
            if (minorStart(it) < curMinor) curMajor++;
            curMinor = minorStart(it);
            while (!occ.free(curMajor, curMinor, ms, ns)) curMajor++;
        } else {
            while (curMinor + ns > minorCount || !occ.free(curMajor, curMinor, ms, ns)) {
                if (++curMinor + ns > minorCount) {
                    curMajor++;
                    curMinor = 0;
                }
            }
            minorStart(it) = curMinor;
        }
        majorStart(it) = curMajor;
        occ.mark(curMajor, curMinor, ms, ns);
    }

    int majorCount = columnFlow ? colCount : rowCount;
    for (Item& it : items) majorCount = std::max(majorCount, majorStart(it) + majorSpan(it));
    if (columnFlow) { colCount = majorCount; rowCount = minorCount; }
    else { rowCount = majorCount; colCount = minorCount; }
}

// Offsets of each line along an axis, with content alignment
// (0 start/normal, 1 end, 2 center, 3 space-between, 4 space-around, 5 space-evenly)
std::vector<float> trackOffsets(const std::vector<float>& sizes, const std::vector<GridTrack>& tracks, float gap,
                                float available, int align) {
    size_t n = sizes.size();
    int open = 0;
    float total = 0;
    for (size_t i = 0; i < n; ++i) {
        total += sizes[i];
        if (!tracks[i].collapsed) open++;
    }
    total += gap * static_cast<float>(std::max(0, open - 1));
    float free = available >= 0 ? available - total : 0;
    if (free < 0 && align > 2) free = 0;  // distributed alignment falls back to start; end and center overflow
    float start = 0, between = 0;
    switch (align) {
        case 1: start = free; break;
        case 2: start = free / 2; break;
        case 3: between = open > 1 ? free / static_cast<float>(open - 1) : 0; break;
        case 4: between = open > 0 ? free / static_cast<float>(open) : 0; start = between / 2; break;
        case 5: between = free / static_cast<float>(open + 1); start = between; break;
        default: break;
    }
    std::vector<float> lines(n + 1, 0);
    float pos = start;
    bool first = true;
    for (size_t i = 0; i < n; ++i) {
        if (!tracks[i].collapsed) {
            if (!first) pos += gap + between;
            first = false;
        }
        lines[i] = pos;
        pos += sizes[i];
    }
    lines[n] = pos;
    return lines;
}

// From the start of track `from` to the end of track `to - 1` (the gaps
// between them included, not the one after)
float areaSize(const std::vector<float>& lines, const std::vector<float>& sizes, int from, int to) {
    if (to <= from) return 0;
    return lines[static_cast<size_t>(to - 1)] + sizes[static_cast<size_t>(to - 1)] - lines[static_cast<size_t>(from)];
}

struct GridSetup {
    TrackList cols, rows;
    std::vector<Track> autoCols, autoRows;
    std::map<std::string, Area> areas;
    AxisLines colNames, rowNames;
    std::vector<Item> items;
    int explicitCols = 0, explicitRows = 0;
    int colsBefore = 0, rowsBefore = 0;  // implicit tracks before the explicit grid
    int colCount = 0, rowCount = 0;
    std::vector<Track> colDefs, rowDefs;  // each track's sizing functions as written
    std::vector<GridTrack> colTracks, rowTracks;
};

std::vector<Track> autoTrackList(const std::string& text, float fontSize) {
    TrackList l = parseTrackList(text, fontSize);
    if (l.tracks.empty()) l.tracks.push_back(Track());
    return l.tracks;
}

bool inFlowItem(const LayoutBox& child) {
    return child.type != LayoutType::None && child.positionType != 2 && child.positionType != 3;
}

bool hasPercentage(const Track& t) {
    auto percent = [](const TrackSize& s) {
        return (s.kind == TrackSize::Length || s.kind == TrackSize::FitContent) && s.length.isPercent();
    };
    return percent(t.min) || percent(t.max);
}

// Parses the container, places its items and lists the tracks. Row
// repetitions of a container without a definite height fill rowRepeatSpace:
// its max-height, or with rowRepeatAtLeast its min-height
void setupGrid(LayoutBox& box, float availableWidth, float availableHeight, GridSetup& g, float rowRepeatSpace = -1,
               bool rowRepeatAtLeast = false) {
    float fs = box.fontSize;
    g.cols = parseTrackList(box.gridTemplateColumns, fs);
    g.rows = parseTrackList(box.gridTemplateRows, fs);
    expandAutoRepeat(g.cols, availableWidth, box.columnGap);
    if (availableHeight >= 0) expandAutoRepeat(g.rows, availableHeight, box.rowGap);
    else expandAutoRepeat(g.rows, rowRepeatSpace, box.rowGap, rowRepeatAtLeast);
    g.autoCols = autoTrackList(box.gridAutoColumns, fs);
    g.autoRows = autoTrackList(box.gridAutoRows, fs);
    int areaRows = 0, areaCols = 0;
    if (!box.gridTemplateAreas.empty() && lower(box.gridTemplateAreas) != "none")
        parseAreas(box.gridTemplateAreas, g.areas, areaRows, areaCols);
    g.explicitCols = std::max(static_cast<int>(g.cols.tracks.size()), areaCols);
    g.explicitRows = std::max(static_cast<int>(g.rows.tracks.size()), areaRows);
    g.colNames = axisLines(g.cols, g.explicitCols, g.areas, false);
    g.rowNames = axisLines(g.rows, g.explicitRows, g.areas, true);

    std::vector<LayoutBox*> boxes;
    for (auto& child : box.children)
        if (inFlowItem(child)) boxes.push_back(&child);
    std::stable_sort(boxes.begin(), boxes.end(), [](const LayoutBox* a, const LayoutBox* b) { return a->order < b->order; });
    for (LayoutBox* child : boxes) {
        Item it{child};
        resolveAxis(parseLine(child->gridColumnStart), parseLine(child->gridColumnEnd), g.colNames, it.colStart,
                    it.colSpan);
        resolveAxis(parseLine(child->gridRowStart), parseLine(child->gridRowEnd), g.rowNames, it.rowStart, it.rowSpan);
        g.items.push_back(it);
    }

    // Items placed before the first explicit line add implicit tracks there
    // (§7.5): tracks are numbered from the first of those from here on
    for (const Item& it : g.items) {
        if (it.colStart != kAutoLine) g.colsBefore = std::max(g.colsBefore, -it.colStart);
        if (it.rowStart != kAutoLine) g.rowsBefore = std::max(g.rowsBefore, -it.rowStart);
    }
    g.colCount = g.colsBefore + g.explicitCols;
    g.rowCount = g.rowsBefore + g.explicitRows;
    for (Item& it : g.items) {
        it.colStart = it.colStart == kAutoLine ? -1 : it.colStart + g.colsBefore;
        it.rowStart = it.rowStart == kAutoLine ? -1 : it.rowStart + g.rowsBefore;
        if (it.colStart >= 0) g.colCount = std::max(g.colCount, it.colStart + it.colSpan);
        if (it.rowStart >= 0) g.rowCount = std::max(g.rowCount, it.rowStart + it.rowSpan);
    }
    placeItems(g.items, box.gridAutoFlowColumn, box.gridAutoFlowDense, g.rowCount, g.colCount);

    // Tracks the template does not size take grid-auto-rows/-columns in
    // turn: forwards after the template's last track, backwards before its
    // first (§7.6)
    auto trackAt = [](const TrackList& list, int before, const std::vector<Track>& autos, int i) {
        const int count = static_cast<int>(autos.size());
        const int k = i - before;
        if (k < 0) return autos[static_cast<size_t>((count - (-k) % count) % count)];
        if (k < static_cast<int>(list.tracks.size())) return list.tracks[static_cast<size_t>(k)];
        return autos[static_cast<size_t>((k - static_cast<int>(list.tracks.size())) % count)];
    };
    for (int i = 0; i < g.colCount; ++i) {
        g.colDefs.push_back(trackAt(g.cols, g.colsBefore, g.autoCols, i));
        g.colTracks.push_back(resolveTrack(g.colDefs.back(), availableWidth));
    }
    for (int i = 0; i < g.rowCount; ++i) {
        g.rowDefs.push_back(trackAt(g.rows, g.rowsBefore, g.autoRows, i));
        g.rowTracks.push_back(resolveTrack(g.rowDefs.back(), availableHeight));
    }

    // The tracks of an auto-fit repetition that no item is in collapse (§7.2.3.2)
    auto collapse = [&](const TrackList& list, int before, std::vector<GridTrack>& tracks, bool cols) {
        if (list.autoAt < 0 || !list.autoFit) return;
        std::vector<bool> used(tracks.size(), false);
        for (const Item& it : g.items) {
            const int s = cols ? it.colStart : it.rowStart, n = cols ? it.colSpan : it.rowSpan;
            for (int i = std::max(0, s); i < s + n && i < static_cast<int>(used.size()); ++i)
                used[static_cast<size_t>(i)] = true;
        }
        const int from = before + list.autoAt;
        for (int i = from; i < from + list.autoCount && i < static_cast<int>(tracks.size()); ++i)
            if (!used[static_cast<size_t>(i)]) tracks[static_cast<size_t>(i)].collapsed = true;
    };
    collapse(g.cols, g.colsBefore, g.colTracks, true);
    collapse(g.rows, g.rowsBefore, g.rowTracks, false);
}

int alignOf(const LayoutBox& item, int containerValue) {
    return item.alignSelf >= 0 ? item.alignSelf : containerValue;
}
int justifyOf(const LayoutBox& item, int containerValue) {
    return item.justifySelf >= 0 ? item.justifySelf : containerValue;
}

bool definite(const LayoutLength& l) { return l.isSet() && !l.isAuto(); }
float edgesH(const LayoutBox& b) { return b.paddingLeft + b.paddingRight + b.borderLeft + b.borderRight; }
float edgesV(const LayoutBox& b) { return b.paddingTop + b.paddingBottom + b.borderTop + b.borderBottom; }

// Margins with auto ones as 0, until they get their share of the free space
struct Margins {
    float top, right, bottom, left;
    explicit Margins(const LayoutBox& b)
        : top(b.marginTopAuto ? 0 : b.marginTop), right(b.marginRightAuto ? 0 : b.marginRight),
          bottom(b.marginBottomAuto ? 0 : b.marginBottom), left(b.marginLeftAuto ? 0 : b.marginLeft) {}
};

// What the items add to the columns
std::vector<GridContribution> columnContributions(const std::vector<Item>& items) {
    std::vector<GridContribution> out;
    for (const Item& it : items) {
        const LayoutBox& c = *it.box;
        const Margins m(c);
        GridContribution k;
        k.start = it.colStart;
        k.span = it.colSpan;
        intrinsicWidths(c, k.minContent, k.maxContent);
        k.minContent += m.left + m.right;
        k.maxContent += m.left + m.right;
        k.empty = edgesH(c) + m.left + m.right;
        // A width decides by itself; otherwise min-width does, and auto is
        // the content's minimum unless the item scrolls (§6.6)
        float v;
        if (definite(c.cssWidth) && !c.cssWidth.isPercent()) {
            k.automatic = false;
            k.minimum = k.minContent;
        } else if (definite(c.cssMinWidth) && usedWidth(c, c.cssMinWidth, 0, v)) {
            k.automatic = false;
            k.minimum = v + m.left + m.right;
        } else if (isScrollContainer(c)) {
            k.automatic = false;
            k.minimum = k.empty;
        }
        out.push_back(k);
    }
    return out;
}

// The item's border-box width in an area `areaWidth` wide (§6.2, §11)
float itemWidth(const LayoutBox& c, float areaWidth, int justify) {
    const Margins m(c);
    const float room = areaWidth - m.left - m.right;
    float width, limit;
    if (usedWidth(c, c.cssWidth, areaWidth, width)) {
        // (set, or a sizing keyword)
    } else if (float h; c.aspectRatio > 0 && !c.cssHeight.isPercent() && usedHeight(c, c.cssHeight, -1, h)) {
        width = c.boxSizing == 1 ? h * c.aspectRatio : (h - edgesV(c)) * c.aspectRatio + edgesH(c);
    } else if (justify == 0 && !c.marginLeftAuto && !c.marginRightAuto) {
        width = room;
    } else {
        float cmin, cmax;
        contentWidths(c, cmin, cmax);
        width = std::min(cmax, std::max(cmin, room));
    }
    if (usedWidth(c, c.cssMaxWidth, areaWidth, limit)) width = std::min(width, limit);
    if (usedWidth(c, c.cssMinWidth, areaWidth, limit)) width = std::max(width, limit);
    if (c.type == LayoutType::Table) width = std::max(width, tableMinWidth(c));
    return std::max(width, edgesH(c));
}

// Lays an item out at the width of its area; its height is its content's,
// or its own when that needs no area (nor do its limits)
void layoutItem(LayoutBox& c, float areaWidth, int justify) {
    if (c.isImage) {
        imageSize(c, areaWidth, c.width, c.height);
        return;
    }
    const LayoutLength height = c.cssHeight, minHeight = c.cssMinHeight, maxHeight = c.cssMaxHeight;
    const float width = itemWidth(c, areaWidth, justify);
    for (LayoutLength* length : {&c.cssHeight, &c.cssMinHeight, &c.cssMaxHeight})
        if (length->isPercent()) *length = LayoutLength::none();
    layoutBoxAtWidth(c, width);
    c.cssHeight = height;
    c.cssMinHeight = minHeight;
    c.cssMaxHeight = maxHeight;
}

// An item that keeps its own height, within limits that are percentages of
// its area's height: laid out again when they change it
void limitItemHeight(LayoutBox& c, float areaWidth, float areaHeight) {
    const LayoutLength minHeight = c.cssMinHeight, maxHeight = c.cssMaxHeight;
    if (!minHeight.isPercent() && !maxHeight.isPercent()) return;
    float height = c.height, limit;
    if (usedHeight(c, maxHeight, areaHeight, limit)) height = std::min(height, limit);
    if (usedHeight(c, minHeight, areaHeight, limit)) height = std::max(height, limit);
    if (std::fabs(height - c.height) < 0.01f) return;
    for (LayoutLength* length : {&c.cssMinHeight, &c.cssMaxHeight})
        if (length->isPercent()) *length = LayoutLength::px(std::max(0.0f, length->resolve(areaHeight, c.fontSize, 0, 0)));
    if (c.isImage) {
        imageSize(c, areaWidth, c.width, c.height);
    } else {
        // (not as it was laid out without them, nor kept as if it were)
        c.laidPass = 0;
        layoutBoxAtWidth(c, c.width);
        c.laidPass = 0;
    }
    c.cssMinHeight = minHeight;
    c.cssMaxHeight = maxHeight;
}

// Gives an item its height in its area
void fitItemHeight(LayoutBox& c, float areaWidth, float areaHeight, int align) {
    const Margins m(c);
    float height = c.height, limit;
    if (c.cssHeight.isPercent()) {
        usedHeight(c, c.cssHeight, areaHeight, height);
        height += c.captionTop + c.captionBottom;  // (a table's height is its grid's)
        if (c.isImage && !definite(c.cssWidth) && !c.noNaturalRatio && c.naturalWidth > 0 && c.naturalHeight > 0)
            c.width = (height - edgesV(c)) * c.naturalWidth / c.naturalHeight + edgesH(c);
    } else if (align == 0 && !definite(c.cssHeight) && !c.marginTopAuto && !c.marginBottomAuto && !c.isImage &&
               c.aspectRatio <= 0) {
        // (a box with a ratio keeps it: normal is start for those, §6.2)
        height = areaHeight - m.top - m.bottom;
    } else {
        limitItemHeight(c, areaWidth, areaHeight);
        return;
    }
    if (usedHeight(c, c.cssMaxHeight, areaHeight, limit)) height = std::min(height, limit);
    if (usedHeight(c, c.cssMinHeight, areaHeight, limit)) height = std::max(height, limit);
    height = std::max(height, edgesV(c));
    // It is definite for the item's content: lay that out again where it shows
    if (!c.isImage && std::fabs(height - c.height) > 0.5f && usesDefiniteHeight(c)) layoutBoxAtSize(c, c.width, height);
    setUsedHeight(c, height);
}

// Auto margins take the free space of the area, else the alignment does
// (§10.2): the margin before the item, with its offset
float placeInArea(float free, bool autoBefore, bool autoAfter, int align, float& before, float& after) {
    if (autoBefore || autoAfter) {
        const float share = std::max(0.0f, free) / static_cast<float>(autoBefore + autoAfter);
        if (autoBefore) before += share;
        if (autoAfter) after += share;
        return before;
    }
    return before + (align == 2 ? free : align == 3 ? free / 2 : 0);
}

} // namespace

void gridIntrinsicWidths(const LayoutBox& constBox, float& minW, float& maxW) {
    LayoutBox& box = const_cast<LayoutBox&>(constBox);  // placement reads children only
    GridSetup g;
    setupGrid(box, -1, -1, g);
    const std::vector<GridContribution> items = columnContributions(g.items);
    auto sum = [&](GridSpace::Constraint constraint) {
        GridSpace space;
        space.gap = box.columnGap;
        space.constraint = constraint;
        int open = 0;
        for (const GridTrack& t : g.colTracks) open += !t.collapsed;
        float s = box.columnGap * static_cast<float>(std::max(0, open - 1));
        for (float v : sizeGridTracks(g.colTracks, items, space)) s += v;
        return s;
    };
    minW = sum(GridSpace::Constraint::MinContent);
    maxW = std::max(minW, sum(GridSpace::Constraint::MaxContent));
}

float layoutGrid(LayoutBox& box, float contentWidth, float contentX, float contentY) {
    // The container's content height when definite, and its limits
    const float edges = edgesV(box);
    auto innerHeight = [&](const LayoutLength& l, float fallback) {
        float h;
        return !l.isPercent() && usedHeight(box, l, -1, h) ? std::max(0.0f, h - edges) : fallback;
    };
    const float minHeight = innerHeight(box.cssMinHeight, 0), maxHeight = innerHeight(box.cssMaxHeight, -1);
    float height = -1;
    if (definite(box.cssHeight) || (box.aspectRatio > 0 && box.height > edges)) {
        height = std::max(0.0f, box.height - edges);
        if (maxHeight >= 0) height = std::min(height, maxHeight);
        height = std::max(height, minHeight);
    }

    GridSetup g;
    setupGrid(box, contentWidth, height, g, maxHeight >= 0 ? maxHeight : minHeight > 0 ? minHeight : -1, maxHeight < 0);

    GridSpace columns;
    columns.available = contentWidth;
    columns.gap = box.columnGap;
    columns.stretch = box.justifyContent == 0;
    const std::vector<float> colSizes = sizeGridTracks(g.colTracks, columnContributions(g.items), columns);
    const std::vector<float> colLines = trackOffsets(colSizes, g.colTracks, box.columnGap, contentWidth, box.justifyContent);

    // Each item at its area's width, then rows from their heights
    std::vector<GridContribution> heights;
    std::vector<float> areaWidths;
    for (Item& it : g.items) {
        LayoutBox& c = *it.box;
        const int last = std::min<int>(it.colStart + it.colSpan, static_cast<int>(colSizes.size()));
        const float aw = std::max(0.0f, areaSize(colLines, colSizes, it.colStart, last));
        areaWidths.push_back(aw);
        layoutItem(c, aw, justifyOf(c, box.justifyItems));
        const Margins m(c);
        GridContribution k;
        k.start = it.rowStart;
        k.span = it.rowSpan;
        k.minContent = k.maxContent = c.height + m.top + m.bottom;
        k.empty = edgesV(c) + m.top + m.bottom;
        float v;
        if (definite(c.cssHeight) && !c.cssHeight.isPercent()) {
            k.automatic = false;
            k.minimum = k.minContent;
        } else if (!c.cssMinHeight.isPercent() && usedHeight(c, c.cssMinHeight, -1, v)) {
            k.automatic = false;
            k.minimum = v + m.top + m.bottom;
        } else if (isScrollContainer(c)) {
            k.automatic = false;
            k.minimum = k.empty;
        }
        heights.push_back(k);
    }
    GridSpace rows;
    rows.available = height;
    rows.minimum = minHeight;
    rows.maximum = maxHeight;
    rows.gap = box.rowGap;
    rows.stretch = box.alignContent == 0;
    std::vector<float> rowSizes = sizeGridTracks(g.rowTracks, heights, rows);
    // Percentage rows of a container whose height comes from its rows are
    // auto while that height is found, then are percentages of it (§7.2.1)
    float contentHeight = -1;
    if (height < 0 && std::any_of(g.rowDefs.begin(), g.rowDefs.end(), hasPercentage)) {
        contentHeight = trackOffsets(rowSizes, g.rowTracks, box.rowGap, -1, 0).back();
        if (maxHeight >= 0) contentHeight = std::min(contentHeight, maxHeight);
        contentHeight = std::max(contentHeight, minHeight);
        for (size_t i = 0; i < g.rowTracks.size(); ++i) {
            const bool collapsed = g.rowTracks[i].collapsed;
            g.rowTracks[i] = resolveTrack(g.rowDefs[i], contentHeight);
            g.rowTracks[i].collapsed = collapsed;
        }
        rows.available = contentHeight;
        rowSizes = sizeGridTracks(g.rowTracks, heights, rows);
    }
    // align-content: 0 normal, 1 start, 2 end, 3 center, 4 space-between,
    // 5 space-around, 6 space-evenly (trackOffsets numbers them from start)
    static const int kRowAlign[] = {0, 0, 1, 2, 3, 4, 5};
    const int rowAlign = box.alignContent >= 0 && box.alignContent <= 6 ? kRowAlign[box.alignContent] : 0;
    float alignHeight = contentHeight >= 0 ? contentHeight : height;
    if (alignHeight < 0 && minHeight > 0) {
        const std::vector<float> packed = trackOffsets(rowSizes, g.rowTracks, box.rowGap, -1, 0);
        alignHeight = std::max(minHeight, packed.back());
    }
    const std::vector<float> rowLines = trackOffsets(rowSizes, g.rowTracks, box.rowGap, alignHeight, rowAlign);

    // The used track sizes, for getComputedStyle (CSS Grid 1 §7.2.5)
    {
        auto tracks = std::make_shared<Zepra::WebCore::GridTracks>();
        auto axis = [](Zepra::WebCore::GridTracks::Axis& to, const std::vector<float>& sizes, const TrackList& list, int before) {
            to.sizes = sizes;
            if (std::all_of(list.names.begin(), list.names.end(), [](const auto& names) { return names.empty(); })) return;
            to.names.resize(sizes.size() + 1);
            for (size_t i = 0; i < list.names.size() && i + before < to.names.size(); i++) to.names[i + before] = list.names[i];
        };
        axis(tracks->columns, colSizes, g.cols, g.colsBefore);
        axis(tracks->rows, rowSizes, g.rows, g.rowsBefore);
        box.gridTracks = std::move(tracks);
    }

    // Place and align each item in its area. Columns run from the right
    // edge when the container is right to left: the inline-start margin and
    // the start of the area are then the right ones
    const bool rtl = box.rtl;
    for (size_t k = 0; k < g.items.size(); ++k) {
        Item& it = g.items[k];
        LayoutBox& c = *it.box;
        const int lastRow = std::min<int>(it.rowStart + it.rowSpan, static_cast<int>(rowSizes.size()));
        const float ah = std::max(0.0f, areaSize(rowLines, rowSizes, it.rowStart, lastRow));
        const float aw = areaWidths[k];
        const int align = alignOf(c, box.alignItems), justify = justifyOf(c, box.justifyItems);
        Margins m(c);
        fitItemHeight(c, aw, ah, align);

        const float y = placeInArea(ah - c.height - m.top - m.bottom, c.marginTopAuto, c.marginBottomAuto, align, m.top,
                                    m.bottom);
        float& inlineStart = rtl ? m.right : m.left;
        float& inlineEnd = rtl ? m.left : m.right;
        const float x = placeInArea(aw - c.width - m.left - m.right, rtl ? c.marginRightAuto : c.marginLeftAuto,
                                    rtl ? c.marginLeftAuto : c.marginRightAuto, justify, inlineStart, inlineEnd);
        c.marginTop = m.top; c.marginRight = m.right; c.marginBottom = m.bottom; c.marginLeft = m.left;
        const float fromStart = colLines[static_cast<size_t>(it.colStart)] + x;
        c.x = rtl ? contentX + contentWidth - fromStart - c.width : contentX + fromStart;
        c.y = contentY + rowLines[static_cast<size_t>(it.rowStart)] + y;
    }

    // The container's baseline: its first row's first item (Grid 2 §10.6)
    const Item* first = nullptr;
    for (const Item& it : g.items) {
        if (!first || it.rowStart < first->rowStart ||
            (it.rowStart == first->rowStart && it.colStart < first->colStart))
            first = &it;
    }
    if (first) takeItemBaseline(box, *first->box);

    // Absolutely positioned children: the grid area their placement names
    // is their containing block, each auto edge being the container's
    // padding edge (§9.1), when the container is the one that holds them.
    // They take no part in placement or track sizing, and a line the grid
    // does not have is auto. Without insets they are aligned in that area,
    // or in the content box (§9.2), once their size is known
    // (gridStaticPosition); what is noted here is its start
    const bool holds = isAbsoluteContainer(box);
    const float nan = std::numeric_limits<float>::quiet_NaN();
    auto areaEdges = [&](const LayoutBox& c, bool rowsAxis, float& start, float& end) {
        const AxisLines& names = rowsAxis ? g.rowNames : g.colNames;
        const std::vector<float>& lines = rowsAxis ? rowLines : colLines;
        const std::vector<float>& sizes = rowsAxis ? rowSizes : colSizes;
        const int before = rowsAxis ? g.rowsBefore : g.colsBefore, count = static_cast<int>(sizes.size());
        const LineSpec from = parseLine(rowsAxis ? c.gridRowStart : c.gridColumnStart);
        const LineSpec to = parseLine(rowsAxis ? c.gridRowEnd : c.gridColumnEnd);
        int a = definiteLine(from, true, names), b = definiteLine(to, false, names);
        // A span counts from the other line when that is one; alone it is auto
        if (a != kAutoLine && b == kAutoLine && to.span > 0)
            b = to.name.empty() ? a + std::min(to.span, kMaxSpan) : spanToNamed(names, to.name, to.span, a, true);
        else if (b != kAutoLine && a == kAutoLine && from.span > 0)
            a = from.name.empty() ? b - std::min(from.span, kMaxSpan) : spanToNamed(names, from.name, from.span, b, false);
        auto inGrid = [&](int& line) {
            if (line == kAutoLine) return;
            line += before;
            if (line < 0 || line > count) line = kAutoLine;
        };
        inGrid(a);
        inGrid(b);
        if (a != kAutoLine && b != kAutoLine) {
            if (b < a) std::swap(a, b);
            if (a == b) b = kAutoLine;  // (the end line is the one dropped)
        }
        // A start line is where its track begins, an end line where the
        // track before it ends: neither takes the gutter between
        start = a == kAutoLine ? nan : lines[static_cast<size_t>(a)];
        end = b == kAutoLine ? nan : b == 0 ? lines[0] : lines[static_cast<size_t>(b - 1)] + sizes[static_cast<size_t>(b - 1)];
    };
    for (LayoutBox& c : box.children) {
        if (c.type == LayoutType::None || (c.positionType != 2 && c.positionType != 3)) continue;
        float left = nan, right = nan, top = nan, bottom = nan;
        if (holds && c.positionType == 2) {
            areaEdges(c, false, left, right);
            areaEdges(c, true, top, bottom);
        }
        if (rtl) {
            const float l = contentWidth - right, r = contentWidth - left;  // (NaN stays NaN)
            left = l;
            right = r;
        }
        c.gridAreaSet = !(std::isnan(left) && std::isnan(right) && std::isnan(top) && std::isnan(bottom));
        c.gridAreaLeft = contentX + left;
        c.gridAreaRight = contentX + right;
        c.gridAreaTop = contentY + top;
        c.gridAreaBottom = contentY + bottom;
        c.staticX = std::isnan(left) ? contentX : c.gridAreaLeft;
        c.staticY = std::isnan(top) ? contentY : c.gridAreaTop;
    }

    if (contentHeight >= 0) return contentY + contentHeight;
    return contentY + (rowLines.empty() ? 0 : rowLines.back());
}

void gridAbsoluteArea(const LayoutBox& child, float gridX, float gridY, float& x, float& y, float& width,
                      float& height) {
    if (!child.gridAreaSet) return;
    const float right = std::isnan(child.gridAreaRight) ? x + width : gridX + child.gridAreaRight;
    const float bottom = std::isnan(child.gridAreaBottom) ? y + height : gridY + child.gridAreaBottom;
    if (!std::isnan(child.gridAreaLeft)) x = gridX + child.gridAreaLeft;
    if (!std::isnan(child.gridAreaTop)) y = gridY + child.gridAreaTop;
    width = std::max(0.0f, right - x);
    height = std::max(0.0f, bottom - y);
}

} // namespace ZepraBrowser
