// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

#include "tab_unloading.hpp"

#include <algorithm>
#include <fstream>
#include <sstream>

namespace ZepraBrowser::TabUnloading {

std::optional<int> pickTabToUnload(const std::vector<TabState>& tabs, double nowMs, double availableFraction,
                                   const Policy& policy) {
    const bool pressure = availableFraction >= 0 && availableFraction < policy.pressureFraction;
    const double needIdle = pressure ? std::min(policy.idleMs, policy.pressureIdleMs) : policy.idleMs;
    const TabState* oldest = nullptr;
    for (const TabState& tab : tabs) {
        if (tab.active || !tab.loaded || tab.loading || !tab.keepReason.empty()) continue;
        if (nowMs - tab.lastActiveMs < needIdle) continue;
        if (!oldest || tab.lastActiveMs < oldest->lastActiveMs) oldest = &tab;
    }
    if (!oldest) return std::nullopt;
    return oldest->id;
}

double availableFractionFromMeminfo(const std::string& meminfo) {
    std::istringstream in(meminfo);
    std::string key;
    double total = -1, available = -1, value = 0;
    std::string unit;
    while (in >> key >> value) {
        std::getline(in, unit);
        if (key == "MemTotal:") total = value;
        else if (key == "MemAvailable:") available = value;
    }
    if (total <= 0 || available < 0) return -1;
    return available / total;
}

double availableMemoryFraction() {
#if defined(__linux__)
    std::ifstream file("/proc/meminfo");
    if (!file) return -1;
    std::stringstream text;
    text << file.rdbuf();
    return availableFractionFromMeminfo(text.str());
#else
    return -1;
#endif
}

} // namespace ZepraBrowser::TabUnloading
