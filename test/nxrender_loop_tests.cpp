// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file nxrender_loop_tests.cpp
 * @brief The main loop with a platform of the test's own: usePlatform(),
 *        setLoopCallback(), wakeLoop() and wakeDescriptor()
 *
 * The platform has no window and no OpenGL context and says it is hidden, so
 * nothing is drawn; the render callback still runs, at most 4 times a second.
 * Linux only: elsewhere the loop has no descriptor to sleep on.
 */

#include "nxrender_cpp.h"
#include "platform/display_info.h"
#include "platform/platform.h"

#include <gtest/gtest.h>

#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <thread>

using namespace NXRender;
using namespace std::chrono_literals;

namespace {

using Clock = std::chrono::steady_clock;

struct Seen {
    int inits = 0, shutdowns = 0, polls = 0, waits = 0;
};

class FakePlatform : public Platform {
public:
    FakePlatform(Seen& seen, bool waits = true, bool works = true) : seen_(seen), waits_(waits), works_(works) {}
    bool init(int, int, const std::string&) override {
        ++seen_.inits;
        return works_;
    }
    void shutdown() override { ++seen_.shutdowns; }
    void pollEvents() override { ++seen_.polls; }
    void swapBuffers() override {}
    void setTitle(const std::string&) override {}
    bool windowVisible() const override { return false; }
    bool canWaitForEvents() const override { return waits_; }
    bool waitForEvents(int timeoutMs, int wakeFd) override {
        ++seen_.waits;
        pollfd wake{wakeFd, POLLIN, 0};
        if (::poll(&wake, 1, timeoutMs) > 0) {
            uint64_t counter;
            EXPECT_EQ(::read(wakeFd, &counter, sizeof counter), static_cast<ssize_t>(sizeof counter));
        }
        return true;
    }

private:
    Seen& seen_;
    bool waits_, works_;
};

class Loop : public ::testing::Test {
protected:
    void SetUp() override {
        DisplayInfo::instance().setScreenSize(800, 600);   // so that init does not ask an X server
    }
    void TearDown() override { shutdown(); }

    bool start(bool waits = true) {
        usePlatform(std::make_unique<FakePlatform>(seen_, waits));
        if (!initWithOptions({})) return false;
        setRenderCallback([this] { ++frames_; });
        return true;
    }
    /// The loop for this long. The end is a wakeLoop() of another thread.
    void runFor(std::chrono::milliseconds time) {
        std::atomic<bool> over{false};
        std::thread timer([&] {
            std::this_thread::sleep_for(time);
            over = true;
            wakeLoop();
        });
        runWhile([&] { return !over; });
        timer.join();
    }

    Seen seen_;
    int frames_ = 0;
};

TEST_F(Loop, ThePlatformIsUsedOnce) {
    usePlatform(std::make_unique<FakePlatform>(seen_, true, false));
    EXPECT_FALSE(initWithOptions({}));
    EXPECT_EQ(seen_.inits, 1);
    ASSERT_TRUE(start());   // a new one: the failed one is gone
    EXPECT_EQ(seen_.inits, 2);
    EXPECT_TRUE(idleWaitSupported());
    // Given while another runs: that one ends, the new one stays for the call
    usePlatform(std::make_unique<FakePlatform>(seen_, false));
    EXPECT_TRUE(idleWaitSupported());
    ASSERT_TRUE(initWithOptions({}));
    EXPECT_EQ(seen_.shutdowns, 1);
    EXPECT_FALSE(idleWaitSupported());
}

TEST_F(Loop, SleepsWithoutWork) {
    ASSERT_TRUE(start());
    int rounds = 0;
    setLoopCallback([&] { ++rounds; });
    runFor(600ms);
    EXPECT_EQ(rounds, seen_.polls);
    EXPECT_LE(rounds, 6);
    EXPECT_LE(frames_, 1);   // the one every loop starts with, unless a test before had it
}

TEST_F(Loop, WakeLoopRunsTheCallbackWithoutAFrame) {
    ASSERT_TRUE(start());
    runFor(50ms);   // the first frame is over
    frames_ = 0;
    std::atomic<int> work{0};
    int done = 0;
    setLoopCallback([&] { done += work.exchange(0); });
    std::thread other([&] {
        for (int i = 0; i < 20; ++i) {
            ++work;
            wakeLoop();
            std::this_thread::sleep_for(5ms);
        }
    });
    runFor(300ms);
    other.join();
    EXPECT_EQ(done, 20);
    EXPECT_EQ(frames_, 0);
    EXPECT_GE(seen_.polls, 10);
}

TEST_F(Loop, WakeLoopDoesNotWaitForTheFrameBudget) {
    ASSERT_TRUE(start());
    std::atomic<Clock::rep> asked{0};
    Clock::duration took{-1};
    std::thread other;
    setRenderCallback([&] {
        ++frames_;
        requestFrame();   // the next is 250 ms away, since the window is hidden
        if (frames_ > 1) return;
        other = std::thread([&] {
            std::this_thread::sleep_for(20ms);
            asked = Clock::now().time_since_epoch().count();
            wakeLoop();
        });
    });
    setLoopCallback([&] {
        if (asked == 0) return;
        took = Clock::now().time_since_epoch() - Clock::duration(asked.load());
        requestQuit();
    });
    requestFrame();
    run();
    ASSERT_TRUE(other.joinable());
    other.join();
    EXPECT_EQ(frames_, 1);
    EXPECT_GE(took, 0ms);
    EXPECT_LT(took, 150ms);
}

TEST_F(Loop, WakeAsksForAFrame) {
    ASSERT_TRUE(start());
    runFor(50ms);
    frames_ = 0;
    std::thread other([] {
        std::this_thread::sleep_for(20ms);
        wake();
    });
    runFor(500ms);
    other.join();
    EXPECT_EQ(frames_, 1);
}

TEST_F(Loop, TheCallbackRunsInNestedLoops) {
    ASSERT_TRUE(start());
    int rounds = 0;
    setLoopCallback([&] {
        if (++rounds == 1) {
            runWhile([&] { return rounds < 3; });
            requestQuit();
        }
        wakeLoop();
    });
    run();
    EXPECT_EQ(rounds, 3);
}

TEST_F(Loop, TheCallbackRunsWhereThePlatformCannotWait) {
    ASSERT_TRUE(start(false));
    int rounds = 0;
    setLoopCallback([&] {
        if (++rounds == 2) requestQuit();
    });
    run();
    EXPECT_EQ(rounds, 2);
    EXPECT_EQ(seen_.waits, 0);
}

TEST_F(Loop, ShutdownDropsTheCallback) {
    ASSERT_TRUE(start());
    int rounds = 0;
    setLoopCallback([&] { ++rounds; });
    shutdown();
    ASSERT_TRUE(start());
    runFor(20ms);
    EXPECT_EQ(rounds, 0);
}

TEST(WakeDescriptor, IsOneNumberForThreads) {
    const int fd = wakeDescriptor();
    ASSERT_GE(fd, 0);
    int seen = -1;
    std::thread([&] { seen = wakeDescriptor(); }).join();
    EXPECT_EQ(seen, fd);
    EXPECT_NE(fcntl(fd, F_GETFD) & FD_CLOEXEC, 0);
    pollfd readable{fd, POLLIN, 0};
    uint64_t counter;
    while (::read(fd, &counter, sizeof counter) > 0) {}
    EXPECT_EQ(::poll(&readable, 1, 0), 0);
    wakeLoop();
    EXPECT_EQ(::poll(&readable, 1, 0), 1);
    EXPECT_EQ(wakeDescriptor(), fd);
}

} // namespace
