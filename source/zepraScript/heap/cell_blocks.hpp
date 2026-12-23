#pragma once

// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file cell_blocks.hpp
 * @brief Memory for small cells: blocks of one size class each
 *
 * Cells from the general heap sit between other allocations, so a few live
 * ones keep whole pages that cannot go back to the system. Here a cell of up
 * to kMaxCellSize bytes comes from a 64 KB block that holds only cells of its
 * size class. Nothing moves. New cells fill the fullest blocks first, and a
 * block with no cell left gives its pages back.
 *
 * Process-wide and thread-safe: a cell may be freed on another thread than
 * the one that made it. Off (every call falls through to the general heap)
 * outside Linux, in AddressSanitizer builds, which must see each cell, and
 * with ZEPRA_CELL_BLOCKS=0.
 */

#include <cstddef>
#include <cstdint>

namespace Zepra::Runtime::CellBlocks {

constexpr size_t kBlockSize = 64u << 10;
constexpr size_t kSlotStep = 16;           // size classes: 16, 32, ... kMaxCellSize
constexpr size_t kMaxCellSize = 512;
constexpr size_t kEmptyBlocksKept = 16;    // empty blocks kept resident for reuse (1 MB)

/// Whether cells come from blocks in this process
bool enabled();

/// Memory for a cell of `size` bytes, aligned to 16; null when the caller
/// must use the general heap (too large, switched off, or out of address space)
void* allocate(size_t size) noexcept;

/// Frees `p` if it came from allocate(); false if it did not (the caller
/// frees it as it allocated it). Reads no memory at `p` to decide.
bool release(void* p) noexcept;

/// Whether `p` lies in a block
bool owns(const void* p) noexcept;

struct Stats {
    size_t blocks = 0;          // holding at least one cell
    size_t emptyKept = 0;       // empty, pages kept for reuse
    size_t cells = 0;
    size_t cellBytes = 0;       // cells times their slot size
    size_t residentBytes = 0;   // (blocks + emptyKept) * kBlockSize: an upper bound
    size_t blocksReturned = 0;  // times a block's pages went back, since the start
};
Stats stats() noexcept;

/// Gives the pages of the kept empty blocks back too; returns how many blocks
size_t returnEmptyBlocks() noexcept;

} // namespace Zepra::Runtime::CellBlocks
