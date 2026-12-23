/**
 * @file cell_blocks_tests.cpp
 * @brief Blocks of one size class for small cells (beta plan step 1.4o-b)
 */

#include <gtest/gtest.h>
#include "heap/heap.hpp"
#include "runtime/objects/object.hpp"
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <random>
#include <thread>
#include <unordered_set>
#include <vector>

using namespace Zepra::Runtime;

namespace {

struct Slot {
    void* p;
    size_t size;
};

// What the live cells need: each size class rounded up to whole blocks
size_t blocksNeeded(const std::vector<Slot>& live) {
    std::vector<size_t> perClass(CellBlocks::kMaxCellSize / CellBlocks::kSlotStep + 1, 0);
    for (const Slot& s : live) ++perClass[(s.size + CellBlocks::kSlotStep - 1) / CellBlocks::kSlotStep];
    size_t blocks = 0;
    for (size_t cls = 1; cls < perClass.size(); ++cls) {
        const size_t capacity = (CellBlocks::kBlockSize - 64) / (cls * CellBlocks::kSlotStep);
        blocks += (perClass[cls] + capacity - 1) / capacity;
    }
    return blocks;
}

} // namespace

#define SKIP_WITHOUT_BLOCKS() \
    if (!CellBlocks::enabled()) GTEST_SKIP() << "cell blocks are off in this build"

TEST(CellBlocks, SlotsAreAlignedDistinctAndKeepTheirBytes) {
    SKIP_WITHOUT_BLOCKS();
    std::vector<Slot> slots;
    std::unordered_set<void*> seen;
    for (size_t size = 1; size <= CellBlocks::kMaxCellSize; size += 7) {
        for (int i = 0; i < 40; ++i) {
            void* p = CellBlocks::allocate(size);
            ASSERT_NE(p, nullptr);
            EXPECT_EQ(reinterpret_cast<uintptr_t>(p) % 16, 0u);
            EXPECT_TRUE(CellBlocks::owns(p));
            EXPECT_TRUE(seen.insert(p).second);
            std::memset(p, static_cast<int>(size & 0xff), size);
            slots.push_back({p, size});
        }
    }
    for (const Slot& s : slots) {
        const auto* bytes = static_cast<const unsigned char*>(s.p);
        for (size_t i = 0; i < s.size; ++i) ASSERT_EQ(bytes[i], s.size & 0xff);
    }
    for (const Slot& s : slots) EXPECT_TRUE(CellBlocks::release(s.p));
}

TEST(CellBlocks, LargeAndForeignMemoryIsNotTheirs) {
    SKIP_WITHOUT_BLOCKS();
    EXPECT_EQ(CellBlocks::allocate(CellBlocks::kMaxCellSize + 1), nullptr);
    EXPECT_EQ(CellBlocks::allocate(0), nullptr);
    int onStack = 0;
    auto* onHeap = new int(1);
    EXPECT_FALSE(CellBlocks::owns(&onStack));
    EXPECT_FALSE(CellBlocks::release(onHeap));
    delete onHeap;
}

TEST(CellBlocks, FreeingEverythingReturnsEveryBlock) {
    SKIP_WITHOUT_BLOCKS();
    const auto before = CellBlocks::stats();
    std::vector<void*> cells;
    for (int i = 0; i < 60000; ++i) cells.push_back(CellBlocks::allocate(16 + (i % 20) * 16));
    const auto full = CellBlocks::stats();
    EXPECT_GT(full.blocks, before.blocks + 100);
    EXPECT_EQ(full.cells, before.cells + cells.size());
    for (void* p : cells) ASSERT_TRUE(CellBlocks::release(p));
    const auto after = CellBlocks::stats();
    EXPECT_EQ(after.blocks, before.blocks);
    EXPECT_EQ(after.cells, before.cells);
    EXPECT_LE(after.emptyKept, CellBlocks::kEmptyBlocksKept);
    EXPECT_GT(after.blocksReturned, before.blocksReturned);
    CellBlocks::returnEmptyBlocks();
    EXPECT_EQ(CellBlocks::stats().emptyKept, 0u);
}

