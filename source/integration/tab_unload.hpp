// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// Which background tabs give up their page to free memory (plan steps 1.4l
// and 1.4m). Only the decision lives here; zepra_browser.cpp frees the page
// and loads it again when the user returns to the tab.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace ZepraBrowser::TabUnload {

struct TabState {
    int id = 0;
    double idleMs = 0;            // since the tab was last the active one
    bool active = false;
    bool hasPage = false;         // a loaded page (not one still to be loaded)
    bool loading = false;
    bool playingMedia = false;
    bool unsavedInput = false;    // the user typed or chose something a reload would lose
    bool fromPost = false;        // the answer to a form: loading the URL again is another page
    bool openWebSocket = false;   // a WebSocket of the page or its workers is not closed: a reload loses the session
};

/// A POST that brings a tab its next page
struct Post {
    /// The user clicked or typed in the page that sends it, or in one that led
    /// there from the address they asked for; or the page is not known
    bool userActed = false;
    bool toOwnAddress = false;    // it goes to the address of the page that sends it
};

/// Whether loading its address again would lose the page a POST brings
/// (TabState::fromPost). Not so when a page sends a form back to its own
/// address and the user did nothing since they asked for that address, as a
/// site's check of the browser does before it lets the page through. A bank's
/// page that sends itself on after "Pay" on the page before is the user's.
bool answersUser(const Post& post);

struct Memory {
    uint64_t totalKb = 0;         // 0: not known, so never under pressure
    uint64_t availableKb = 0;
};

struct Options {
    double idleLimitMs = 10 * 60 * 1000;
    double pressureIdleMs = 60 * 1000;      // under memory pressure
    double pressureAvailable = 0.15;        // less than this share of memory left is pressure
};

/// What keeps a tab's page however long it was idle; null when it may go
const char* keptBecause(const TabState& tab);
/// Whether the tab may be unloaded at all, however long it was idle
bool canUnload(const TabState& tab);

bool underPressure(const Memory& memory, const Options& options);

/// The tabs to unload now: every one past the idle limit; under memory
/// pressure also the one idle longest, one per call (freeing takes a moment,
/// and may be enough)
std::vector<int> choose(const std::vector<TabState>& tabs, const Memory& memory, const Options& options);

/// The system's memory from the text of /proc/meminfo
Memory parseMeminfo(const std::string& text);
/// ...read now (Linux; elsewhere not known)
Memory systemMemory();

/// The defaults, or ZEPRA_TAB_UNLOAD_S=<seconds> as the idle limit (tests, the beta sweep)
Options optionsFromEnvironment();

} // namespace ZepraBrowser::TabUnload
