// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_io.hpp
 * @brief The thread that talks to all page processes, and the way between it,
 *        the main thread and the pools
 */

#pragma once

#include "page_ends.hpp"

#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace ZepraBrowser {

class PageConnection;

/// Work for the io thread and the main thread. Any thread may add some.
/// Outlives both as long as a pool's job holds it.
class PageQueues {
public:
    using Job = std::function<void()>;
    using Clock = std::chrono::steady_clock;

    /// Made by the main thread
    explicit PageQueues(std::function<void(bool frame)> wake) : wake_(std::move(wake)) {}

    void toIo(Job job);
    void toMain(Job job);
    /// Nobody does work any more: what is left and what still comes is dropped
    void stop();
    /// Runs the jobs in their order, at least one and no new one once `time`
    /// is over. True: there are more.
    bool runIo(Clock::duration time) { return run(io_, time); }
    bool runMain(Clock::duration time) { return run(forMain_, time); }

    void wakeMain(bool frame) const { wake_(frame); }
    /// Once, then or a little later. The earliest of all counts.
    void wakeMainAt(Clock::time_point time);
    /// The time until then; wakes the main thread when it is over
    std::optional<std::chrono::milliseconds> untilMain();

    bool onMainThread() const { return std::this_thread::get_id() == main_; }

    Waiter& waiter() { return waiter_; }

private:
    bool run(std::deque<Job>& jobs, Clock::duration time);

    const std::function<void(bool)> wake_;
    const std::thread::id main_ = std::this_thread::get_id();
    Waiter waiter_;
    std::mutex mutex_;
    bool stopped_ = false;
    std::deque<Job> io_, forMain_;
    std::optional<Clock::time_point> mainAt_;
};

class PageIo {
public:
    explicit PageIo(std::shared_ptr<PageQueues> queues);
    ~PageIo();
    PageIo(const PageIo&) = delete;
    PageIo& operator=(const PageIo&) = delete;

    /// Serves it until it is closed
    void add(std::shared_ptr<PageConnection> connection);

private:
    void run();

    const std::shared_ptr<PageQueues> queues_;
    // The thread's own
    std::vector<std::shared_ptr<PageConnection>> open_;
    bool stopping_ = false;
    std::thread thread_;
};

} // namespace ZepraBrowser
