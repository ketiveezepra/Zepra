// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

/**
 * @file source_code_tests.cpp
 * @brief A script's text: scripts with the same text share one copy of it
 */

#include <gtest/gtest.h>

#include "frontend/source_code.hpp"

#include <memory>
#include <string>
#include <thread>
#include <vector>

using Zepra::Frontend::SourceCode;

namespace {
std::string longText(const std::string& end) { return std::string(4 * SourceCode::kSharedBytes, ' ') + end; }
}

TEST(SourceCodeText, SameTextIsHeldOnce) {
    const auto first = SourceCode::fromString(longText("a()"), "one.js");
    const auto second = SourceCode::fromString(longText("a()"), "two.js");
    EXPECT_EQ(first->shared(), second->shared());
    EXPECT_EQ(first->filename(), "one.js");
    EXPECT_EQ(second->filename(), "two.js");
}

TEST(SourceCodeText, OtherTextIsItsOwn) {
    const auto first = SourceCode::fromString(longText("a()"));
    const auto second = SourceCode::fromString(longText("b()"));
    EXPECT_NE(first->shared(), second->shared());
    EXPECT_EQ(second->content(), longText("b()"));
}

TEST(SourceCodeText, GoesWithItsLastUser) {
    auto source = SourceCode::fromString(longText("gone()"));
    const std::weak_ptr<const std::string> text = source->shared();
    std::shared_ptr<const std::string> function = source->shared();   // as a function keeps it
    source.reset();
    EXPECT_FALSE(text.expired());
    function.reset();
    EXPECT_TRUE(text.expired());
    EXPECT_EQ(SourceCode::fromString(longText("gone()"))->content(), longText("gone()"));
}

TEST(SourceCodeText, ThreadsShareSafely) {
    std::vector<std::thread> threads;
    std::vector<int> wrong(4, 0);
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([t, &wrong] {
            for (int i = 0; i < 2000; ++i) {
                const std::string text = longText(std::to_string(i % 300));
                if (SourceCode::fromString(text)->content() != text) ++wrong[t];
            }
        });
    }
    for (auto& thread : threads) thread.join();
    EXPECT_EQ(wrong, std::vector<int>(4, 0));
}
