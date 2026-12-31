// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file lazy_image_loader_tests.cpp
 * @brief LazyImageLoader: one fetch per URL, failures remembered for the page
 *        load, cancelled boxes left alone, documents kept apart. The fetcher
 *        here reads file:// URLs.
 */

#include <gtest/gtest.h>

#include "layout_engine.h"
#include "lazy_image_loader.h"
#include "network_recorder.hpp"   // setCacheDisabled()

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <list>
#include <map>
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

// A black 24-bit BMP of any size
std::string writeBigBmp(const fs::path& path, int width, int height) {
    const uint32_t row = (uint32_t)(width * 3 + 3) / 4 * 4, size = 54 + row * (uint32_t)height;
    std::string bmp(size, '\0');
    auto put = [&](size_t at, uint32_t value) { std::memcpy(&bmp[at], &value, 4); };
    bmp[0] = 'B';
    bmp[1] = 'M';
    put(2, size);
    put(10, 54);
    put(14, 40);
    put(18, (uint32_t)width);
    put(22, (uint32_t)height);
    bmp[26] = 1;
    bmp[28] = 24;
    std::ofstream(path, std::ios::binary).write(bmp.data(), (std::streamsize)bmp.size());
    return "file://" + path.string();
}

// A 1x1 GIF of two frames
std::string writeGif(const fs::path& path) {
    const std::string frame("\x21\xF9\x04\x00\x0A\x00\x00\x00\x2C\0\0\0\0\x01\0\x01\0\0\x02\x02\x44\x01\0", 23);
    const std::string gif = std::string("GIF89a\x01\0\x01\0\x80\0\0\0\0\0\xFF\xFF\xFF", 19) + frame + frame + ";";
    std::ofstream(path, std::ios::binary).write(gif.data(), (std::streamsize)gif.size());
    return "file://" + path.string();
}

