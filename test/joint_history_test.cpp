// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * joint_history_test.cpp - the session history steps of a tab's page and its
 * frames in one list (source/integration/joint_history.cpp)
 */

#include <gtest/gtest.h>

#include "joint_history.hpp"

#include <climits>
#include <cstddef>
#include <string>
#include <vector>

using ZepraBrowser::JointHistory;
using Moves = JointHistory::Moves;

namespace {
constexpr int kPage = 1, kFrame = 7, kOther = 8;
}

TEST(JointHistory, StartsWithNowhereToGo) {
    JointHistory history;
    EXPECT_EQ(history.size(), 0u);
    for (int delta : {-1, 0, 1, INT_MIN, INT_MAX}) {
        EXPECT_FALSE(history.canGo(delta)) << delta;
        EXPECT_TRUE(history.go(delta).empty()) << delta;
    }
}

TEST(JointHistory, StepsGoBackInTheOrderTheyWereMade) {
    JointHistory history;
    for (int page : {kPage, kFrame, kPage}) EXPECT_EQ(history.push(page), 0);
    EXPECT_EQ(history.size(), 3u);
    EXPECT_FALSE(history.canGo(1));
    EXPECT_EQ(history.go(-1), (Moves{{kPage, -1}}));
    EXPECT_EQ(history.go(-1), (Moves{{kFrame, -1}}));
    EXPECT_EQ(history.behind(), 1u);
    EXPECT_EQ(history.ahead(), 2u);
    EXPECT_EQ(history.go(1), (Moves{{kFrame, 1}}));
    EXPECT_EQ(history.go(-2), (Moves{{kFrame, -1}, {kPage, -1}}));
    EXPECT_FALSE(history.canGo(-1));
}

TEST(JointHistory, StepsOfOnePageAddUp) {
    JointHistory history;
    for (int page : {kPage, kFrame, kPage, kPage}) history.push(page);
    EXPECT_EQ(history.moves(-4), (Moves{{kPage, -3}, {kFrame, -1}}));
    EXPECT_EQ(history.behind(), 4u);   // only looked at
    EXPECT_EQ(history.go(-4), (Moves{{kPage, -3}, {kFrame, -1}}));
    EXPECT_EQ(history.go(3), (Moves{{kPage, 2}, {kFrame, 1}}));
}

TEST(JointHistory, TooFarMovesNothing) {
    JointHistory history;
    history.push(kPage);
    history.push(kFrame);
    history.go(-1);
    EXPECT_TRUE(history.go(-2).empty());
    EXPECT_TRUE(history.go(2).empty());
    EXPECT_EQ(history.behind(), 1u);
    EXPECT_EQ(history.ahead(), 1u);
}

TEST(JointHistory, APushDropsTheStepsAheadOfEveryPage) {
    JointHistory history;
    for (int page : {kPage, kFrame, kOther}) history.push(page);
    history.go(-2);
    history.push(kPage);
    EXPECT_EQ(history.size(), 2u);
    EXPECT_FALSE(history.canGo(1));
    EXPECT_EQ(history.go(-2), (Moves{{kPage, -2}}));
}

TEST(JointHistory, AForgottenPageTakesItsStepsAlong) {
    JointHistory history;
    for (int page : {kFrame, kPage, kFrame, kOther, kFrame}) history.push(page);
    history.go(-2);   // before the step of kOther
    history.forget(kFrame);
    EXPECT_EQ(history.size(), 2u);
    EXPECT_EQ(history.behind(), 1u);
    EXPECT_EQ(history.moves(-1), (Moves{{kPage, -1}}));
    EXPECT_EQ(history.moves(1), (Moves{{kOther, 1}}));
    history.forget(99);
    EXPECT_EQ(history.size(), 2u);
}

TEST(JointHistory, TheOldestStepGoesWhenThereAreTooMany) {
    JointHistory history;
    history.push(kFrame);
    for (size_t i = 1; i < JointHistory::kMostSteps; ++i) EXPECT_EQ(history.push(kPage), 0);
    EXPECT_EQ(history.push(kOther), kFrame);
    EXPECT_EQ(history.push(kOther), kPage);
    EXPECT_EQ(history.size(), JointHistory::kMostSteps);
    EXPECT_FALSE(history.canGo(1));
}

TEST(JointHistory, Clear) {
    JointHistory history;
    history.push(kPage);
    history.clear();
    EXPECT_EQ(history.size(), 0u);
    EXPECT_FALSE(history.canGo(-1));
}

// --- The pages around the one a tab shows ---------------------------------

namespace {

using ZepraBrowser::PagesAround;
using Pages = std::vector<ZepraBrowser::UserData::SessionPage>;

Pages pages(const std::string& names) {
    Pages list;
    for (char name : names) list.push_back({std::string(1, name), "", 0});
    return list;
}

/// Each side in the order of the history, with the page shown in between
std::string shown(const PagesAround& around) {
    std::string text;
    for (const auto& page : around.back) text += page.url;
    text += '|';
    for (auto it = around.forward.rbegin(); it != around.forward.rend(); ++it) text += it->url;
    return text;
}

}  // namespace

// The page shown is c, of a document that made bcd; a is before it, and yz are after it
TEST(PagesAround, TheEntriesAPageMadeStayWhenItIsLeft) {
    const PagesAround around{pages("a"), pages("zy")};
    const Pages own = pages("bcd");
    EXPECT_EQ(shown(ZepraBrowser::withOwnEntries(around, own, 1)), "ab|dyz");
    EXPECT_EQ(shown(ZepraBrowser::afterMove(around, own, 1, {true, 0})), "abc|");
    EXPECT_EQ(shown(ZepraBrowser::afterMove(around, own, 1, {false, 0})), "ab|dyz");   // replaced, or reloaded
    EXPECT_EQ(shown(ZepraBrowser::afterMove(around, own, 1, {false, -1})), "|bcdyz");
    EXPECT_EQ(shown(ZepraBrowser::afterMove(around, own, 1, {false, 1})), "abcd|z");
    EXPECT_EQ(shown(ZepraBrowser::afterMove(around, own, 1, {false, 2})), "abcdy|");
}

TEST(PagesAround, APageWithoutEntriesOfItsOwn) {
    const PagesAround around{pages("ab"), pages("d")};
    EXPECT_EQ(shown(ZepraBrowser::afterMove(around, pages("c"), 0, {true, 0})), "abc|");
    EXPECT_EQ(shown(ZepraBrowser::afterMove(around, pages("c"), 0, {false, -2})), "|bcd");
    EXPECT_EQ(shown(ZepraBrowser::afterMove(around, pages("c"), 0, {false, 1})), "abc|");
    EXPECT_EQ(shown(ZepraBrowser::afterMove(around, pages("c"), 0, {false, -3})), "ab|d");   // there is no such page
    // A new tab showed none before
    EXPECT_EQ(shown(ZepraBrowser::afterMove({}, Pages(1), 0, {true, 0})), "|");
}

TEST(PagesAround, TheFarthestPagesGoWhenThereAreTooMany) {
    PagesAround around{pages(std::string(100, 'x')), {}};
    around.back.back().url = "last";
    const PagesAround after = ZepraBrowser::afterMove(around, pages("c"), 0, {true, 0});
    ASSERT_EQ(after.back.size(), 100u);
    EXPECT_EQ(after.back[98].url, "last");
    EXPECT_EQ(after.back[99].url, "c");
}
