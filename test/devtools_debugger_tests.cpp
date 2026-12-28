// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * devtools_debugger_tests.cpp - What the DevTools Sources view debugs with:
 * the lines that take a breakpoint, the paused stack and variables as rows,
 * the step keys, and a page that runs nothing else while a script is paused.
 */

#include <gtest/gtest.h>

#include "devtools/debugger_view.hpp"
#include "html/html_parser.hpp"
#include "scripting/script_context.hpp"
#include "scripting/dom_bindings.hpp"

#include <algorithm>
#include <memory>

// Viewport size the layout engine reads (zepra_browser.cpp defines these)
int g_width = 1280;
int g_height = 800;

using namespace ZepraBrowser::DevTools;
using Zepra::Debug::Debugger;
using Zepra::Debug::StepMode;
using namespace Zepra::WebCore;

namespace {

using Lines = std::vector<uint32_t>;

class DevToolsDebugger : public ::testing::Test {
protected:
    void SetUp() override {
        document = HTMLParser().parse("<body><input id=f></body>");
        script = std::make_unique<ScriptContext>();
        script->initialize(document.get());
        script->setConsoleHandler([this](const std::string& level, const std::string& text) {
            console.push_back(level + ": " + text);
        });
        debugger().ignoreSources(kBrowserScripts);
    }
    Debugger& debugger() { return script->attachDebugger(); }
    void onPause(std::function<void()> run) {
        debugger().setPauseHandler([this, run](Debugger::Reason reason) {
            ++pauses;
            view.start(debugger(), reason);
            run();
        });
    }
    std::string value(const std::string& code) { return script->evaluate(code, "<check>").value; }
    /// The rows as "  name = value", indented by depth; "+" and "-" can be opened and closed
    std::vector<std::string> rows() const {
        std::vector<std::string> out;
        for (const auto& row : view.rows()) {
            std::string line(row.depth * 2, ' ');
            line += row.expandable ? row.expanded ? "-" : "+" : "";
            line += row.name;
            if (row.value) line += " = " + row.value->text;
            out.push_back(line);
        }
        return out;
    }
    bool has(const std::string& row) const {
        const auto all = rows();
        return std::find(all.begin(), all.end(), row) != all.end();
    }
    std::string pathOf(const std::string& name) const {
        for (const auto& row : view.rows()) if (row.name == name) return row.path;
        return "";
    }

    std::unique_ptr<DOMDocument> document;
    std::unique_ptr<ScriptContext> script;
    PauseView view;
    int pauses = 0;
    std::vector<std::string> console;
};

} // namespace

TEST(DevToolsBreakpoints, SetHasRemove) {
    Breakpoints points;
    points.set("a.js", 3);
    points.set("a.js", 9);
    points.set("b.js", 1);
    EXPECT_TRUE(points.has("a.js", 3));
    EXPECT_FALSE(points.has("b.js", 3));
    points.remove("b.js", 1);
    points.remove("c.js", 1);
    EXPECT_EQ(points.all().size(), 1u);   // a file without any is not listed
}

TEST(DevToolsBreakpoints, LinesOfAScript) {
    EXPECT_EQ(breakableLinesOf("// note\nlet a = 1;\n\nfunction f() {\n  return a;\n}\n"), (Lines{2, 5}));
    EXPECT_EQ(breakableLinesOf("import x from './x.js';\nx();\n").back(), 2u);   // a module
    EXPECT_TRUE(breakableLinesOf("").empty());
    EXPECT_TRUE(breakableLinesOf("let let = ;").empty());
}

TEST(DevToolsBreakpoints, LinesOfADocumentsInlineScripts) {
    const std::string html =
        "<!doctype html>\n<body>\n<SCRIPT data-x='a>b'>\nfirst();\n</SCRIPT>\n"
        "<script type=\"application/json\">\n{\"a\": 1}\n</script>\n<p>\n<script>second();\n\nthird();</script>\n";
    EXPECT_EQ(breakableLinesOf(html), (Lines{4, 10, 12}));
    EXPECT_TRUE(breakableLinesOf("<p>no script</p>").empty());
    EXPECT_EQ(breakableLinesOf("<script>\nopen();"), (Lines{2}));   // never closed
}

TEST(DevToolsBreakpoints, AClickLandsOnTheNextLineWithCode) {
    const Lines lines{2, 5, 9};
    EXPECT_EQ(breakpointLine(lines, 1), 2u);
    EXPECT_EQ(breakpointLine(lines, 5), 5u);
    EXPECT_EQ(breakpointLine(lines, 6), 9u);
    EXPECT_EQ(breakpointLine(lines, 10), 0u);
}

TEST(DevToolsStepKeys, Mapping) {
    using NXRender::KeyCode;
    NXRender::Modifiers none, shift, ctrl;
    shift.shift = true;
    ctrl.ctrl = true;
    EXPECT_EQ(stepKey(KeyCode::F8, none), StepMode::Continue);
    EXPECT_EQ(stepKey(KeyCode::F10, none), StepMode::StepOver);
    EXPECT_EQ(stepKey(KeyCode::F11, none), StepMode::StepInto);
    EXPECT_EQ(stepKey(KeyCode::F11, shift), StepMode::StepOut);
    EXPECT_FALSE(stepKey(KeyCode::F10, shift));   // the context menu
    EXPECT_FALSE(stepKey(KeyCode::F8, ctrl));
    EXPECT_FALSE(stepKey(KeyCode::F5, none));
}

