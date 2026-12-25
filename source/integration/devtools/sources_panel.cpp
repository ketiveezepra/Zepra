// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file sources_panel.cpp
 * @brief DevTools "Sources": the scripts the page ran and its document, with
 *        breakpoints in the line-number gutter. While a script is paused, a
 *        pane on the right has the step buttons, the call stack and the
 *        variables of the selected frame.
 */

#include "devtools_panel.hpp"
#include "panel_internal.hpp"

#include "scripting/script_context.hpp"

#include <algorithm>
#include <cmath>

namespace ZepraBrowser::DevTools {

using Zepra::Debug::Debugger;
using Zepra::Debug::StepMode;

namespace {

constexpr uint32_t kLinkLine   = 0x3A3118;   // the line a source link points at
constexpr uint32_t kPausedLine = 0x5A4A12;   // the line the paused script is at
constexpr uint32_t kCallerLine = 0x24402C;   // the call another selected frame waits for
constexpr uint32_t kBreakpoint = 0x2F7FE0;

struct StepButton { StepMode mode; const char* label; const char* key; };
constexpr StepButton kStepButtons[] = {
    {StepMode::Continue, "Resume", "F8"},
    {StepMode::StepOver, "Over", "F10"},
    {StepMode::StepInto, "Into", "F11"},
    {StepMode::StepOut, "Out", "Shift+F11"},
};

const char* reasonText(Debugger::Reason reason) {
    switch (reason) {
        case Debugger::Reason::Breakpoint: return "Paused on a breakpoint";
        case Debugger::Reason::DebuggerStatement: return "Paused on a debugger statement";
        case Debugger::Reason::Step: return "Paused after a step";
    }
    return "Paused";
}

std::string placeText(const std::string& file, uint32_t line) {
    return typedText(sourceDisplayName(file), 60) + ":" + std::to_string(line);
}

} // namespace

void DevToolsPanel::openSource(const std::string& url, uint32_t line) {
    tab_ = PanelTab::Sources;
    sourceUrl_ = url;
    sourceLine_ = line;
    sourceScrollToLine_ = true;
    blurConsole();
}

void DevToolsPanel::pauseStarted(Zepra::WebCore::ScriptContext& script, Debugger::Reason reason) {
    if (!script.debugger()) return;
    pausedScript_ = &script;
    pause_.start(*script.debugger(), reason);
    debugScroll_ = 0;
    menuOpen_ = false;
    tab_ = PanelTab::Sources;
    blurInputs();
    showPausedLine();
}

void DevToolsPanel::pauseEnded() {
    pausedScript_ = nullptr;
    pause_.clear();
    sourceLine_ = 0;   // it is not there any more
}

void DevToolsPanel::showPausedLine() {
    if (pause_.selected() >= pause_.frames().size()) return;
    const PauseView::Frame& frame = pause_.frames()[pause_.selected()];
    const float top = (frame.line - 1) * kLineH - sourceScroll_;
    const bool inView = sourceUrl_ == frame.file && top >= 0 && top + 2 * kLineH < sourceView_.h - 22;
    sourceUrl_ = frame.file;
    sourceLine_ = frame.line;
    sourceScrollToLine_ = !inView;
}

void DevToolsPanel::onSourcesClick(float x, float y, const Page& page) {
    if (sourceList_.contains(x, y)) {
        for (const auto& [r, name] : sourceListHits_) {
            if (!r.contains(x, y)) continue;
            sourceUrl_ = name;
            sourceLine_ = 0;
            sourceScroll_ = 0;
        }
        return;
    }
    if (debugPane_.contains(x, y)) {
        if (pausedOn(page)) {
            for (const auto& [r, mode] : stepButtons_) {
                if (!r.contains(x, y)) continue;
                if (debuggerHost_.resume) debuggerHost_.resume(mode);
                return;
            }
        }
        for (const DebugHit& hit : debugHits_) {
            if (!hit.r.contains(x, y)) continue;
            switch (hit.kind) {
                case DebugHit::Kind::Frame:
                    if (!pausedOn(page)) return;
                    pause_.select(*pausedScript_->debugger(), hit.index);
                    showPausedLine();
                    return;
                case DebugHit::Kind::Row: {
                    if (!pausedOn(page)) return;
                    const auto rows = pause_.rows();
                    if (hit.index < rows.size() && rows[hit.index].expandable)
                        pause_.toggle(*pausedScript_->debugger(), rows[hit.index].path);
                    return;
                }
                case DebugHit::Kind::Breakpoint: {
                    const DebugHit at = hit;   // openSource leaves the hits, the next draw replaces them
                    openSource(at.file, at.line);
                    return;
                }
                case DebugHit::Kind::RemoveBreakpoint: {
                    const DebugHit at = hit;
                    breakpoints_.remove(at.file, at.line);
                    if (debuggerHost_.breakpoint) debuggerHost_.breakpoint(at.file, at.line, false);
                    return;
                }
            }
        }
        return;
    }
    // A line number: sets a breakpoint there, or on the next line with code; or removes it
    const float top = sourceView_.y + 22 + 2;
    if (!sourceText_ || !sourceView_.contains(x, y) || y < top || x >= sourceView_.x + gutterW_) return;
    uint32_t line = 1 + (uint32_t)std::floor((y - top + sourceScroll_) / kLineH);
    if (line > sourceLineStarts_.size()) return;
    const bool set = !breakpoints_.has(sourceUrl_, line);
    if (set) {
        if (breakableText_ != sourceText_) {
            breakableText_ = sourceText_;
            breakable_ = breakableLinesOf(*sourceText_);
        }
        line = breakpointLine(breakable_, line);
        if (line == 0) return;
        breakpoints_.set(sourceUrl_, line);
    } else {
        breakpoints_.remove(sourceUrl_, line);
    }
    if (debuggerHost_.breakpoint) debuggerHost_.breakpoint(sourceUrl_, line, set);
}

void DevToolsPanel::drawDebugPane(const Painter& p, const Page& page, const Rect& area, float mouseX, float mouseY) {
    p.rect(area.x, area.y, area.w, area.h, kBgAlt, 255);
    p.rect(area.x, area.y, 1, area.h, kBorder, 255);
    stepButtons_.clear();
    debugHits_.clear();
    const bool paused = pausedOn(page);
    float headH = 0;
    if (paused) {
        headH = 48;
        p.rect(area.x + 1, area.y, area.w - 1, headH, kToolbar, 255);
        p.rect(area.x + 1, area.y + headH - 1, area.w - 1, 1, kBorder, 255);
        float bx = area.x + 8;
        std::string hint = reasonText(pause_.reason());
        for (const StepButton& button : kStepButtons) {
            Rect r{bx, area.y + 4, p.textWidth(button.label, kSmallFont) + 16, 20};
            const bool over = r.contains(mouseX, mouseY);
            const bool primary = button.mode == StepMode::Continue;
            p.rect(r.x, r.y, r.w, r.h, primary ? kSelection : over ? kHover : kBg, 255);
            p.text(button.label, r.x + 8, r.y + 14, kText, kSmallFont);
            if (over) hint = std::string(button.label) + " (" + button.key + ")";
            stepButtons_.push_back({r, button.mode});
            bx += r.w + 6;
        }
        p.text(hint, area.x + 10, area.y + 40, kWarnText, kSmallFont);
    }

    Rect body{area.x + 1, area.y + headH, area.w - 1, area.h - headH};
    p.pushClip(body.x, body.y, body.w, body.h);
    const float top = body.y + 2 - debugScroll_;
    float y = top;
    // A row is drawn, and can be clicked, only where it shows
    auto shown = [&] { return y + kLineH > body.y && y < body.y + body.h; };
    auto heading = [&](const char* title) {
        if (shown()) p.text(title, body.x + 9, y + 13, kMuted, kSmallFont);
        y += kLineH;
    };
    auto rowRect = [&] {
        const float from = std::max(y, body.y), to = std::min(y + kLineH, body.y + body.h);
        return Rect{body.x, from, body.w, std::max(0.0f, to - from)};
    };
    if (paused) {
        heading("CALL STACK");
        for (size_t i = 0; i < pause_.frames().size(); i++, y += kLineH) {
            if (!shown()) continue;
            const PauseView::Frame& frame = pause_.frames()[i];
            const Rect r = rowRect();
            if (i == pause_.selected()) p.rect(body.x, y, body.w, kLineH, kSelection, 255);
            else if (r.contains(mouseX, mouseY)) p.rect(body.x, y, body.w, kLineH, kHover, 255);
            const std::string place = placeText(frame.file, frame.line);
            const float placeW = p.textWidth(place, kSmallFont);
            p.text(fitText(p, typedText(frame.function, 100), kFont, std::max(40.0f, body.w - placeW - 36)),
                   body.x + 14, y + 13, kText, kFont);
            p.text(place, body.x + body.w - 10 - placeW, y + 13, kMuted, kSmallFont);
            debugHits_.push_back({r, DebugHit::Kind::Frame, i, {}, 0});
        }
        y += 6;
        heading("VARIABLES");
        const auto rows = pause_.rows();
        for (size_t i = 0; i < rows.size(); i++, y += kLineH) {
            if (!shown()) continue;
            const PauseView::Row& row = rows[i];
            const Rect r = rowRect();
            if (row.expandable && r.contains(mouseX, mouseY)) p.rect(body.x, y, body.w, kLineH, kHover, 255);
            float x = body.x + 14 + row.depth * kIndent;
            if (row.expandable) {
                const float ay = y + kLineH / 2;
                if (row.expanded) p.triangle(x - 1, ay - 2, x + 7, ay - 2, x + 3, ay + 3, kMuted);
                else p.triangle(x, ay - 4, x, ay + 4, x + 5, ay, kMuted);
                debugHits_.push_back({r, DebugHit::Kind::Row, i, {}, 0});
            }
            x += 12;
            const std::string name = typedText(row.name, 80) + (row.value ? ": " : "");
            p.text(name, x, y + 13, row.value ? kKeyText : kText, kFont);
            x += p.textWidth(name, kFont);
            if (row.value) {
                const std::string value = typedText(drawable(firstLine(row.value->text)), 300);
                p.text(fitText(p, value, kFont, std::max(20.0f, body.x + body.w - 8 - x)), x, y + 13,
                       kindColor(row.value->kind, kText), kFont);
            }
        }
        y += 6;
    }
    if (!breakpoints_.all().empty()) {
        heading("BREAKPOINTS");
        for (const auto& [file, lines] : breakpoints_.all()) {
            for (uint32_t line : lines) {
                if (shown()) {
                    const Rect r = rowRect();
                    const bool over = r.contains(mouseX, mouseY);
                    if (over) p.rect(body.x, y, body.w, kLineH, kHover, 255);
                    p.rect(body.x + 14, y + 5, 8, 8, kBreakpoint, 255);
                    p.text(fitText(p, placeText(file, line), kFont, body.w - 60), body.x + 28, y + 13, kText, kFont);
                    Rect remove{body.x + body.w - 24, r.y, 20, r.h};
                    if (over) {
                        const float cx = remove.x + 10, cy = y + kLineH / 2;
                        const uint32_t color = remove.contains(mouseX, mouseY) ? kText : kMuted;
                        p.line(cx - 3, cy - 3, cx + 3, cy + 3, color);
                        p.line(cx - 3, cy + 3, cx + 3, cy - 3, color);
                    }
                    debugHits_.push_back({remove, DebugHit::Kind::RemoveBreakpoint, 0, file, line});
                    debugHits_.push_back({r, DebugHit::Kind::Breakpoint, 0, file, line});
                }
                y += kLineH;
            }
        }
    }
    p.popClip();
    debugMax_ = y - top + 4 - body.h;
    debugScroll_ = clampScroll(debugScroll_, debugMax_);
}

void DevToolsPanel::drawSources(const Painter& p, const Page& page, const Rect& area, float mouseX, float mouseY) {
    // The scripts the page ran (and its document, which holds the inline
    // ones) | the selected text | the debugger, while there is something in it
    float listW = std::min(260.0f, std::floor(area.w * 0.25f));
    sourceList_ = {area.x, area.y, listW, area.h};
    const bool paused = pausedOn(page);
    const float debugW = paused ? std::clamp(std::floor(area.w * 0.32f), 240.0f, 420.0f)
                       : !breakpoints_.all().empty() ? 220.0f : 0.0f;
    sourceView_ = {area.x + listW, area.y, area.w - listW - debugW, area.h};
    debugPane_ = {area.x + area.w - debugW, area.y, debugW, area.h};
    if (debugW > 0) drawDebugPane(p, page, debugPane_, mouseX, mouseY);
    std::vector<std::string> names = page.script ? page.script->sourceNames() : std::vector<std::string>{};
    if (sourceUrl_.empty() && !names.empty()) sourceUrl_ = names.front();

    p.rect(sourceList_.x, sourceList_.y, sourceList_.w, sourceList_.h, kBgAlt, 255);
    p.rect(sourceList_.x + sourceList_.w - 1, sourceList_.y, 1, sourceList_.h, kBorder, 255);
    sourceListHits_.clear();
    p.pushClip(sourceList_.x, sourceList_.y, sourceList_.w - 1, sourceList_.h);
    if (names.empty()) p.text("No scripts on this page", sourceList_.x + 10, sourceList_.y + 20, kMuted, kSmallFont);
    float maxListScroll = names.size() * kLineH + 8 - sourceList_.h;
    sourceListScroll_ = clampScroll(sourceListScroll_, maxListScroll);
    float ly = sourceList_.y + 4 - sourceListScroll_;
    for (const std::string& name : names) {
        Rect r{sourceList_.x, ly, sourceList_.w - 1, kLineH};
        if (name == sourceUrl_) p.rect(r.x, r.y, r.w, r.h, kSelection, 255);
        else if (r.contains(mouseX, mouseY)) p.rect(r.x, r.y, r.w, r.h, kHover, 255);
        p.text(truncate(typedText(sourceDisplayName(name), 60), 40), r.x + 10, r.y + 13, kText, kSmallFont);
        sourceListHits_.push_back({r, name});
        ly += kLineH;
    }
    p.popClip();

    // Header: the full name and the line a link pointed at
    const float headH = 22;
    p.rect(sourceView_.x, sourceView_.y, sourceView_.w, headH, kToolbar, 255);
    p.rect(sourceView_.x, sourceView_.y + headH - 1, sourceView_.w, 1, kBorder, 255);
    std::string head = sourceUrl_.empty() ? "Sources" : typedText(sourceUrl_, 200);
    if (sourceLine_) head += "   line " + std::to_string(sourceLine_);
    p.text(fitText(p, head, kSmallFont, sourceView_.w - 20), sourceView_.x + 10, sourceView_.y + 15, kText, kSmallFont);

    auto text = page.script && !sourceUrl_.empty() ? page.script->sourceText(sourceUrl_) : nullptr;
    if (text != sourceText_) {
        sourceText_ = text;
        sourceLineStarts_.clear();
        if (sourceText_) {
            sourceLineStarts_.push_back(0);
            for (size_t i = 0; i < sourceText_->size(); i++)
                if ((*sourceText_)[i] == '\n') sourceLineStarts_.push_back(i + 1);
        }
    }
    Rect body{sourceView_.x, sourceView_.y + headH, sourceView_.w, sourceView_.h - headH};
    if (!sourceText_) {
        const char* why = sourceUrl_.empty() ? "Click a file:line link in the Console to open its source here."
                                             : "This source is not kept for the page.";
        p.text(why, body.x + 12, body.y + 22, kMuted, kFont);
        return;
    }
    size_t lineCount = sourceLineStarts_.size();
    // Room for a breakpoint's mark left of the line numbers
    float gutterW = p.textWidth(std::to_string(lineCount), kSmallFont) + 28;
    gutterW_ = gutterW;
    // The selected frame's line: where the script is, or the call it waits for
    const PauseView::Frame* at = paused && pause_.selected() < pause_.frames().size()
                                     ? &pause_.frames()[pause_.selected()] : nullptr;
    if (at && at->file != sourceUrl_) at = nullptr;
    const bool overGutter = mouseX >= body.x && mouseX < body.x + gutterW && body.contains(mouseX, mouseY);
    sourceMax_ = lineCount * kLineH + 4 - body.h;
    if (sourceScrollToLine_) {
        // the linked line a third of the way down
        sourceScroll_ = sourceLine_ ? (sourceLine_ - 1) * kLineH - body.h / 3 : 0;
        sourceScrollToLine_ = false;
    }
    sourceScroll_ = clampScroll(sourceScroll_, sourceMax_);

    p.pushClip(body.x, body.y, body.w, body.h);
    p.rect(body.x, body.y, gutterW, body.h, kBgAlt, 255);
    size_t first = (size_t)std::max(0.0f, std::floor(sourceScroll_ / kLineH));
    for (size_t i = first; i < lineCount; i++) {
        float y = body.y + 2 + i * kLineH - sourceScroll_;
        if (y > body.y + body.h) break;
        const bool here = at && i + 1 == at->line;
        if (here) p.rect(body.x, y, body.w, kLineH, pause_.selected() == 0 ? kPausedLine : kCallerLine, 255);
        else if (i + 1 == sourceLine_) p.rect(body.x, y, body.w, kLineH, kLinkLine, 255);
        std::string number = std::to_string(i + 1);
        const bool broken = breakpoints_.has(sourceUrl_, (uint32_t)i + 1);
        if (broken) {
            p.rect(body.x + 2, y + 2, gutterW - 10, kLineH - 4, kBreakpoint, 255);
            p.triangle(body.x + gutterW - 8, y + 2, body.x + gutterW - 8, y + kLineH - 2, body.x + gutterW - 1,
                       y + kLineH / 2, kBreakpoint);
        } else if (overGutter && mouseY >= y && mouseY < y + kLineH) {
            p.rect(body.x + 2, y + 2, gutterW - 10, kLineH - 4, kHover, 255);
        }
        p.text(number, body.x + gutterW - 10 - p.textWidth(number, kSmallFont), y + 13,
               broken ? kText : here || i + 1 == sourceLine_ ? kWarnText : kMuted, kSmallFont);
        size_t start = sourceLineStarts_[i];
        size_t end = i + 1 < lineCount ? sourceLineStarts_[i + 1] - 1 : sourceText_->size();
        // a minified bundle's line can be megabytes: only its start is drawn
        std::string line = sourceText_->substr(start, std::min<size_t>(end - start, 2000));
        p.text(typedText(line, 400), body.x + gutterW + 8, y + 13, kText, kFont);
    }
    p.popClip();
    if (sourceMax_ > 0) {
        float total = lineCount * kLineH + 4;
        float thumbH = std::max(20.0f, body.h * body.h / total);
        float thumbY = body.y + (body.h - thumbH) * (sourceScroll_ / sourceMax_);
        p.rect(body.x + body.w - 8, thumbY, 6, thumbH, kBorder, 255);
    }
}

} // namespace ZepraBrowser::DevTools
