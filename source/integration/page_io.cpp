// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_io.cpp
 * @brief The loop of the page io thread. It never runs a request, touches
 *        what pages store, or calls OpenGL.
 */

#include "page_io.hpp"

#include "page_connection.hpp"

#include <algorithm>
#include <iterator>
#include <utility>

namespace ZepraBrowser {

using namespace std::chrono_literals;

namespace {

// One thread serves every page, so none may keep it: with these another
// page's call is reached within two rounds
constexpr PageQueues::Clock::duration kJobTime = 4ms;
constexpr PageQueues::Clock::duration kRoundTime = 8ms;   // for the messages of all pages
constexpr PageQueues::Clock::duration kTurnTime = 2ms;    // for those of one, at most

} // namespace

void PageQueues::toIo(Job job) {
    {
        std::lock_guard lock(mutex_);
        if (stopped_) return;
        io_.push_back(std::move(job));
    }
    waiter_.wake();
}

void PageQueues::toMain(Job job) {
    {
        std::lock_guard lock(mutex_);
        if (stopped_) return;
        forMain_.push_back(std::move(job));
    }
    wake_(false);
}

void PageQueues::stop() {
    std::deque<Job> dropped;   // goes after the lock
    std::lock_guard lock(mutex_);
    stopped_ = true;
    dropped.swap(io_);
    dropped.insert(dropped.end(), std::make_move_iterator(forMain_.begin()), std::make_move_iterator(forMain_.end()));
    forMain_.clear();
}

bool PageQueues::run(std::deque<Job>& jobs, Clock::duration time) {
    const auto start = Clock::now();
    for (;;) {
        Job job;
        {
            std::lock_guard lock(mutex_);
            if (jobs.empty()) return false;
            job = std::move(jobs.front());
            jobs.pop_front();
        }
        job();
        job = nullptr;   // (what it held may take time to free)
        if (Clock::now() - start < time) continue;
        std::lock_guard lock(mutex_);
        return !jobs.empty();
    }
}

void PageQueues::wakeMainAt(Clock::time_point time) {
    {
        std::lock_guard lock(mutex_);
        if (mainAt_ && *mainAt_ <= time) return;
        mainAt_ = time;
    }
    waiter_.wake();
}

std::optional<std::chrono::milliseconds> PageQueues::untilMain() {
    {
        std::lock_guard lock(mutex_);
        if (!mainAt_) return std::nullopt;
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(*mainAt_ - Clock::now());
        if (left.count() > 0) return left;
        mainAt_.reset();
    }
    wake_(false);
    return std::nullopt;
}

PageIo::PageIo(std::shared_ptr<PageQueues> queues) : queues_(std::move(queues)), thread_([this] { run(); }) {}

PageIo::~PageIo() {
    queues_->toIo([this] { stopping_ = true; });
    thread_.join();
}

void PageIo::add(std::shared_ptr<PageConnection> connection) {
    queues_->toIo([this, connection = std::move(connection)] { open_.push_back(connection); });
}

void PageIo::run() {
    for (;;) {
        const bool more = queues_->runIo(kJobTime);
        if (stopping_) return;
        std::erase_if(open_, [](const auto& connection) { return connection->finished(); });

        std::vector<Watch> watches;
        std::optional<std::chrono::milliseconds> limit = queues_->untilMain();
        for (const auto& connection : open_) {
            for (const Watch& watch : connection->watches()) watches.push_back(watch);
            if (connection->wantsRetry()) limit = std::min(limit.value_or(Zepra::Ipc::kRetryDelay), Zepra::Ipc::kRetryDelay);
        }
        if (more) limit = 0ms;
        queues_->waiter().wait(watches, limit);
        size_t ready = 0;
        for (size_t i = 0; i < open_.size(); ++i)
            ready += watches[i * PageConnection::kWatches].ready || watches[i * PageConnection::kWatches + 1].ready;
        const auto turn = std::min(kTurnTime, kRoundTime / static_cast<int>(std::max<size_t>(ready, 1)));
        for (size_t i = 0; i < open_.size(); ++i)
            open_[i]->work(std::span(watches).subspan(i * PageConnection::kWatches, PageConnection::kWatches), turn);
    }
}

} // namespace ZepraBrowser
