// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * stamped_cache_tests.cpp - The cache behind the page fonts: after a page has
 * closed, what no open page uses is freed and the rest stays.
 */

#include <gtest/gtest.h>

#include "stamped_cache.h"

using ZepraBrowser::StampedCache;

namespace {
struct Counted {
    static inline int alive = 0;
    Counted() { ++alive; }
    ~Counted() { --alive; }
};
}

TEST(StampedCache, DropsWhatWasNotUsedSinceTheMark) {
    StampedCache<Counted> cache;
    cache.put("closed page", std::make_unique<Counted>());
    Counted* kept = cache.put("open page", std::make_unique<Counted>());
    cache.mark();
    ASSERT_NE(cache.find("open page"), nullptr);
    cache.put("loaded meanwhile", std::make_unique<Counted>());
    EXPECT_EQ(cache.dropUnused(), 1u);
    EXPECT_EQ(Counted::alive, 2);
    EXPECT_EQ(cache.find("closed page"), nullptr);
    ASSERT_NE(cache.find("open page"), nullptr);
    EXPECT_EQ(cache.find("open page")->get(), kept);  // not made again
    EXPECT_NE(cache.find("loaded meanwhile"), nullptr);
}

TEST(StampedCache, ASharedValueLivesAsLongAsAKeyUsesIt) {
    StampedCache<Counted> cache;
    auto shared = std::make_shared<Counted>();
    Counted* value = shared.get();
    cache.put("a", shared);
    cache.put("b", std::move(shared));
    cache.mark();
    ASSERT_NE(cache.find("b"), nullptr);
    EXPECT_EQ(cache.dropUnused(), 1u);
    EXPECT_EQ(Counted::alive, 1);
    ASSERT_NE(cache.find("b"), nullptr);
    EXPECT_EQ(cache.find("b")->get(), value);
    cache.mark();
    EXPECT_EQ(cache.dropUnused(), 1u);
    EXPECT_EQ(Counted::alive, 0);
}

TEST(StampedCache, KeepsEverythingWithoutAMark) {
    StampedCache<Counted> cache;
    cache.put("a", std::make_unique<Counted>());
    EXPECT_EQ(cache.dropUnused(), 0u);
    EXPECT_EQ(cache.size(), 1u);
}

TEST(StampedCache, AFailedLookupIsAnEntryToo) {
    StampedCache<Counted> cache;
    EXPECT_EQ(cache.put("no such font", nullptr), nullptr);
    ASSERT_NE(cache.find("no such font"), nullptr);
    EXPECT_EQ(cache.find("no such font")->get(), nullptr);
    cache.mark();
    EXPECT_EQ(cache.dropUnused(), 1u);
    EXPECT_EQ(cache.find("no such font"), nullptr);
}
