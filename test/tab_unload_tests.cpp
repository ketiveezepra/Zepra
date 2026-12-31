// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
// Which background tabs are unloaded: idle time, memory pressure, and the
// tabs that never are.

#include <gtest/gtest.h>

#include "tab_unload.hpp"

using namespace ZepraBrowser::TabUnload;

namespace {

constexpr double kMinute = 60 * 1000;
const Memory kPlenty{32000000, 16000000};
const Memory kLow{32000000, 3000000};

TabState tab(int id, double idleMinutes) {
    TabState t;
    t.id = id;
    t.idleMs = idleMinutes * kMinute;
    t.hasPage = true;
    return t;
}

TEST(TabUnload, IdleTabsPastTheLimit) {
    EXPECT_EQ(choose({tab(1, 9.9), tab(2, 10), tab(3, 60)}, kPlenty, {}), (std::vector<int>{2, 3}));
}

TEST(TabUnload, ProtectedTabsStayUnderAnyCondition) {
    for (bool TabState::*reason : {&TabState::active, &TabState::loading, &TabState::playingMedia,
                                   &TabState::unsavedInput, &TabState::fromPost, &TabState::openWebSocket}) {
        TabState t = tab(1, 600);
        t.*reason = true;
        EXPECT_TRUE(choose({t}, kPlenty, {}).empty());
        EXPECT_TRUE(choose({t}, kLow, {}).empty());
        t.*reason = false;   // once the reason ends it may go
        EXPECT_EQ(choose({t}, kPlenty, {}), std::vector<int>{1});
    }
    TabState unloaded = tab(1, 600);
    unloaded.hasPage = false;
    EXPECT_TRUE(choose({unloaded}, kLow, {}).empty());
}

// A site's check of the browser posts back to the address the user asked for; a payment's steps do not
TEST(TabUnload, OnlyAFormSentBackToItsOwnUntouchedPageIsNotTheUsers) {
    EXPECT_FALSE(answersUser({false, true}));
    EXPECT_TRUE(answersUser({true, true}));     // filled in, or reached by a click on "Pay"
    EXPECT_TRUE(answersUser({false, false}));   // on to another address
    EXPECT_TRUE(answersUser({}));               // nothing known: kept
}

TEST(TabUnload, PressureTakesTheLongestIdleOneAtATime) {
    EXPECT_EQ(choose({tab(1, 2), tab(2, 5), tab(3, 3)}, kLow, {}), std::vector<int>{2});
    EXPECT_TRUE(choose({tab(1, 2), tab(2, 5)}, kPlenty, {}).empty());
    EXPECT_TRUE(choose({tab(1, 0.5)}, kLow, {}).empty());   // just left
    EXPECT_TRUE(choose({tab(1, 5)}, Memory{}, {}).empty()); // memory not known
}

TEST(TabUnload, Meminfo) {
    Memory m = parseMeminfo("MemTotal:       31828164 kB\nMemFree:          978232 kB\n"
                            "MemAvailable:   15895908 kB\nHugePages_Total:       0\nHugepagesize:       2048 kB\n");
    EXPECT_EQ(m.totalKb, 31828164u);
    EXPECT_EQ(m.availableKb, 15895908u);
    EXPECT_FALSE(underPressure(m, {}));
    EXPECT_FALSE(underPressure(parseMeminfo("MemTotal: 100 kB\n"), {}));   // no MemAvailable: not known
}

} // namespace
