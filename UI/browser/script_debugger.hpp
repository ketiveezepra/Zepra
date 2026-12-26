// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#pragma once

// Browser glue for DevTools' script debugger (included by zepra_browser.cpp).
//
// Scripts run on the UI thread, so a paused one stands in the middle of that
// thread's stack. The browser goes on in a nested event loop inside the pause,
// as it does for alert(): frames, input, other tabs and their scripts, loads.
// Only the paused page stands still: it runs no script (its timers, responses
// and frames wait, see ScriptContext::scriptsHeld), takes no input and is not
// replaced, closed or unloaded under its script. Whatever would do that
// (close, reload, Back, a new address, quitting) first ends the script, and
// happens once the script has unwound (afterPausedScript).
//
// The code below the pause works on the page globals of its tab, so when the
// loop ends that tab is put in front again before the script goes on.
//
// One script is paused at a time: meanwhile other tabs run past their
// breakpoints. Pages are debugged while DevTools is open; closing it resumes.

using ScriptDebugger = Zepra::Debug::Debugger;

static struct ScriptPause {
    ScriptContext* page = nullptr;   ///< whose script is paused; null: none
    int tabId = 0;
    bool leave = false;              ///< the nested loop is to end
    std::function<void()> then;      ///< instead of going on: what waits for the script's end
} g_scriptPause;

// Runs once no script is on the stack
static std::vector<std::function<void()>> g_afterScriptPause;
static int g_endingScriptTabId = 0;   ///< the tab whose script is being ended for one of those

static bool pageScriptPaused() { return g_scriptPause.page && g_scriptPause.tabId == g_activeTabId; }
static bool scriptPausedIn(int tabId) { return g_scriptPause.page && g_scriptPause.tabId == tabId; }

static ScriptContext* scriptsOfTab(int tabId) {
    if (tabId == g_activeTabId) return g_scriptContext.get();
    Tab* tab = tabById(tabId);
    return tab ? tab->scriptContext.get() : nullptr;
}

static bool afterPausedScript(int tabId, std::function<void()> action) {
    if (!scriptPausedIn(tabId)) return false;
    g_scriptPause.then = std::move(action);
    g_scriptPause.leave = true;
    NXRender::requestFrame();
    return true;
}

static void resumePausedScript(Zepra::Debug::StepMode mode) {
    if (!pageScriptPaused()) return;
    if (ScriptDebugger* debugger = g_scriptPause.page->debugger()) debugger->resume(mode);
    g_scriptPause.leave = true;
}

// The debugger's pause handler: the script goes on when this returns
static void runScriptPause(ScriptContext* page, int tabId, ScriptDebugger::Reason reason) {
    if (g_endingScriptTabId && g_endingScriptTabId == tabId) {   // it is being ended: nothing of it runs on
        page->debugger()->terminate();
        return;
    }
    if (!g_devTools.visible() || g_scriptPause.page || NoScriptPause::count || jsDialogModalRunning() ||
        tabId != g_activeTabId || page != g_scriptContext.get()) {
        return;
    }
    g_scriptPause = {page, tabId, false, {}};
    // What its script already asked for waits with it
    PendingSubmission submission = std::exchange(g_pendingSubmission, {});
    PendingScriptNavigation navigation = std::exchange(g_pendingScriptNavigation, {});
    g_contextMenu.hide();
    if (g_selectPopup.isOpen()) g_selectPopup.close();
    g_devTools.pauseStarted(*page, reason);
    NXRender::requestFrame();
    NXRender::runWhile([] { return !g_scriptPause.leave && g_devTools.visible(); });

    const bool quitting = !g_scriptPause.leave && g_devTools.visible();
    const int front = g_activeTabId;
    if (front != tabId) {
        onSelectTab(tabId);
        g_linkHitBoxes.clear();   // the other page's, as last painted
        g_afterScriptPause.push_back([front] { if (tabById(front)) onSelectTab(front); });
    }
    std::function<void()> then = std::move(g_scriptPause.then);
    g_scriptPause = {};
    g_devTools.pauseEnded();
    resetPagePressAfterDialog();
    if (then || quitting) {
        g_endingScriptTabId = tabId;
        page->holdScripts(true);
        page->debugger()->terminate();
        if (then) g_afterScriptPause.insert(g_afterScriptPause.begin(), std::move(then));
    } else {
        if (g_pendingSubmission.url.empty()) g_pendingSubmission = std::move(submission);
        if (g_pendingScriptNavigation.url.empty()) g_pendingScriptNavigation = std::move(navigation);
    }
    {
        std::lock_guard<std::mutex> lock(g_loadMutex);
        if (!g_loadResults.empty()) g_asyncLoadComplete = true;   // a load that waited for this page
    }
    NXRender::requestFrame();
}

/// What waited for a paused script to end; called between events and frames
static void runAfterScriptPause() {
    if (g_scriptPause.page || jsDialogModalRunning() || (g_afterScriptPause.empty() && !g_endingScriptTabId)) return;
    if (ScriptContext* page = scriptsOfTab(std::exchange(g_endingScriptTabId, 0))) page->holdScripts(false);
    std::vector<std::function<void()>> actions;
    actions.swap(g_afterScriptPause);
    for (const auto& action : actions) action();
}

