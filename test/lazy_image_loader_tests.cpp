// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file lazy_image_loader_tests.cpp
 * @brief LazyImageLoader: one fetch per URL, failures remembered for the page
 *        load, cancelled boxes left alone. Images come from file:// URLs.
 */

#include <gtest/gtest.h>

#include "layout_engine.h"
#include "lazy_image_loader.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <list>
#include <string>
#include <thread>
#include <unistd.h>

// The loader marks table columns for measuring again (layout_table.cpp)
namespace ZepraBrowser {
void invalidateIntrinsicWidths() {}
}

namespace {

using ZepraBrowser::LayoutBox;
using ZepraBrowser::LazyImageLoader;
namespace fs = std::filesystem;

// A 2x2 24-bit BMP (stb_image decodes it)
std::string writeBmp(const fs::path& path) {
    const unsigned char bmp[] = {
        'B', 'M', 70, 0, 0, 0, 0, 0, 0, 0, 54, 0, 0, 0,          // file header
        40, 0, 0, 0, 2, 0, 0, 0, 2, 0, 0, 0, 1, 0, 24, 0,         // info header
        0, 0, 0, 0, 16, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 255, 0, 255, 0, 0, 0,                               // row 1 + padding
        255, 0, 0, 255, 255, 255, 0, 0,                           // row 2 + padding
    };
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(bmp), sizeof(bmp));
    return "file://" + path.string();
}