TEST_F(DevToolsDebugger, FramesAndVariablesAsRows) {
    std::vector<std::string> closed, opened, caller;
    onPause([&] {
        closed = rows();
        view.toggle(debugger(), pathOf("point"));
        opened = rows();
        view.select(debugger(), 1);
        caller = rows();
    });
    script->evaluate("let page = 'top';\n"
                     "function inner(point) {\n  debugger;\n  const later = 1;\n  return later;\n}\n"
                     "function outer(name) { return inner({x: 1, y: 'two'}); }\n"
                     "outer('n');", "app.js");
    ASSERT_EQ(pauses, 1);
    ASSERT_EQ(view.frames().size(), 3u);
    EXPECT_EQ(view.frames()[0].function, "inner");
    EXPECT_EQ(view.frames()[0].line, 3u);
    EXPECT_EQ(view.frames()[1].function, "outer");
    EXPECT_EQ(view.frames()[2].function, "(global)");
    auto in = [](const std::vector<std::string>& all, const std::string& row) {
        return std::find(all.begin(), all.end(), row) != all.end();
    };
    EXPECT_TRUE(in(closed, "-Local"));
    EXPECT_TRUE(in(closed, "+Script"));                 // closed next to a function's own variables
    EXPECT_FALSE(in(closed, "    x = 1"));
    EXPECT_TRUE(in(opened, "    x = 1"));
    EXPECT_TRUE(in(caller, "  name = \"n\"")) << ::testing::PrintToString(caller);
}

TEST_F(DevToolsDebugger, OpenScopesStayOpenForTheNextPause) {
    onPause([&] {
        if (pauses == 1) view.toggle(debugger(), "Script");
        else EXPECT_TRUE(has("  shared = 7") && has("  late = not initialized")) << ::testing::PrintToString(rows());
    });
    script->evaluate("let shared = 7;\nfunction f() {\n  debugger;\n  debugger;\n}\nf();\nlet late = 1;", "app.js");
    EXPECT_EQ(pauses, 2);
}

TEST_F(DevToolsDebugger, NothingElseOfThePageRunsWhilePaused) {
    script->evaluate("var ticks = 0, keys = 0, frames = 0;\n"
                     "setTimeout(() => ticks++, 0);\n"
                     "requestAnimationFrame(() => frames++);\n"
                     "document.addEventListener('keydown', () => keys++);", "setup.js");
    std::string during, typed;
    onPause([&] {
        EXPECT_TRUE(script->scriptsHeld());
        for (int i = 0; i < 3; i++) script->processTimers();
        script->runAnimationFrames();
        script->keyDown(KeyEventInit{}, "x");
        EXPECT_FALSE(script->insertText("x"));
        EXPECT_FALSE(script->evaluate("ticks = 100", "late.js").success);
        auto result = script->evaluateConsole("ticks + ' ' + keys + ' ' + frames", nullptr);
        during = result.values.empty() ? result.text : result.values[0].text;
    });
    script->evaluate("function f() { debugger; }\nf();", "app.js");
    EXPECT_EQ(pauses, 1);
    EXPECT_NE(during.find("0 0 0"), std::string::npos) << during;
    EXPECT_FALSE(script->scriptsHeld());
    script->processTimers();
    script->runAnimationFrames();
    EXPECT_EQ(value("ticks + ' ' + keys + ' ' + frames"), "1 0 1");   // they waited; the key is lost
}

TEST_F(DevToolsDebugger, AConsoleLineDoesNotPauseAgainWhilePaused) {
    script->evaluate("var ran = 0; function again() { debugger; ran++; }", "setup.js");
    onPause([&] { script->evaluateConsole("again()", nullptr); });
    script->evaluate("debugger;", "app.js");
    EXPECT_EQ(pauses, 1);
    EXPECT_EQ(value("ran"), "1");
}

TEST_F(DevToolsDebugger, AClosedPagesScriptEndsSilently) {
    script->evaluate("var after = 0;", "setup.js");
    onPause([&] {
        script->holdScripts(true);
        debugger().terminate();
    });
    script->evaluate("Promise.resolve().then(() => after++);\n"
                     "try { debugger; after++; } catch (e) { after++; } finally { after++; }", "app.js");
    EXPECT_EQ(pauses, 1);
    EXPECT_TRUE(console.empty()) << ::testing::PrintToString(console);
    EXPECT_FALSE(script->evaluate("1", "late.js").success);
    script->holdScripts(false);
    EXPECT_EQ(value("after"), "0");
}

TEST_F(DevToolsDebugger, BreakpointsWorkInListenersAndTimersNotInBrowserScripts) {
    std::vector<uint32_t> lines;
    onPause([&] { lines.push_back(view.frames().at(0).line); });
    debugger().setBreakpoint("app.js", 2);
    debugger().setBreakpoint("<zepra-support>", 1);
    script->evaluate("setTimeout(() => {\n  window.hit = 1;\n}, 0);", "app.js");
    script->evaluate("window.own = 1;", "<zepra-support>");
    EXPECT_TRUE(lines.empty());
    script->processTimers();
    EXPECT_EQ(lines, (std::vector<uint32_t>{2}));
}

TEST_F(DevToolsDebugger, DetachingLetsScriptsRunPast) {
    onPause([] {});
    script->detachDebugger();
    EXPECT_EQ(script->debugger(), nullptr);
    EXPECT_TRUE(script->evaluate("debugger; 1", "app.js").success);
    EXPECT_EQ(pauses, 0);
}
