// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file cell_blocks.cpp
 * @brief Blocks of one size class each for small cells (beta plan step 1.4o-b)
 */

#include "heap/cell_blocks.hpp"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

#if defined(__SANITIZE_ADDRESS__)
#define ZEPRA_CELL_BLOCKS_OFF 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define ZEPRA_CELL_BLOCKS_OFF 1
#endif
#endif
#if !defined(__linux__)
#define ZEPRA_CELL_BLOCKS_OFF 1
#endif

#if !defined(ZEPRA_CELL_BLOCKS_OFF)
#include <sys/mman.h>
#endif

namespace Zepra::Runtime::CellBlocks {

#if defined(ZEPRA_CELL_BLOCKS_OFF)

bool enabled() { return false; }
void* allocate(size_t) noexcept { return nullptr; }
bool release(void*) noexcept { return false; }
bool owns(const void*) noexcept { return false; }
Stats stats() noexcept { return {}; }
size_t returnEmptyBlocks() noexcept { return 0; }

#else

namespace {

constexpr size_t kClasses = kMaxCellSize / kSlotStep;
constexpr size_t kHeaderSize = 64;
constexpr int kBuckets = 4;                     // partly filled blocks, by quarter of their slots in use
constexpr size_t kArenaBytes = size_t{32} << 30;  // address space only; pages come with use

// At the start of every block. Free slots form a list through their first word.
struct Block {
    Block* prev;
    Block* next;
    void* freeList;
    uint32_t used;
    uint32_t bump;       // slots handed out at least once
    uint32_t capacity;
    uint16_t slotSize;
    int8_t bucket;       // the list it is on, or -1 (full, or not in a class)
};
static_assert(sizeof(Block) <= kHeaderSize);

struct State {
    std::mutex mutex;
    char* base = nullptr;
    size_t freshBlocks = 0;                  // blocks of the arena used at least once
    std::vector<Block*> emptyKept;           // empty, pages resident
    std::vector<Block*> returned;            // empty, pages given back
    Block* lists[kClasses][kBuckets] = {};
    Stats stats;
};

std::atomic<char*> g_base{nullptr};          // set once; owns() reads it without the lock

bool switchedOn() {
    static const bool on = [] {
        const char* v = std::getenv("ZEPRA_CELL_BLOCKS");
        return !(v && std::strcmp(v, "0") == 0);
    }();
    return on;
}

// Never destroyed: cells are freed during exit too
State& state() {
    static State* s = new State();
    return *s;
}

bool reserveArena(State& s) {
    void* p = mmap(nullptr, kArenaBytes + kBlockSize, PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) return false;
    auto address = reinterpret_cast<uintptr_t>(p);
    address = (address + kBlockSize - 1) & ~(uintptr_t{kBlockSize} - 1);
    s.base = reinterpret_cast<char*>(address);
    g_base.store(s.base, std::memory_order_release);
    return true;
}

int bucketOf(const Block* b) {
    return static_cast<int>(uint64_t{b->used} * kBuckets / b->capacity);  // used < capacity
}

void listInsert(State& s, Block* b, int bucket) {
    Block*& head = s.lists[b->slotSize / kSlotStep - 1][bucket];
    b->bucket = static_cast<int8_t>(bucket);
    b->prev = nullptr;
    b->next = head;
    if (head) head->prev = b;
    head = b;
}

void listRemove(State& s, Block* b) {
    if (b->bucket < 0) return;
    Block*& head = s.lists[b->slotSize / kSlotStep - 1][b->bucket];
    if (b->prev) b->prev->next = b->next;
    else head = b->next;
    if (b->next) b->next->prev = b->prev;
    b->prev = b->next = nullptr;
    b->bucket = -1;
}

Block* takeEmptyBlock(State& s) {
    if (!s.emptyKept.empty()) {
        Block* b = s.emptyKept.back();
        s.emptyKept.pop_back();
        --s.stats.emptyKept;
        return b;
    }
    if (!s.returned.empty()) {
        Block* b = s.returned.back();
        s.returned.pop_back();
        return b;
    }
    if (!s.base && !reserveArena(s)) return nullptr;
    if ((s.freshBlocks + 1) * kBlockSize > kArenaBytes) return nullptr;
    char* at = s.base + s.freshBlocks * kBlockSize;
    if (mprotect(at, kBlockSize, PROT_READ | PROT_WRITE) != 0) return nullptr;
    ++s.freshBlocks;
    return reinterpret_cast<Block*>(at);
}

void retire(State& s, Block* b) {
    --s.stats.blocks;
    if (s.emptyKept.size() < kEmptyBlocksKept) {
        s.emptyKept.push_back(b);
        ++s.stats.emptyKept;
        return;
    }
    madvise(b, kBlockSize, MADV_DONTNEED);
    ++s.stats.blocksReturned;
    s.returned.push_back(b);
}

} // namespace

bool enabled() { return switchedOn(); }

bool owns(const void* p) noexcept {
    const char* base = g_base.load(std::memory_order_acquire);
    const char* c = static_cast<const char*>(p);
    return base && c >= base && c < base + kArenaBytes;
}

void* allocate(size_t size) noexcept {
    if (size == 0 || size > kMaxCellSize || !switchedOn()) return nullptr;
    const size_t cls = (size + kSlotStep - 1) / kSlotStep - 1;
    State& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);