class LazyImageLoaderTest : public ::testing::Test {
protected:
    void SetUp() override {
        dir_ = fs::temp_directory_path() / ("zepra-lazy-loader-" + std::to_string(::getpid()) + "-" +
                                            ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::create_directories(dir_);
        loader_.setTextureCreator([this](int, int, const uint8_t*) { return ++textures_; });
    }
    void TearDown() override {
        loader_.stop();
        fs::remove_all(dir_);
    }

    // Polls like the render loop until `done` holds (or 5 s pass)
    template <typename Done>
    bool pollUntil(Done done) {
        auto end = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        std::vector<ZepraBrowser::ImageResult> results;
        while (std::chrono::steady_clock::now() < end) {
            loader_.pollCompleted(results, 0);
            if (done()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return false;
    }

    // Lets the workers drain the queue, then one more poll
    void settle() {
        std::vector<ZepraBrowser::ImageResult> results;
        for (int i = 0; i < 40; i++) {
            loader_.pollCompleted(results, 0);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }

    fs::path dir_;
    LazyImageLoader loader_;
    std::atomic<uint32_t> textures_{0};
};

TEST_F(LazyImageLoaderTest, SameUrlForManyBoxesIsFetchedOnce) {
    const std::string url = writeBmp(dir_ / "a.bmp");
    std::list<LayoutBox> boxes(6);
    for (LayoutBox& box : boxes) loader_.queueImage(&box, url, 0, 1);
    loader_.start(3);
    ASSERT_TRUE(pollUntil([&] {
        for (const LayoutBox& box : boxes)
            if (!box.textureId) return false;
        return true;
    }));
    EXPECT_EQ(loader_.fetchCount(), 1u);
    EXPECT_EQ(textures_.load(), 1u);
    for (const LayoutBox& box : boxes) EXPECT_EQ(box.naturalWidth, 2.0f);
}

TEST_F(LazyImageLoaderTest, RelayoutAfterLoadUsesTheCache) {
    const std::string url = writeBmp(dir_ / "b.bmp");
    loader_.start(2);
    LayoutBox first;
    loader_.queueImage(&first, url, 0, 1);
    ASSERT_TRUE(pollUntil([&] { return first.textureId != 0; }));
    // A relayout: the old tree's loads are cancelled, the new box asks again
    loader_.cancelTab(1);
    LayoutBox second;
    loader_.queueImage(&second, url, 0, 1);
    EXPECT_EQ(second.textureId, first.textureId);   // answered from the cache at once
    EXPECT_EQ(loader_.fetchCount(), 1u);
}

TEST_F(LazyImageLoaderTest, FailedUrlIsNotFetchedAgainInTheSamePageLoad) {
    const std::string url = "file://" + (dir_ / "missing.png").string();
    loader_.start(2);
    LayoutBox first;
    loader_.queueImage(&first, url, 0, 1);
    ASSERT_TRUE(pollUntil([&] { return first.text == "[IMG: Not Found]"; }));
    EXPECT_EQ(loader_.fetchCount(), 1u);

    LayoutBox second;   // the next layout's box: the placeholder at once
    loader_.queueImage(&second, url, 0, 1);
    EXPECT_EQ(second.text, "[IMG: Not Found]");
    settle();
    EXPECT_EQ(loader_.fetchCount(), 1u);

    // A new page load tries again
    loader_.newPageLoad();
    LayoutBox third;
    loader_.queueImage(&third, url, 0, 1);
    ASSERT_TRUE(pollUntil([&] { return third.text == "[IMG: Not Found]"; }));
    EXPECT_EQ(loader_.fetchCount(), 2u);
}

TEST_F(LazyImageLoaderTest, CancelledBoxIsNotWritten) {
    const std::string url = writeBmp(dir_ / "c.bmp");
    const std::string missing = "file://" + (dir_ / "missing.png").string();
    LayoutBox image, failing, waiting;
    loader_.queueImage(&image, url, 0, 1);
    loader_.queueImage(&failing, missing, 0, 1);
    loader_.queueImage(&waiting, url, 0, 1);   // would wait for the first fetch
    loader_.start(2);
    // The tree those boxes belong to is replaced before anything arrives
    loader_.cancelTab(1);
    image.text = failing.text = waiting.text = "freed";
    settle();
    EXPECT_EQ(image.text, "freed");
    EXPECT_EQ(image.textureId, 0u);
    EXPECT_EQ(failing.text, "freed");
    EXPECT_EQ(waiting.text, "freed");
    EXPECT_EQ(waiting.textureId, 0u);
}

TEST_F(LazyImageLoaderTest, RequestQueuedWhileFetchRunsGetsTheImage) {
    const std::string url = writeBmp(dir_ / "d.bmp");
    loader_.start(1);
    LayoutBox first;
    loader_.queueImage(&first, url, 0, 1);
    // Queued before the first image reached the cache: the same fetch answers it
    LayoutBox second;
    loader_.queueImage(&second, url, 0, 1);
    ASSERT_TRUE(pollUntil([&] { return first.textureId && second.textureId; }));
    EXPECT_EQ(second.textureId, first.textureId);
    EXPECT_EQ(loader_.fetchCount(), 1u);
}

} // namespace

// A closed or unloaded tab gives up the images only it used (step 1.4l): their
// textures come back to be destroyed, and the cache forgets them; an image
// another tab also uses stays
TEST_F(LazyImageLoaderTest, ReleasingATabReturnsTheTexturesOnlyItUsed) {
    const std::string shared = writeBmp(dir_ / "shared.bmp");
    const std::string own = writeBmp(dir_ / "own.bmp");
    loader_.start(2);
    LayoutBox a1, a2, b1;
    loader_.queueImage(&a1, shared, 0, 1);
    loader_.queueImage(&a2, own, 0, 1);
    ASSERT_TRUE(pollUntil([&] { return a1.textureId != 0 && a2.textureId != 0; }));
    loader_.queueImage(&b1, shared, 0, 2);   // tab 2: from the cache
    EXPECT_EQ(b1.textureId, a1.textureId);

    loader_.cancelTab(1);
    std::vector<uint32_t> released = loader_.releaseTab(1);
    ASSERT_EQ(released.size(), 1u);
    EXPECT_EQ(released[0], a2.textureId);

    // Tab 1 loads again: its own image is fetched again, the shared one is still cached
    LayoutBox again, sharedAgain;
    loader_.queueImage(&sharedAgain, shared, 0, 1);
    EXPECT_EQ(sharedAgain.textureId, a1.textureId);
    loader_.queueImage(&again, own, 0, 1);
    ASSERT_TRUE(pollUntil([&] { return again.textureId != 0; }));
    EXPECT_EQ(loader_.fetchCount(), 3u);

    // Both tabs gone: everything comes back; an unknown tab (-1) or a tab with nothing gives nothing
    std::vector<uint32_t> fromTab1 = loader_.releaseTab(1);
    EXPECT_EQ(fromTab1.size(), 1u);   // its own image; the shared one is still tab 2's
    std::vector<uint32_t> fromTab2 = loader_.releaseTab(2);
    ASSERT_EQ(fromTab2.size(), 1u);
    EXPECT_EQ(fromTab2[0], a1.textureId);
    EXPECT_TRUE(loader_.releaseTab(2).empty());
    EXPECT_TRUE(loader_.releaseTab(-1).empty());
}