// The plan's test: free 90 % of a mixed set at random, allocate again, and
// the blocks stay near what the live cells need
TEST(CellBlocks, RefillsTheFullestBlocksAfterRandomFrees) {
    SKIP_WITHOUT_BLOCKS();
    const auto before = CellBlocks::stats();
    std::mt19937 rng(20261223);
    const size_t sizes[] = {32, 88, 96, 128, 144, 208, 336, 480};
    auto make = [&](std::vector<Slot>& into, size_t count) {
        for (size_t i = 0; i < count; ++i) {
            const size_t size = sizes[rng() % std::size(sizes)];
            void* p = CellBlocks::allocate(size);
            ASSERT_NE(p, nullptr);
            into.push_back({p, size});
        }
    };
    std::vector<Slot> live;
    make(live, 200000);
    const size_t blocksFull = CellBlocks::stats().blocks - before.blocks;
    EXPECT_LE(blocksFull, blocksNeeded(live) + std::size(sizes));

    std::shuffle(live.begin(), live.end(), rng);
    const size_t keep = live.size() / 10;
    for (size_t i = keep; i < live.size(); ++i) ASSERT_TRUE(CellBlocks::release(live[i].p));
    live.resize(keep);
    const size_t blocksSparse = CellBlocks::stats().blocks - before.blocks;

    // Filling up again reuses the holes: no more blocks than the first time
    make(live, 180000);
    const size_t blocksRefilled = CellBlocks::stats().blocks - before.blocks;
    EXPECT_LE(blocksRefilled, blocksNeeded(live) + blocksNeeded(live) / 20 + std::size(sizes));
    EXPECT_GE(blocksRefilled, blocksSparse);

    // Garbage that comes and goes among long-lived cells leaves whole blocks
    // free: half of the cells die, newest first, and their blocks go with them
    const size_t half = live.size() / 2;
    for (size_t i = half; i < live.size(); ++i) ASSERT_TRUE(CellBlocks::release(live[i].p));
    live.resize(half);
    const size_t blocksHalf = CellBlocks::stats().blocks - before.blocks;
    EXPECT_LT(blocksHalf, blocksRefilled);

    for (const Slot& s : live) ASSERT_TRUE(CellBlocks::release(s.p));
    EXPECT_EQ(CellBlocks::stats().blocks, before.blocks);
}

TEST(CellBlocks, CellsMadeWithNewComeFromBlocksAndGoBack) {
    SKIP_WITHOUT_BLOCKS();
    auto& heap = CellHeap::current();
    heap.collect(CellHeap::Kind::Major);
    const auto before = CellBlocks::stats();
    for (int i = 0; i < 50000; ++i) {
        Object* o = new Object();
        ASSERT_TRUE(o->isGCRegistered());
        if (i == 0) EXPECT_TRUE(CellBlocks::owns(dynamic_cast<void*>(o)));
    }
    EXPECT_GE(CellBlocks::stats().cells, before.cells + 50000);
    heap.collect(CellHeap::Kind::Major);
    const auto after = CellBlocks::stats();
    EXPECT_EQ(after.cells, before.cells);
    EXPECT_EQ(after.blocks, before.blocks);
}

TEST(CellBlocks, ThreadsAllocateAndFreeAtOnce) {
    SKIP_WITHOUT_BLOCKS();
    const auto before = CellBlocks::stats();
    std::vector<std::vector<void*>> handed(4);
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([t, &handed] {
            std::vector<void*> mine;
            for (int i = 0; i < 40000; ++i) {
                void* p = CellBlocks::allocate(48 + (i % 5) * 32);
                std::memset(p, t + 1, 48);
                mine.push_back(p);
                if (i % 3 == 0) {
                    CellBlocks::release(mine.back());
                    mine.pop_back();
                }
            }
            for (void* p : mine) {
                if (*static_cast<unsigned char*>(p) != t + 1) std::abort();
            }
            handed[t] = std::move(mine);  // freed by another thread below
        });
    }
    for (auto& th : threads) th.join();
    for (auto& cells : handed) {
        for (void* p : cells) ASSERT_TRUE(CellBlocks::release(p));
    }
    EXPECT_EQ(CellBlocks::stats().cells, before.cells);
    EXPECT_EQ(CellBlocks::stats().blocks, before.blocks);
}