class LazyImageLoaderTest : public ::testing::Test {
protected:
    void SetUp() override {
        dir_ = fs::temp_directory_path() / ("zepra-lazy-loader-" + std::to_string(::getpid()) + "-" +
                                            ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::create_directories(dir_);
        loader_.setTextureCreator([this](int, int, const uint8_t*) { return ++textures_; });
        loader_.setFetcher([this](const std::string& url, int, uint64_t document, bool, std::function<bool()> wanted,
                                  std::function<void(ZepraBrowser::ImageFetch)> done) {
            ZepraBrowser::ImageFetch fetch;
            fetch.cancelled = !wanted();
            std::ifstream file(url.substr(7), std::ios::binary);
            if (document == refused_) fetch.error = "Not allowed";
            else if (!file) fetch.error = "File not found";
            else fetch.status = 200;
            fetch.body.assign(std::istreambuf_iterator<char>(file), {});
            done(std::move(fetch));
        });
    }
    void TearDown() override {
        loader_.stop();
        fs::remove_all(dir_);
    }

    // Polls like the render loop until `done` holds (or 5 s pass)
    template <typename Done>
    bool pollUntil(Done done) {
        auto end = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < end) {
            loader_.pollCompleted();
            if (done()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return false;
    }

    // Lets the workers drain the queue, then one more poll
    void settle() {
        for (int i = 0; i < 40; i++) {
            loader_.pollCompleted();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }

    fs::path dir_;
    LazyImageLoader loader_;
    std::atomic<uint32_t> textures_{0};
    std::atomic<uint64_t> refused_{~0ull};   // the document that gets no image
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
    ASSERT_TRUE(pollUntil([&] { return first.text == "[IMG: Load Failed]"; }));
    EXPECT_EQ(loader_.fetchCount(), 1u);

    LayoutBox second;   // the next layout's box: the placeholder at once
    loader_.queueImage(&second, url, 0, 1);
    EXPECT_EQ(second.text, "[IMG: Load Failed]");
    settle();
    EXPECT_EQ(loader_.fetchCount(), 1u);

    // A new page load tries again
    loader_.newPageLoad();
    LayoutBox third;
    loader_.queueImage(&third, url, 0, 1);
    ASSERT_TRUE(pollUntil([&] { return third.text == "[IMG: Load Failed]"; }));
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

TEST_F(LazyImageLoaderTest, ImagesGoWithTheLastPageThatUsesThem) {
    std::vector<uint32_t> destroyed;
    loader_.setTextureDestroyer([&](uint32_t t) { destroyed.push_back(t); });
    const std::string shared = writeBmp(dir_ / "shared.bmp");
    const std::string own = writeBmp(dir_ / "own.bmp");
    loader_.start(2);
    LayoutBox a, b, c;
    loader_.queueImage(&a, shared, 0, 1);
    loader_.queueBackground(&b, own, 1);
    loader_.queueImage(&c, shared, 0, 2);
    ASSERT_TRUE(pollUntil([&] { return a.textureId && b.bgTextureId && c.textureId; }));
    EXPECT_EQ(loader_.dropUnused(), 0u);

    loader_.releaseTab(1);   // tab 2 still shows the shared one
    EXPECT_EQ(loader_.dropUnused(), 1u);
    EXPECT_EQ(destroyed, std::vector<uint32_t>{b.bgTextureId});

    loader_.releaseTab(2);   // navigates to a page with the same image: kept
    loader_.queueImage(&c, shared, 0, 2);
    EXPECT_EQ(loader_.dropUnused(), 0u);

    loader_.releaseTab(2);
    EXPECT_EQ(loader_.dropUnused(), 1u);
    EXPECT_EQ(destroyed.size(), 2u);
    LayoutBox again;         // asked for later: fetched again
    loader_.queueImage(&again, shared, 0, 3);
    EXPECT_TRUE(pollUntil([&] { return again.textureId != 0; }));
}

TEST_F(LazyImageLoaderTest, AnImageThatArrivesAfterItsPageIsGoneGoesToo) {
    std::vector<uint32_t> destroyed;
    loader_.setTextureDestroyer([&](uint32_t t) { destroyed.push_back(t); });
    const std::string late = writeBmp(dir_ / "late.bmp");
    loader_.start(2);
    {
        LayoutBox box;
        loader_.queueImage(&box, late, 0, 1);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (loader_.fetchCount() == 0 && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        ASSERT_EQ(loader_.fetchCount(), 1u);   // on its way: it cannot be called back
        loader_.cancelTab(1);
        loader_.releaseTab(1);
    }
    ASSERT_TRUE(pollUntil([&] { return loader_.textureBytes() > 0; }));
    EXPECT_EQ(loader_.dropUnused(), 1u);
    EXPECT_EQ(destroyed.size(), 1u);
    EXPECT_EQ(loader_.textureBytes(), 0u);
}

TEST_F(LazyImageLoaderTest, WithoutAFetcherNothingIsRead) {
    const std::string url = writeBmp(dir_ / "e.bmp");
    loader_.setFetcher(nullptr);
    loader_.start(1);
    LayoutBox box;
    loader_.queueImage(&box, url, 0, 1);
    EXPECT_TRUE(pollUntil([&] { return box.text == "[IMG: Load Failed]"; }));
    EXPECT_EQ(box.textureId, 0u);
}

// What one document was given or refused says nothing about another
TEST_F(LazyImageLoaderTest, DocumentsDoNotAnswerForEachOther) {
    const std::string url = writeBmp(dir_ / "f.bmp");
    const ZepraBrowser::ImageRequester mine{1, "https://a.test"}, mineToo{2, "https://a.test"}, other{3, "https://b.test"};
    refused_ = other.document;
    loader_.start(2);
    LayoutBox a, b, c;
    loader_.queueImage(&b, url, 0, 1, other);
    loader_.queueImage(&a, url, 0, 1, mine);   // (at the same time)
    ASSERT_TRUE(pollUntil([&] { return a.textureId && b.text == "[IMG: Load Failed]"; }));
    EXPECT_EQ(b.textureId, 0u);
    EXPECT_EQ(loader_.fetchCount(), 2u);
    // Decoded for one page of a site: there for its other pages, not for another site's
    loader_.queueImage(&c, url, 0, 1, mineToo);
    EXPECT_EQ(c.textureId, a.textureId);
    int width = 0, height = 0;
    EXPECT_TRUE(loader_.naturalSize(url, mineToo, width, height));
    EXPECT_EQ(width, 2);
    EXPECT_FALSE(loader_.naturalSize(url, other, width, height));
    EXPECT_FALSE(loader_.naturalSize(url, {}, width, height));
}


// The textures there are, by id: their sizes
class SharedPictureTest : public LazyImageLoaderTest {
protected:
    void SetUp() override {
        LazyImageLoaderTest::SetUp();
        loader_.setTextureCreator([this](int w, int, const uint8_t*) {
            widths_[++textures_] = w;
            return textures_.load();
        });
        loader_.setTextureUpdater([this](uint32_t texture, int w, int, const uint8_t*) { widths_[texture] = w; });
        loader_.setTextureDestroyer([this](uint32_t texture) { widths_.erase(texture); });
    }
    void TearDown() override {
        Zepra::WebCore::setCacheDisabled(false);
        LazyImageLoaderTest::TearDown();
    }
    /// Two documents of one origin ask for it before either has it
    void loadInBoth(const std::string& url, float firstBox, float secondBox) {
        loader_.queueImage(&first_, url, 0, 1, {11, "https://a.test"}, firstBox, firstBox);
        loader_.queueImage(&second_, url, 0, 2, {12, "https://a.test"}, secondBox, secondBox);
        loader_.start(1);
        ASSERT_TRUE(pollUntil([&] { return first_.textureId && second_.textureId && !loader_.hasPending(); }));
        settle();
        EXPECT_EQ(loader_.fetchCount(), 2u);
    }
    std::map<uint32_t, int> widths_;
    LayoutBox first_, second_;
};

TEST_F(SharedPictureTest, ASecondArrivalLeavesAnAnimationAlone) {
    loadInBoth(writeGif(dir_ / "spinner.gif"), 0, 0);
    EXPECT_EQ(first_.textureId, second_.textureId);
    EXPECT_EQ(widths_.count(first_.textureId), 1u);   // not destroyed under the first page
    EXPECT_EQ(widths_.size(), 2u);                    // one set of frames
    EXPECT_NE(loader_.textureBytes(), 0u);
}

TEST_F(SharedPictureTest, ASecondArrivalForASmallBoxDoesNotShrinkIt) {
    loadInBoth(writeBigBmp(dir_ / "photo.bmp", 600, 600), 600, 20);
    EXPECT_EQ(first_.textureId, second_.textureId);
    EXPECT_EQ(widths_, (std::map<uint32_t, int>{{first_.textureId, 600}}));
}

TEST_F(SharedPictureTest, ASecondArrivalForALargeBoxSharpensIt) {
    loadInBoth(writeBigBmp(dir_ / "photo.bmp", 600, 600), 20, 600);
    EXPECT_EQ(first_.textureId, second_.textureId);
    EXPECT_EQ(widths_, (std::map<uint32_t, int>{{first_.textureId, 600}}));
}

TEST_F(SharedPictureTest, ALargerCopyThatDoesNotComeIsAskedForOnce) {
    const std::string url = writeBigBmp(dir_ / "photo.bmp", 600, 600);
    loader_.start(1);
    loader_.queueImage(&first_, url, 0, 1, {11, "https://a.test"}, 20, 20);
    ASSERT_TRUE(pollUntil([&] { return first_.textureId != 0; }));
    EXPECT_EQ(widths_[first_.textureId], 40);
    writeBigBmp(dir_ / "photo.bmp", 10, 10);   // the server has another picture now
    for (int layout = 0; layout < 4; layout++) {
        loader_.queueImage(&second_, url, 0, 2, {12, "https://a.test"}, 600, 600);
        settle();
        EXPECT_EQ(second_.textureId, first_.textureId);
    }
    EXPECT_EQ(loader_.fetchCount(), 2u);
    EXPECT_EQ(widths_[first_.textureId], 40);
}

TEST_F(SharedPictureTest, ARefreshKeepsTheSizeAndNoTextureGoesWhileItIsShown) {
    const std::string url = writeBigBmp(dir_ / "photo.bmp", 600, 600);
    loader_.start(1);
    loader_.queueImage(&first_, url, 0, 1, {11, "https://a.test"}, 600, 600);
    ASSERT_TRUE(pollUntil([&] { return first_.textureId != 0; }));
    Zepra::WebCore::setCacheDisabled(true);
    loader_.newPageLoad();
    loader_.queueImage(&second_, url, 0, 2, {12, "https://a.test"}, 20, 20);
    settle();
    EXPECT_EQ(loader_.fetchCount(), 2u);
    EXPECT_EQ(widths_, (std::map<uint32_t, int>{{first_.textureId, 600}}));

    // It is an animation now: the texture the first page shows stays until it does not
    const uint32_t before = first_.textureId;
    writeGif(dir_ / "photo.bmp");
    loader_.newPageLoad();
    loader_.queueImage(&second_, url, 0, 2, {13, "https://a.test"}, 20, 20);
    settle();
    EXPECT_NE(second_.textureId, before);
    EXPECT_EQ(widths_.count(before), 1u);
    EXPECT_EQ(widths_.size(), 3u);
    loader_.releaseTab(1);
    loader_.trimTextures([&](uint32_t texture) { return texture == second_.textureId; }, true);
    EXPECT_EQ(widths_.count(before), 1u);   // (the second tab's page showed it too)
    loader_.releaseTab(2);
    loader_.dropUnused();
    EXPECT_TRUE(widths_.empty());
    EXPECT_EQ(loader_.textureBytes(), 0u);
}

} // namespace
