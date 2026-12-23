// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * tab_audio_tests.cpp - the tab strip's speaker (which tabs show it, how long
 * it stays), the autoplay policy, and where picture-in-picture windows open
 * and settle on the screen.
 */

#include <gtest/gtest.h>

#include "platform/floating_layout.h"
#include "tab_audio.hpp"

using namespace ZepraBrowser::TabAudio;
namespace FL = NXRender::FloatingLayout;

TEST(TabAudio, IconForMutedAndPlayingTabs) {
    EXPECT_EQ(iconFor(false, false), Icon::Quiet);
    EXPECT_EQ(iconFor(false, true), Icon::Playing);
    EXPECT_EQ(iconFor(true, true), Icon::Muted);
    EXPECT_EQ(iconFor(true, false), Icon::Muted);   // a muted tab can always be unmuted
}

TEST(TabAudio, SpeakerStaysBetweenTracksAndChecksEveryHalfSecond) {
    AudibleTracker t;
    EXPECT_TRUE(t.due(1, 0));
    EXPECT_FALSE(t.recentlyAudible(1, 0));
    t.update(1, true, 1000);
    EXPECT_FALSE(t.due(1, 1200));
    EXPECT_TRUE(t.due(1, 1000 + AudibleTracker::kRecheckMs));
    t.update(1, false, 1500);   // the next track is loading
    EXPECT_TRUE(t.recentlyAudible(1, 1500));
    EXPECT_TRUE(t.recentlyAudible(1, 1000 + AudibleTracker::kHoldMs));
    EXPECT_FALSE(t.recentlyAudible(1, 1001 + AudibleTracker::kHoldMs));
    EXPECT_FALSE(t.recentlyAudible(2, 1500));   // other tabs are their own
    t.forget(1);
    EXPECT_FALSE(t.recentlyAudible(1, 1500));
    // A clock that went back checks again at once
    t.update(3, false, 5000);
    EXPECT_TRUE(t.due(3, 4000));
}

TEST(TabAudio, AutoplayPolicy) {
    EXPECT_EQ(autoplayFromString("allow"), Autoplay::Allow);
    EXPECT_EQ(autoplayFromString("block-audio"), Autoplay::BlockAudio);
    EXPECT_EQ(autoplayFromString("anything"), Autoplay::BlockAudio);
    EXPECT_STREQ(autoplayToString(Autoplay::BlockAudio), "block-audio");
    EXPECT_STREQ(autoplayToString(Autoplay::Allow), "allow");
    EXPECT_FALSE(mayPlayAudible(Autoplay::BlockAudio, false, false, false));
    EXPECT_TRUE(mayPlayAudible(Autoplay::BlockAudio, false, true, false));   // the user used the page
    EXPECT_TRUE(mayPlayAudible(Autoplay::BlockAudio, true, false, false));   // the site is allowed
    EXPECT_TRUE(mayPlayAudible(Autoplay::BlockAudio, false, false, true));   // a media file opened directly
    EXPECT_TRUE(mayPlayAudible(Autoplay::Allow, false, false, false));
}

TEST(FloatingLayout, NewWindowsStackUpFromTheBottomRight) {
    const FL::Box screen{0, 0, 1920, 1080};
    const FL::Box browser{100, 50, 1600, 1000};   // right 1700, bottom 1050
    std::vector<FL::Box> taken;
    FL::Box a = FL::place(screen, browser, 400, 225, taken);
    EXPECT_EQ(a.x, 1700 - 24 - 400);
    EXPECT_EQ(a.y, 1050 - 24 - 225);
    taken.push_back(a);
    FL::Box b = FL::place(screen, browser, 400, 225, taken);
    EXPECT_EQ(b.x, a.x);
    EXPECT_EQ(b.y, a.y - 12 - 225);
    EXPECT_FALSE(FL::overlaps(a, b));
    taken.push_back(b);
    taken.push_back(FL::place(screen, browser, 400, 225, taken));
    taken.push_back(FL::place(screen, browser, 400, 225, taken));
    // The column is full: the next one goes left of it
    FL::Box e = FL::place(screen, browser, 400, 225, taken);
    EXPECT_EQ(e.x, a.x - 400 - 12);
    EXPECT_EQ(e.y, a.y);
    for (const FL::Box& t : taken) EXPECT_FALSE(FL::overlaps(e, t));
}

TEST(FloatingLayout, PlacedOnScreenWhenTheBrowserIsOffIt) {
    const FL::Box screen{0, 0, 1280, 720};
    FL::Box a = FL::place(screen, FL::Box{900, 500, 1000, 800}, 400, 225, {});
    EXPECT_LE(a.x + a.w, screen.w);
    EXPECT_LE(a.y + a.h, screen.h);
    EXPECT_GE(a.x, 0);
    EXPECT_GE(a.y, 0);
}

TEST(FloatingLayout, DroppedWindowsSnapToTheNearestCorner) {
    const FL::Box screen{0, 0, 1920, 1080};
    FL::Box topLeft = FL::snap(screen, FL::Box{300, 200, 400, 225}, {});
    EXPECT_EQ(topLeft.x, 24);
    EXPECT_EQ(topLeft.y, 24);
    FL::Box bottomRight = FL::snap(screen, FL::Box{1300, 700, 400, 225}, {});
    EXPECT_EQ(bottomRight.x, 1920 - 400 - 24);
    EXPECT_EQ(bottomRight.y, 1080 - 225 - 24);
    // That corner is taken: it goes next to the one there
    FL::Box second = FL::snap(screen, FL::Box{1250, 650, 400, 225}, {bottomRight});
    EXPECT_EQ(second.x, bottomRight.x);
    EXPECT_EQ(second.y, bottomRight.y - 12 - 225);
    FL::Box third = FL::snap(screen, FL::Box{200, 100, 400, 225}, {topLeft});
    EXPECT_EQ(third.y, topLeft.y + topLeft.h + 12);
}

TEST(FloatingLayout, NoRoomInTheCornerKeepsTheDropPoint) {
    const FL::Box screen{0, 0, 800, 600};
    std::vector<FL::Box> column{{376, 351, 400, 225}, {376, 114, 400, 225}};
    FL::Box dropped{350, 300, 400, 225};
    FL::Box to = FL::snap(screen, dropped, column);
    EXPECT_EQ(to.x, dropped.x);
    EXPECT_EQ(to.y, dropped.y);
}
