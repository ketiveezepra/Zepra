// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

#include "tab_audio.hpp"

namespace ZepraBrowser::TabAudio {

Icon iconFor(bool tabMuted, bool playingSound) {
    if (tabMuted) return Icon::Muted;
    return playingSound ? Icon::Playing : Icon::Quiet;
}

bool AudibleTracker::due(int tabId, double nowMs) const {
    auto it = tabs_.find(tabId);
    return it == tabs_.end() || nowMs - it->second.checkedMs >= kRecheckMs || nowMs < it->second.checkedMs;
}

void AudibleTracker::update(int tabId, bool audibleNow, double nowMs) {
    State& s = tabs_[tabId];
    s.checkedMs = nowMs;
    if (audibleNow) s.audibleMs = nowMs;
}

bool AudibleTracker::recentlyAudible(int tabId, double nowMs) const {
    auto it = tabs_.find(tabId);
    if (it == tabs_.end()) return false;
    const double since = nowMs - it->second.audibleMs;
    return since >= 0 && since <= kHoldMs;
}

Autoplay autoplayFromString(const std::string& value) {
    return value == "allow" ? Autoplay::Allow : Autoplay::BlockAudio;
}

const char* autoplayToString(Autoplay setting) {
    return setting == Autoplay::Allow ? "allow" : "block-audio";
}

bool mayPlayAudible(Autoplay setting, bool siteAllowed, bool pageActivated, bool browserPage) {
    return setting == Autoplay::Allow || siteAllowed || pageActivated || browserPage;
}

}  // namespace ZepraBrowser::TabAudio
