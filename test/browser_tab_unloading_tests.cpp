// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// Which background tab unloads, and when (plan step 1.4l; the owner's rules of 2026-12-18)

#include <gtest/gtest.h>

#include "tab_unloading.hpp"

using namespace ZepraBrowser::TabUnloading;

namespace {

constexpr double kMinute = 60 * 1000.0;

TabState tab(int id, double lastActiveMs, bool active = false) {
    TabState t;
    t.id = id;
    t.active = active;
    t.loaded = true;
    t.lastActiveMs = lastActiveMs;
    return t;
}

} // namespace

TEST(TabUnloading, ATabUnloadsTenMinutesAfterItWasLastActive) {
    const double now = 100 * kMinute;
    std::vector<TabState> tabs = {tab(1, now, true), tab(2, now - 9.9 * kMinute)};
    EXPECT_EQ(pickTabToUnload(tabs, now, 0.5), std::nullopt);
    tabs[1].lastActiveMs = now - 10 * kMinute;
    EXPECT_EQ(pickTabToUnload(tabs, now, 0.5), 2);
}

TEST(TabUnloading, TheLeastRecentlyActiveGoesFirstOneAtATime) {
    const double now = 100 * kMinute;
    std::vector<TabState> tabs = {tab(1, now, true), tab(2, now - 20 * kMinute), tab(3, now - 40 * kMinute),
                                  tab(4, now - 30 * kMinute)};
    EXPECT_EQ(pickTabToUnload(tabs, now, 0.5), 3);
    tabs[2].loaded = false;   // unloaded
    EXPECT_EQ(pickTabToUnload(tabs, now, 0.5), 4);
}

TEST(TabUnloading, TheActiveTabALoadingTabAndAKeptTabStay) {
    const double now = 100 * kMinute;
    std::vector<TabState> tabs = {tab(1, 0, true), tab(2, 0), tab(3, 0)};
    tabs[1].loading = true;
    tabs[2].keepReason = "playing media";
    EXPECT_EQ(pickTabToUnload(tabs, now, 0.01), std::nullopt);
    tabs[2].keepReason.clear();
    EXPECT_EQ(pickTabToUnload(tabs, now, 0.5), 3);
}

TEST(TabUnloading, UnderMemoryPressureATabIdleAMinuteUnloads) {
    const double now = 100 * kMinute;
    std::vector<TabState> tabs = {tab(1, now, true), tab(2, now - 2 * kMinute), tab(3, now - 0.5 * kMinute)};
    EXPECT_EQ(pickTabToUnload(tabs, now, 0.15), std::nullopt);    // 15 % available: no pressure
    EXPECT_EQ(pickTabToUnload(tabs, now, 0.149), 2);              // under 15 %
    tabs[1].loaded = false;
    EXPECT_EQ(pickTabToUnload(tabs, now, 0.10), std::nullopt);    // tab 3: idle only 30 s
    EXPECT_EQ(pickTabToUnload(tabs, now, -1), std::nullopt);      // unknown: the idle rule only
}

TEST(TabUnloading, AvailableMemoryFromMeminfo) {
    EXPECT_DOUBLE_EQ(availableFractionFromMeminfo("MemTotal:       16000000 kB\n"
                                                  "MemFree:         1000000 kB\n"
                                                  "MemAvailable:    4000000 kB\n"
                                                  "Buffers:          200000 kB\n"),
                     0.25);
    EXPECT_EQ(availableFractionFromMeminfo("MemTotal: 16000000 kB\n"), -1);
    EXPECT_EQ(availableFractionFromMeminfo(""), -1);
#if defined(__linux__)
    const double now = availableMemoryFraction();
    EXPECT_GT(now, 0.0);
    EXPECT_LE(now, 1.0);
#endif
}
