// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// Page-granular memory for the script heap, and the process's memory use.
// NeolyxOS has no mmap: pages come from aligned malloc on its brk heap, and
// executable pages cannot be made (no JIT there).

#pragma once

#include <cstddef>
#include <cstdint>

namespace zepra::os {

size_t pageSize();
/// size is rounded up to pageSize(); the memory is zeroed and page-aligned.
/// nullptr on failure.
void* reservePages(size_t size);
void releasePages(void* p, size_t size);
/// Makes pages executable (and not writable); false where that is impossible
bool protectExec(void* p, size_t size);

struct MemoryInfo {
    uint64_t totalBytes = 0;     // physical memory, 0 when unknown
    uint64_t availableBytes = 0; // free for new allocations, 0 when unknown
    uint64_t processBytes = 0;   // this process (resident), 0 when unknown
    enum class Pressure { Normal, Warn, Critical } pressure = Pressure::Normal;
};
MemoryInfo memoryInfo();

/// The calling thread's stack, [low, high); false when unknown
bool stackBounds(uintptr_t& low, uintptr_t& high);

} // namespace zepra::os
