// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * user_activation_test.cpp - Transient and sticky user activation per tab
 * (1 s, used up by a pop-up), and the script navigation rate limit.
 */

#include <gtest/gtest.h>

#include "user_activation.hpp"

using namespace ZepraBrowser;

namespace {

struct Clock {
    double now = 100000;
    Clock() {
        UA::clearAll();
        UA::setClock([this] { return now; });
    }
    ~Clock() {
        UA::setClock(nullptr);
        UA::clearAll();
    }
};

}  // namespace

TEST(UserActivation, NothingBeforeTheUserActs) {
    Clock clock;
    EXPECT_FALSE(UA::hasTransientActivation(1));
    EXPECT_FALSE(UA::hasBeenActive(1));
    EXPECT_FALSE(UA::consume(1));
}

TEST(UserActivation, TransientLastsOneSecond) {
    Clock clock;
    UA::notifyActivation(1);
    EXPECT_TRUE(UA::hasTransientActivation(1));
    clock.now += UA::kTransientMs - 1;
    EXPECT_TRUE(UA::hasTransientActivation(1));
    clock.now += 1;
    EXPECT_FALSE(UA::hasTransientActivation(1));
    EXPECT_TRUE(UA::hasBeenActive(1));   // sticky stays
    EXPECT_FALSE(UA::consume(1));
}

TEST(UserActivation, ConsumeUsesItUpOnce) {
    Clock clock;
    UA::notifyActivation(3);
    EXPECT_TRUE(UA::consume(3));
    EXPECT_FALSE(UA::hasTransientActivation(3));
    EXPECT_FALSE(UA::consume(3));   // one click, one pop-up
    EXPECT_TRUE(UA::hasBeenActive(3));
    // A new click activates again
    clock.now += 10;
    UA::notifyActivation(3);
    EXPECT_TRUE(UA::consume(3));
}

TEST(UserActivation, PerTab) {
    Clock clock;
    UA::notifyActivation(1);
    EXPECT_TRUE(UA::hasTransientActivation(1));
    EXPECT_FALSE(UA::hasTransientActivation(2));
    EXPECT_FALSE(UA::hasBeenActive(2));
}

TEST(UserActivation, NewPageStartsInactive) {
    Clock clock;
    UA::notifyActivation(1);
    UA::resetForNewPage(1);
    EXPECT_FALSE(UA::hasTransientActivation(1));
    EXPECT_FALSE(UA::hasBeenActive(1));
    UA::notifyActivation(1);
    UA::forget(1);
    EXPECT_FALSE(UA::hasBeenActive(1));
}

TEST(UserActivation, ClockGoingBackIsNotActivation) {
    Clock clock;
    UA::notifyActivation(1);
    clock.now -= 5000;
    EXPECT_FALSE(UA::hasTransientActivation(1));
}

TEST(RateLimiter, SlidingWindow) {
    UA::RateLimiter limit(3, 1000);
    EXPECT_TRUE(limit.allow(0));
    EXPECT_TRUE(limit.allow(100));
    EXPECT_TRUE(limit.allow(200));
    EXPECT_FALSE(limit.allow(300));
    EXPECT_EQ(limit.count(300), 3u);
    EXPECT_FALSE(limit.allow(999));
    EXPECT_TRUE(limit.allow(1000));   // the first fell out
    EXPECT_EQ(limit.count(1000), 3u);
    limit.reset();
    EXPECT_EQ(limit.count(1000), 0u);
}

TEST(RateLimiter, ScriptNavigationsPerTab) {
    Clock clock;
    for (size_t i = 0; i < UA::kScriptNavigationLimit; ++i) {
        ASSERT_TRUE(UA::allowScriptNavigation(7)) << i;
        clock.now += 1;
    }
    EXPECT_FALSE(UA::allowScriptNavigation(7));
    EXPECT_TRUE(UA::allowScriptNavigation(8));   // another tab
    // A new page in the same tab is still the same run (a redirect loop)
    UA::resetForNewPage(7);
    EXPECT_FALSE(UA::allowScriptNavigation(7));
    clock.now += UA::kScriptNavigationWindowMs;
    EXPECT_TRUE(UA::allowScriptNavigation(7));
}
