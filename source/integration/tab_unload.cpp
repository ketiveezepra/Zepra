// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#include "tab_unload.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace ZepraBrowser::TabUnload {

const char* keptBecause(const TabState& tab) {
    if (tab.active) return "it is the one in front";
    if (!tab.hasPage) return "it has none";
    if (tab.loading) return "it is loading";
    if (tab.playingMedia) return "it plays";
    if (tab.unsavedInput) return "the user typed in it";
    if (tab.fromPost) return "it answers a form";
    if (tab.openWebSocket) return "a WebSocket is open";
    return nullptr;
}

bool canUnload(const TabState& tab) { return !keptBecause(tab); }

bool answersUser(const Post& post) {
    return post.userActed || !post.toOwnAddress;
}

bool underPressure(const Memory& memory, const Options& options) {
    return memory.totalKb > 0 &&
           static_cast<double>(memory.availableKb) < options.pressureAvailable * static_cast<double>(memory.totalKb);
}

std::vector<int> choose(const std::vector<TabState>& tabs, const Memory& memory, const Options& options) {
    std::vector<int> ids;
    const TabState* longestIdle = nullptr;
    for (const TabState& tab : tabs) {
        if (!canUnload(tab)) continue;
        if (tab.idleMs >= options.idleLimitMs) {
            ids.push_back(tab.id);
        } else if (tab.idleMs >= options.pressureIdleMs && (!longestIdle || tab.idleMs > longestIdle->idleMs)) {
            longestIdle = &tab;
        }
    }
    if (ids.empty() && longestIdle && underPressure(memory, options)) ids.push_back(longestIdle->id);
    return ids;
}

Memory parseMeminfo(const std::string& text) {
    Memory memory;
    std::istringstream in(text);
    std::string key, rest;
    uint64_t kb = 0;
    bool haveAvailable = false;
    while (in >> key >> kb) {
        std::getline(in, rest);
        if (key == "MemTotal:") memory.totalKb = kb;
        else if (key == "MemAvailable:") { memory.availableKb = kb; haveAvailable = true; }
    }
    return haveAvailable ? memory : Memory{};
}

Memory systemMemory() {
#if defined(__linux__)
    std::ifstream file("/proc/meminfo");
    std::stringstream text;
    text << file.rdbuf();
    return parseMeminfo(text.str());
#else
    return {};
#endif
}

Options optionsFromEnvironment() {
    Options options;
    if (const char* seconds = std::getenv("ZEPRA_TAB_UNLOAD_S")) {
        double value = std::atof(seconds);
        if (value > 0) {
            options.idleLimitMs = value * 1000;
            options.pressureIdleMs = std::min(options.pressureIdleMs, options.idleLimitMs);
        }
    }
    return options;
}

} // namespace ZepraBrowser::TabUnload
