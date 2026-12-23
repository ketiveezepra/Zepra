// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// Release 1 performance pieces: frame scheduling, ZEPRA_LOG parsing and the
// fetch pool's done hook.

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

#include "fetch_pool.hpp"
#include "frame_scheduler.hpp"
#include "zepra_log.hpp"

using namespace ZepraBrowser;

// ---------------------------------------------------------------------------
// Frame scheduling
// ---------------------------------------------------------------------------

TEST(FrameSchedule, AnimatingWantsTheNextFrameNow) {
    FrameSchedule::Demand demand;
    demand.animating = true;
    demand.nextDeadlineMs = 5000;
    EXPECT_EQ(FrameSchedule::delayUntilNextFrame(demand, 1000), 0);
}

TEST(FrameSchedule, IdleWaitsForTheRefreshInterval) {
    FrameSchedule::Demand demand;
    EXPECT_DOUBLE_EQ(FrameSchedule::delayUntilNextFrame(demand, 1000), FrameSchedule::kIdleRefreshMs);
}

TEST(FrameSchedule, TimerDeadlineComesFirst) {
    FrameSchedule::Demand demand;
    demand.nextDeadlineMs = 1250;
    EXPECT_DOUBLE_EQ(FrameSchedule::delayUntilNextFrame(demand, 1000), 250);
    // A timer already due: now
    demand.nextDeadlineMs = 900;
    EXPECT_EQ(FrameSchedule::delayUntilNextFrame(demand, 1000), 0);
}

TEST(FrameSchedule, CaretWakesAtItsNextFlip) {
    FrameSchedule::Demand demand;
    demand.caretShown = true;
    demand.caretEpochMs = 1000;
    EXPECT_DOUBLE_EQ(FrameSchedule::delayUntilNextFrame(demand, 1100), 400);
    EXPECT_DOUBLE_EQ(FrameSchedule::delayUntilNextFrame(demand, 1600), 400);
    EXPECT_TRUE(FrameSchedule::caretLit(1100, 1000));
    EXPECT_FALSE(FrameSchedule::caretLit(1600, 1000));
    EXPECT_TRUE(FrameSchedule::caretLit(2050, 1000));
    // A restart in the future (clock skew) counts as just restarted
    EXPECT_TRUE(FrameSchedule::caretLit(900, 1000));
}

// ---------------------------------------------------------------------------
// ZEPRA_LOG
// ---------------------------------------------------------------------------

TEST(ZepraLog, ParsesCategories) {
    EXPECT_EQ(Log::parseCategories(""), 0u);
    EXPECT_EQ(Log::parseCategories("net"), (unsigned)Log::Net);
    EXPECT_EQ(Log::parseCategories(" Perf , net "), (unsigned)(Log::Net | Log::Perf));
    EXPECT_EQ(Log::parseCategories("all"), (unsigned)Log::All);
    EXPECT_EQ(Log::parseCategories("bogus"), 0u);
}

// ---------------------------------------------------------------------------
// Fetch pool: each finished job reports (the browser wakes its loop)
// ---------------------------------------------------------------------------

static std::atomic<int> g_jobsDone{0};

TEST(FetchPoolHook, CalledAfterEveryJob) {
    g_jobsDone = 0;
    {
        FetchPool pool(2, 2);
        pool.setJobDoneHook([] { g_jobsDone++; });
        std::atomic<int> ran{0};
        for (int i = 0; i < 5; i++) pool.post("http://a.test", FetchPool::Priority::Normal, [&] { ran++; });
        auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (g_jobsDone < 5 && std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        EXPECT_EQ(ran, 5);
    }
    EXPECT_EQ(g_jobsDone, 5);
}
