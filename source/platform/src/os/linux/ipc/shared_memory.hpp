// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file shared_memory.hpp
 * @brief Memory the browser shares with a page process
 *
 * Always made by the browser and sealed at its size, so a page cannot shrink
 * it under the browser's reads. Fonts and zone data are also sealed against
 * writing.
 */

#pragma once

#include "unique_fd.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>

namespace Zepra::Ipc {

constexpr size_t kMaxSharedMemory = 512u * 1024 * 1024;

class SharedMemory {
public:
    enum class Access { ReadWrite, ReadOnly };

    /// Browser: zeroed memory both sides can write (a frame buffer)
    static std::optional<SharedMemory> create(size_t size);
    /// Browser: a copy of `data` that nobody can change
    static std::optional<SharedMemory> createReadOnly(std::span<const uint8_t> data);
    /// Page: maps a descriptor that came with a message. Fails unless it has
    /// exactly `size` bytes and the seals its kind needs.
    static std::optional<SharedMemory> map(UniqueFd fd, size_t size, Access access);

    ~SharedMemory();
    SharedMemory(SharedMemory&& other) noexcept
        : fd_(std::move(other.fd_)), data_(std::exchange(other.data_, nullptr)), size_(std::exchange(other.size_, 0)) {}
    SharedMemory& operator=(SharedMemory&&) = delete;

    /// Do not write to memory made or mapped as read-only
    uint8_t* data() const { return data_; }
    size_t size() const { return size_; }
    int fd() const { return fd_.get(); }

private:
    SharedMemory() = default;

    UniqueFd fd_;
    uint8_t* data_ = nullptr;
    size_t size_ = 0;
};

} // namespace Zepra::Ipc