    Block* b = nullptr;
    for (int bucket = kBuckets - 1; bucket >= 0 && !b; --bucket) b = s.lists[cls][bucket];
    if (!b) {
        b = takeEmptyBlock(s);
        if (!b) return nullptr;
        b->prev = b->next = nullptr;
        b->freeList = nullptr;
        b->used = 0;
        b->bump = 0;
        b->slotSize = static_cast<uint16_t>((cls + 1) * kSlotStep);
        b->capacity = static_cast<uint32_t>((kBlockSize - kHeaderSize) / b->slotSize);
        b->bucket = -1;
        listInsert(s, b, 0);
        ++s.stats.blocks;
    }

    void* slot;
    if (b->freeList) {
        slot = b->freeList;
        std::memcpy(&b->freeList, slot, sizeof(void*));
    } else {
        slot = reinterpret_cast<char*>(b) + kHeaderSize + size_t{b->bump} * b->slotSize;
        ++b->bump;
    }
    ++b->used;
    ++s.stats.cells;
    s.stats.cellBytes += b->slotSize;

    if (b->used == b->capacity) {
        listRemove(s, b);
    } else {
        const int bucket = bucketOf(b);
        if (bucket != b->bucket) {
            listRemove(s, b);
            listInsert(s, b, bucket);
        }
    }
    return slot;
}

bool release(void* p) noexcept {
    if (!owns(p)) return false;
    State& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    const size_t offset = static_cast<size_t>(static_cast<char*>(p) - s.base);
    Block* b = reinterpret_cast<Block*>(s.base + (offset & ~(kBlockSize - 1)));

    std::memcpy(p, &b->freeList, sizeof(void*));
    b->freeList = p;
    --b->used;
    --s.stats.cells;
    s.stats.cellBytes -= b->slotSize;

    if (b->used == 0) {
        listRemove(s, b);
        retire(s, b);
        return true;
    }
    const int bucket = bucketOf(b);
    if (bucket != b->bucket) {
        listRemove(s, b);
        listInsert(s, b, bucket);
    }
    return true;
}

Stats stats() noexcept {
    if (!switchedOn()) return {};
    State& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    Stats out = s.stats;
    out.residentBytes = (out.blocks + out.emptyKept) * kBlockSize;
    return out;
}

size_t returnEmptyBlocks() noexcept {
    if (!switchedOn()) return 0;
    State& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    const size_t n = s.emptyKept.size();
    for (Block* b : s.emptyKept) {
        madvise(b, kBlockSize, MADV_DONTNEED);
        s.returned.push_back(b);
    }
    s.emptyKept.clear();
    s.stats.emptyKept = 0;
    s.stats.blocksReturned += n;
    return n;
}

#endif

} // namespace Zepra::Runtime::CellBlocks
