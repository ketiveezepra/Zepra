// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

#pragma once

/**
 * @file reserved_memory.hpp
 * @brief A fixed range of address space whose pages come with first use
 */

#include <cstddef>

namespace Zepra::Memory {

/**
 * On Linux a private anonymous mapping: untouched pages cost nothing, and
 * released pages read as zero when touched again. Elsewhere (Windows,
 * NeolyxOS) a malloc block that is not written up front, with release()
 * doing nothing. The system calls are in page_allocator.cpp.
 */
class ReservedMemory {
public:
    explicit ReservedMemory(size_t bytes);
    ~ReservedMemory();
    ReservedMemory(const ReservedMemory&) = delete;
    ReservedMemory& operator=(const ReservedMemory&) = delete;

    void* data() const { return data_; }
    size_t size() const { return size_; }

    /// Gives back the pages that lie wholly inside bytes [from, to). What
    /// they held is gone: the caller must not read them before writing.
    void release(size_t from, size_t to);

    /// Bytes of this range that are in memory now (0 where it cannot be told)
    size_t residentBytes() const;

private:
    void* data_ = nullptr;
    size_t size_ = 0;
};

} // namespace Zepra::Memory
