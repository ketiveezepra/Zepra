// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

#include "debugger_view.hpp"

#include <algorithm>
#include <cctype>

namespace ZepraBrowser::DevTools {

using Zepra::Debug::Debugger;
using Zepra::Debug::StepMode;
using Zepra::WebCore::ValuePreview;

bool Breakpoints::has(const std::string& file, uint32_t line) const {
    auto it = byFile_.find(file);
    return it != byFile_.end() && it->second.count(line) != 0;
}

void Breakpoints::remove(const std::string& file, uint32_t line) {
    auto it = byFile_.find(file);
    if (it == byFile_.end()) return;
    it->second.erase(line);
    if (it->second.empty()) byFile_.erase(it);
}

namespace {

bool matchesAt(const std::string& text, size_t at, const char* word) {
    for (; *word; ++word, ++at) {
        if (at >= text.size() || std::tolower((unsigned char)text[at]) != *word) return false;
    }
    return true;
}

size_t findTag(const std::string& text, size_t from, const char* tag) {
    for (size_t at = text.find('<', from); at != std::string::npos; at = text.find('<', at + 1)) {
        if (matchesAt(text, at, tag)) return at;
    }
    return std::string::npos;
}

// The end of the tag that starts at `at`, past quoted attribute values
size_t tagEnd(const std::string& text, size_t at) {
    char quote = 0;
    for (; at < text.size(); ++at) {
        const char c = text[at];
        if (quote) { if (c == quote) quote = 0; }
        else if (c == '"' || c == '\'') quote = c;
        else if (c == '>') return at + 1;
    }
    return text.size();
}

std::vector<uint32_t> scriptLines(const std::string& code, uint32_t firstLine) {
    auto lines = Debugger::breakableLines(code, firstLine, false);
    // import, export and top-level await parse in a module only
    return lines.empty() ? Debugger::breakableLines(code, firstLine, true) : lines;
}

} // namespace

std::vector<uint32_t> breakableLinesOf(const std::string& text) {
    const size_t start = text.find_first_not_of(" \t\r\n\xEF\xBB\xBF");
    if (start == std::string::npos) return {};
    if (text[start] != '<') return scriptLines(text, 1);
    std::vector<uint32_t> lines;
    uint32_t line = 1;
    size_t counted = 0;
    for (size_t at = findTag(text, 0, "<script"); at != std::string::npos; at = findTag(text, at, "<script")) {
        const size_t code = tagEnd(text, at);
        const size_t end = std::min(findTag(text, code, "</script"), text.size());
        line += (uint32_t)std::count(text.begin() + (long)counted, text.begin() + (long)code, '\n');
        counted = code;
        for (uint32_t l : scriptLines(text.substr(code, end - code), line)) lines.push_back(l);
        at = end;
    }
    lines.erase(std::unique(lines.begin(), lines.end()), lines.end());
    return lines;
}

uint32_t breakpointLine(const std::vector<uint32_t>& breakable, uint32_t line) {
    auto it = std::lower_bound(breakable.begin(), breakable.end(), line);
    return it == breakable.end() ? 0 : *it;
}

std::optional<StepMode> stepKey(NXRender::KeyCode key, const NXRender::Modifiers& mods) {
    if (mods.ctrl || mods.alt || mods.meta) return std::nullopt;
    if (key == NXRender::KeyCode::F11) return mods.shift ? StepMode::StepOut : StepMode::StepInto;
    if (mods.shift) return std::nullopt;
    if (key == NXRender::KeyCode::F8) return StepMode::Continue;
    if (key == NXRender::KeyCode::F10) return StepMode::StepOver;
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// The paused stack
// ---------------------------------------------------------------------------

void PauseView::start(const Debugger& debugger, Debugger::Reason reason) {
    clear();
    reason_ = reason;
    const auto frames = debugger.frames();
    for (size_t i = 0; i < frames.size(); i++) {
        if (frames[i].file.rfind(kBrowserScripts, 0) == 0) continue;
        const bool global = i + 1 == frames.size() && frames[i].function.empty();
        std::string function = frames[i].function;
        if (function.empty() || function == "<anonymous>") function = global ? "(global)" : "(anonymous)";
        frames_.push_back({i, std::move(function), frames[i].file, frames[i].line});
    }
    readScopes(debugger);
}

void PauseView::clear() {
    frames_.clear();
    scopes_.clear();
    selected_ = 0;
}

void PauseView::select(const Debugger& debugger, size_t frame) {
    if (frame >= frames_.size()) return;
    selected_ = frame;
    readScopes(debugger);
}

void PauseView::toggle(const Debugger& debugger, const std::string& path) {
    if (!toggled_.erase(path)) toggled_.insert(path);
    if (path.find('\n') == std::string::npos) readScopes(debugger);   // a scope: its values are read when open
}

bool PauseView::isOpen(const std::string& path, bool byDefault) const {
    return (toggled_.count(path) != 0) != byDefault;
}

void PauseView::readScopes(const Debugger& debugger) {
    scopes_.clear();
    if (selected_ >= frames_.size()) return;
    Zepra::WebCore::FormatOptions options;
    options.maxNodes = 500;
    const auto scopes = debugger.scopes(frames_[selected_].index);
    for (const auto& scope : scopes) {
        Scope view;
        const bool script = scope.kind == Debugger::Scope::Kind::Script;
        view.title = script ? "Script" : scope.kind == Debugger::Scope::Kind::Local ? "Local" : "Closure";
        view.open = isOpen(view.title, !script || scopes.size() == 1);
        for (const auto& variable : scope.variables) {
            if (!view.open) break;
            ValuePreview value;
            if (variable.initialized) value = Zepra::WebCore::formatValue(variable.value, options);
            else value.text = "not initialized";
            value.key = variable.name;
            view.variables.push_back(std::move(value));
        }
        scopes_.push_back(std::move(view));
    }
}

std::vector<PauseView::Row> PauseView::rows() const {
    std::vector<Row> rows;
    auto add = [&](auto& self, const ValuePreview& value, int depth, const std::string& parent) -> void {
        Row row;
        row.depth = depth;
        row.name = value.key;
        row.value = &value;
        row.path = parent + "\n" + value.key;
        row.expandable = !value.children.empty();
        row.expanded = row.expandable && isOpen(row.path, false);
        rows.push_back(row);
        if (!row.expanded) return;
        for (const ValuePreview& child : value.children) self(self, child, depth + 1, row.path);
    };
    for (const Scope& scope : scopes_) {
        Row title;
        title.name = title.path = scope.title;
        title.expandable = true;
        title.expanded = scope.open;
        rows.push_back(title);
        for (const ValuePreview& variable : scope.variables) add(add, variable, 1, scope.title);
    }
    return rows;
}

} // namespace ZepraBrowser::DevTools
