// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

/**
 * @file tab_unloading.hpp
 * @brief Which background tab gives up its page (plan step 1.4l)
 *
 * An unloaded tab keeps its title, address, history and scroll position and
 * loads again when the user returns to it. This file only decides which tab,
 * and when; the browser does the unloading.
 *
 * The owner's rules (2026-12-18): a tab unloads 10 minutes after it was last
 * active; and while the system has less than 15 % of its memory available, the
 * least recently used tab idle for at least a minute unloads, one at a time.
 */

#pragma once

#include <optional>
#include <string>
#include <vector>

namespace ZepraBrowser::TabUnloading {

struct Policy {
    double idleMs = 10 * 60 * 1000.0;         // since the tab was last active
    double pressureFraction = 0.15;           // of the system's memory available
    double pressureIdleMs = 60 * 1000.0;      // the least a tab is idle before pressure unloads it
};

/// What the browser knows of one tab
struct TabState {
    int id = 0;
    bool active = false;      // the tab on screen
    bool loaded = false;      // holds a page (a document or a script context)
    bool loading = false;     // a navigation is under way
    double lastActiveMs = 0;  // when it last stopped being the active tab
    /// A reason it must stay loaded (playing media, unsaved input, a
    /// download): empty when it may go (step 1.4m)
    std::string keepReason;
};

/// The tab to unload now, if any: the least recently active of those idle
/// past `policy.idleMs`, or, when `availableFraction` is below
/// `policy.pressureFraction`, of those idle past `policy.pressureIdleMs`.
/// One tab per call: the caller waits for its memory to go before the next.
/// `availableFraction` < 0 means unknown (no pressure rule).
std::optional<int> pickTabToUnload(const std::vector<TabState>& tabs, double nowMs, double availableFraction,
                                   const Policy& policy = {});

/// MemAvailable / MemTotal from the text of /proc/meminfo; -1 if either is missing
double availableFractionFromMeminfo(const std::string& meminfo);

/// The system's available memory as a fraction of all of it (Linux: /proc/meminfo); -1 if unknown
double availableMemoryFraction();

} // namespace ZepraBrowser::TabUnloading