/// Attaches a debugger to the page while DevTools is open, with the user's breakpoints
static void syncDebugger(ScriptContext* page, int tabId) {
    if (!page || !page->vm()) return;
    if (!g_devTools.visible()) {
        page->detachDebugger();
        return;
    }
    if (page->debugger()) return;
    ScriptDebugger& debugger = page->attachDebugger();
    debugger.ignoreSources(ZepraBrowser::DevTools::kBrowserScripts);
    debugger.setPauseHandler([page, tabId](ScriptDebugger::Reason reason) { runScriptPause(page, tabId, reason); });
    for (const auto& [file, lines] : g_devTools.breakpoints().all()) {
        for (uint32_t line : lines) debugger.setBreakpoint(file, line);
    }
}

static void syncDebuggers() {
    static bool attached = false;
    if (g_devTools.visible() == attached && !attached) return;
    attached = g_devTools.visible();
    syncDebugger(g_scriptContext.get(), g_activeTabId);
    for (Tab& tab : g_tabs) syncDebugger(tab.scriptContext.get(), tab.id);
}

static void installScriptDebugger() {
    ZepraBrowser::DevTools::DevToolsPanel::DebuggerHost host;
    host.resume = resumePausedScript;
    host.breakpoint = [](const std::string& file, uint32_t line, bool set) {
        auto apply = [&](ScriptContext* page) {
            ScriptDebugger* debugger = page ? page->debugger() : nullptr;
            if (!debugger) return;
            if (set) debugger->setBreakpoint(file, line);
            else debugger->removeBreakpoint(file, line);
        };
        apply(g_scriptContext.get());
        for (Tab& tab : g_tabs) apply(tab.scriptContext.get());
    };
    g_devTools.setDebuggerHost(std::move(host));
}

// ---------------------------------------------------------------------------
// The bar over a paused page
// ---------------------------------------------------------------------------

struct ScriptPauseBar {
    NXRender::Rect box, resume, step;
};

static ScriptPauseBar scriptPauseBar() {
    const float w = 330, h = 36;
    const float left = getSidebarOffset(), width = std::max(0.0f, (float)g_width - left);
    ScriptPauseBar bar;
    bar.box = {left + std::max(0.0f, (width - w) / 2), pageTop() + 10, w, h};
    bar.resume = {bar.box.x + w - 164, bar.box.y + 5, 74, 26};
    bar.step = {bar.box.x + w - 84, bar.box.y + 5, 78, 26};
    return bar;
}

static void paintScriptPauseBar() {
    if (!pageScriptPaused()) return;
    gfx::rect(getSidebarOffset(), pageTop(), (float)g_width - getSidebarOffset(), contentAreaHeight(), 0x000000, 40);
    const ScriptPauseBar bar = scriptPauseBar();
    gfx::rrect(bar.box.x - 1, bar.box.y - 1, bar.box.width + 2, bar.box.height + 2, 9, DialogColor::border);
    gfx::rrect(bar.box.x, bar.box.y, bar.box.width, bar.box.height, 8, DialogColor::bg);
    text("Paused in debugger", bar.box.x + 14, bar.box.y + 23, DialogColor::text, 13.0f);
    auto button = [](const NXRender::Rect& r, const char* label, bool primary) {
        const bool over = hit(r.x, r.y, r.width, r.height);
        gfx::rrect(r.x, r.y, r.width, r.height, 6,
                   primary ? DialogColor::accent : over ? DialogColor::buttonHover : DialogColor::button);
        text(label, r.x + (r.width - textWidth(label, 12.0f)) / 2, r.y + 17,
             primary ? DialogColor::accentText : DialogColor::text, 12.0f);
        if (over) g_uiHoverHand = true;
    };
    button(bar.resume, "Resume", true);
    button(bar.step, "Step over", false);
}

/// The step keys and the bar's buttons, while the page in front is paused
static bool scriptPauseInput(const NXRender::Event& event) {
    if (!pageScriptPaused()) return false;
    if (event.type == NXRender::EventType::KeyDown) {
        const auto mode = ZepraBrowser::DevTools::stepKey(static_cast<NXRender::KeyCode>(event.key.key), event.key.modifiers);
        if (!mode) return false;
        resumePausedScript(*mode);
        return true;
    }
    if (event.type != NXRender::EventType::MouseDown || event.mouse.button != NXRender::MouseButton::Left) return false;
    // A panel or menu over the page takes its own clicks
    if (panelOpen() || g_contextMenu.visible) return false;
    const ScriptPauseBar bar = scriptPauseBar();
    auto over = [&](const NXRender::Rect& r) {
        return event.mouse.x >= r.x && event.mouse.x < r.x + r.width && event.mouse.y >= r.y && event.mouse.y < r.y + r.height;
    };
    if (!over(bar.box)) return false;
    if (over(bar.resume)) resumePausedScript(Zepra::Debug::StepMode::Continue);
    else if (over(bar.step)) resumePausedScript(Zepra::Debug::StepMode::StepOver);
    return true;
}
