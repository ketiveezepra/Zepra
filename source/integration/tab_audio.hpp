// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#pragma once

// Tab sound: which tabs show the speaker in the tab strip, and the autoplay
// policy (whether a page may start playing sound by itself).
//
// A tab counts as playing sound for kHoldMs after its media last did, so the
// speaker does not flicker between two tracks of a playlist. The autoplay
// policy is "block-audio" by default: muted video may start by itself, sound
// needs the user to have used the page (a click or a key) unless the site is
// allowed. No window, DOM or media code here: the browser glue feeds it.

#include <string>
#include <unordered_map>

namespace ZepraBrowser::TabAudio {

/// What the tab strip draws in a tab
enum class Icon { Quiet, Playing, Muted };

/// A muted tab always shows that it is muted (so it can be unmuted);
/// otherwise the speaker shows while the tab plays sound
Icon iconFor(bool tabMuted, bool playingSound);

/// Remembers when each tab last played sound
class AudibleTracker {
public:
    static constexpr double kHoldMs = 2000;
    /// How often a tab's media is asked again
    static constexpr double kRecheckMs = 500;

    /// Whether the tab's sound needs checking again now
    bool due(int tabId, double nowMs) const;
    /// The tab's media was checked at `nowMs`
    void update(int tabId, bool audibleNow, double nowMs);
    /// Played sound within kHoldMs of `nowMs`
    bool recentlyAudible(int tabId, double nowMs) const;
    void forget(int tabId) { tabs_.erase(tabId); }

private:
    struct State {
        double checkedMs = -1e18;
        double audibleMs = -1e18;
    };
    std::unordered_map<int, State> tabs_;
};

/// The browser-wide autoplay setting (Settings::autoplay)
enum class Autoplay { BlockAudio, Allow };
Autoplay autoplayFromString(const std::string& value);   // unknown values: BlockAudio
const char* autoplayToString(Autoplay setting);

/// Whether a page may start playback with sound without a click: the setting
/// allows it, the user allowed the site, the user has used the page, or the
/// page is the browser's own (a media file opened directly, a zepra: page)
bool mayPlayAudible(Autoplay setting, bool siteAllowed, bool pageActivated, bool browserPage);

}  // namespace ZepraBrowser::TabAudio
