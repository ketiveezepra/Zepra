// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// Threads where the system has them, and a single-threaded build otherwise.
//
// With ZEPRA_SINGLE_THREAD (always on NeolyxOS, optional on Linux for
// testing): Mutex and CondVar do nothing, spawnThread() returns false and
// the caller runs the work inline or posts it to the main loop's TaskQueue.
// Code written against this header works unchanged in both builds.

#pragma once

#include "os.h"

#include <cstddef>
#include <deque>
#include <functional>
#include <utility>

#if !ZEPRA_SINGLE_THREAD
#  include <condition_variable>
#  include <mutex>
#  include <system_error>
#  include <thread>
#endif

namespace zepra::os {

// Single- and multi-threaded builds get different symbol names, so objects
// built both ways can never be linked together by mistake (and tests that
// build one file single-threaded do not break the one-definition rule)
#if ZEPRA_SINGLE_THREAD
inline namespace single_thread {
#else
inline namespace multi_thread {
#endif

#if ZEPRA_SINGLE_THREAD

class Mutex {
public:
    void lock() {}
    void unlock() {}
    bool try_lock() { return true; }
};

class CondVar {
public:
    template <typename Lock> void wait(Lock&) {}
    void notify_one() {}
    void notify_all() {}
};

inline constexpr bool threadsAvailable() { return false; }

/// No threads: always false, fn is not called
inline bool spawnThread(std::function<void()> fn) { (void)fn; return false; }

#else

using Mutex = std::mutex;
using CondVar = std::condition_variable_any;

inline constexpr bool threadsAvailable() { return true; }

/// Starts fn on a detached thread; false when the thread could not start
inline bool spawnThread(std::function<void()> fn) {
    try {
        std::thread(std::move(fn)).detach();
        return true;
    } catch (const std::system_error&) {
        return false;
    }
}

#endif

template <typename M>
class LockGuard {
public:
    explicit LockGuard(M& m) : m_(m) { m_.lock(); }
    ~LockGuard() { m_.unlock(); }
    LockGuard(const LockGuard&) = delete;
    LockGuard& operator=(const LockGuard&) = delete;
private:
    M& m_;
};

/// Work for the main loop. post() may be called from any thread (or, single-
/// threaded, from inside a task); runPending() runs only what was queued
/// before it started, so a task that posts another does not starve the loop.
class TaskQueue {
public:
    void post(std::function<void()> fn) {
        LockGuard<Mutex> lock(mutex_);
        tasks_.push_back(std::move(fn));
    }

    /// Returns how many tasks ran
    size_t runPending() {
        std::deque<std::function<void()>> batch;
        {
            LockGuard<Mutex> lock(mutex_);
            batch.swap(tasks_);
        }
        for (auto& task : batch) task();
        return batch.size();
    }

    bool empty() {
        LockGuard<Mutex> lock(mutex_);
        return tasks_.empty();
    }

private:
    Mutex mutex_;
    std::deque<std::function<void()>> tasks_;
};

/// Runs fn on a new thread when there are threads, else posts it to queue
inline void runInBackground(TaskQueue& queue, std::function<void()> fn) {
    if (threadsAvailable() && spawnThread(fn)) return;
    queue.post(std::move(fn));
}

} // inline namespace

} // namespace zepra::os
