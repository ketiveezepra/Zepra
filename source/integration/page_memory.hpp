// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_memory.hpp
 * @brief How many bytes page processes make the browser hold: uploads until
 *        their job is over, bodies nobody has read yet, documents and their
 *        policies, storage changes that wait for others
 *
 * Whoever keeps such bytes keeps a HeldBytes with them. Each process has a
 * PageMemory, inside the one of all processes.
 */

#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace ZepraBrowser {

/// Any thread
class PageMemory {
public:
    /// `around` counts these bytes too. When only that one is full, this one
    /// still gets `always`: one page must not leave nothing to the others.
    explicit PageMemory(uint64_t most, std::shared_ptr<PageMemory> around = {}, uint64_t always = 0)
        : most_(most), always_(always), around_(std::move(around)) {}

    bool take(uint64_t bytes) {
        uint64_t before = used_.load();
        do {
            if (bytes > most_ || before > most_ - bytes) return false;
        } while (!used_.compare_exchange_weak(before, before + bytes));
        if (!around_ || around_->take(bytes)) return true;
        if (before + bytes <= always_) {
            around_->force(bytes);
            return true;
        }
        used_ -= bytes;
        return false;
    }
    void give(uint64_t bytes) {
        used_ -= bytes;
        if (around_) around_->give(bytes);
    }
    /// Counts them whether there is room or not
    void force(uint64_t bytes) {
        used_ += bytes;
        if (around_) around_->force(bytes);
    }
    uint64_t used() const { return used_; }

private:
    const uint64_t most_, always_;
    const std::shared_ptr<PageMemory> around_;
    std::atomic<uint64_t> used_{0};
};

/// Bytes taken from a PageMemory, given back at the end. One thread at a time.
class HeldBytes {
public:
    HeldBytes() = default;
    explicit HeldBytes(std::shared_ptr<PageMemory> memory) : memory_(std::move(memory)) {}
    HeldBytes(HeldBytes&& other) noexcept
        : memory_(std::move(other.memory_)), bytes_(std::exchange(other.bytes_, 0)) {}
    HeldBytes& operator=(HeldBytes&& other) noexcept {
        std::swap(memory_, other.memory_);
        std::swap(bytes_, other.bytes_);
        return *this;
    }
    ~HeldBytes() {
        if (bytes_ != 0) memory_->give(bytes_);
    }

    uint64_t bytes() const { return bytes_; }
    /// False, and nothing changes: there is no room
    bool resize(uint64_t bytes) {
        if (bytes > bytes_ && !(memory_ && memory_->take(bytes - bytes_))) return false;
        if (bytes < bytes_) memory_->give(bytes_ - bytes);
        bytes_ = bytes;
        return true;
    }

private:
    std::shared_ptr<PageMemory> memory_;
    uint64_t bytes_ = 0;
};

/// What a page sent in pieces. They stay apart until somebody needs them
/// together: the thread that serves all pages has no time to move 64 MB.
class PageUpload {
public:
    PageUpload() = default;
    explicit PageUpload(std::shared_ptr<PageMemory> memory) : held_(std::move(memory)) {}

    /// False: there is no room
    bool add(std::string piece, size_t mostInOne) {
        if (!held_.resize(size_ + piece.size())) return false;
        size_ += piece.size();
        // (small ones are joined, or their number would cost more than they do)
        if (!pieces_.empty() && pieces_.back().size() + piece.size() <= mostInOne) pieces_.back() += piece;
        else pieces_.push_back(std::move(piece));
        return true;
    }
    size_t size() const { return size_; }
    /// All of it, once. It counts as held until this object is gone.
    std::string join() {
        if (pieces_.size() == 1) return std::move(std::exchange(pieces_, {}).front());
        std::string all;
        all.reserve(size_);
        for (std::string& piece : pieces_) all += std::exchange(piece, {});
        pieces_.clear();
        return all;
    }

private:
    std::vector<std::string> pieces_;
    size_t size_ = 0;
    HeldBytes held_;
};

} // namespace ZepraBrowser
