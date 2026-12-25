// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file debugger_view.hpp
 * @brief What the Sources view debugs with, without its drawing: the
 *        breakpoints the user set, the lines that can take one, and a paused
 *        script's stack and variables as rows.
 */
#pragma once

#include "debugger/debugger.hpp"
#include "input/events.h"
#include "scripting/console_format.hpp"

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace ZepraBrowser::DevTools {

/// Page support scripts the browser runs itself; nobody debugs them
inline constexpr const char* kBrowserScripts = "<zepra-";

/// The breakpoints, by source name. They outlive the page: a reload stops at them again.
class Breakpoints {
public:
    using ByFile = std::map<std::string, std::set<uint32_t>>;
    const ByFile& all() const { return byFile_; }
    bool has(const std::string& file, uint32_t line) const;
    void set(const std::string& file, uint32_t line) { byFile_[file].insert(line); }
    void remove(const std::string& file, uint32_t line);
private:
    ByFile byFile_;
};

/**
 * @brief The lines a breakpoint can stop on, ascending: a script's own, or
 * for a document (text that starts with '<') those of its inline scripts,
 * counted from the document's first line.
 */
std::vector<uint32_t> breakableLinesOf(const std::string& text);

/// Where a click on `line` puts a breakpoint: there, or on the next line
/// that can take one; 0 when none follows
uint32_t breakpointLine(const std::vector<uint32_t>& breakable, uint32_t line);

/// F8 resumes, F10 steps over, F11 into and Shift+F11 out of a function
std::optional<Zepra::Debug::StepMode> stepKey(NXRender::KeyCode key, const NXRender::Modifiers& mods);

/// A paused script: the stack, and the variables of the frame looked at. The
/// values are copies as text, taken when the frame (or a scope) is opened.
class PauseView {
public:
    using Debugger = Zepra::Debug::Debugger;
    struct Frame {
        size_t index = 0;        ///< in Debugger::frames()
        std::string function;    ///< "(global)", "(anonymous)" or its name
        std::string file;
        uint32_t line = 0;
    };
    struct Row {
        int depth = 0;
        std::string name;        ///< a scope's title, or the variable or property
        const Zepra::WebCore::ValuePreview* value = nullptr;   ///< null for a scope's title
        bool expandable = false;
        bool expanded = false;
        std::string path;        ///< what toggle() takes
    };

    /// The script stopped: the innermost frame of the page's own code is selected
    void start(const Debugger& debugger, Debugger::Reason reason);
    void clear();
    Debugger::Reason reason() const { return reason_; }
    const std::vector<Frame>& frames() const { return frames_; }
    size_t selected() const { return selected_; }
    void select(const Debugger& debugger, size_t frame);
    /// Opens or closes a scope or value. What is open stays so for the next pauses.
    void toggle(const Debugger& debugger, const std::string& path);
    /// The variables pane, top to bottom
    std::vector<Row> rows() const;

private:
    struct Scope {
        std::string title;
        bool open = false;
        std::vector<Zepra::WebCore::ValuePreview> variables;   // of an open one
    };
    void readScopes(const Debugger& debugger);
    bool isOpen(const std::string& path, bool byDefault) const;

    Debugger::Reason reason_ = Debugger::Reason::DebuggerStatement;
    std::vector<Frame> frames_;
    size_t selected_ = 0;
    std::vector<Scope> scopes_;
    std::set<std::string> toggled_;   // paths that are not as they are by default
};

} // namespace ZepraBrowser::DevTools
