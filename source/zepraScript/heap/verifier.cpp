// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file verifier.cpp
 * @brief Verify mode (ZEPRA_GC_VERIFY=1): poisons dead cells instead of freeing them
 */

#include "heap/heap_internal.hpp"

#if defined(__SANITIZE_ADDRESS__)
#define ZEPRA_GC_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define ZEPRA_GC_ASAN 1
#endif
#endif
#if defined(ZEPRA_GC_ASAN)
#include <sanitizer/asan_interface.h>
#endif

namespace Zepra::Runtime {

#if defined(ZEPRA_GC_ASAN)
namespace {

// Names the swept cell an ASan report is about
void reportSweptCell() {
    const void* address = __asan_get_report_address();
    if (!address) return;
    if (const char* kind = CellHeap::current().sweptKindAt(address)) {
        std::fprintf(stderr, "[GC verify] the address is in a swept %s: a root is missing\n", kind);
    }
}

} // namespace
#endif

const char* CellHeap::sweptKindAt(const void* address) const {
    const char* a = static_cast<const char*>(address);
    auto it = swept_.upper_bound(a);
    if (it == swept_.begin()) return nullptr;
    --it;
    return a < it->first + it->second.first ? it->second.second.c_str() : nullptr;
}

CellHeap::Collection CellHeap::collectForVerify() {
#if defined(ZEPRA_GC_ASAN)
    static bool callbackSet = [] { __asan_set_death_callback(reportSweptCell); return true; }();
    (void)callbackSet;
#endif
    auto started = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(mutex_);
    unstick();

    Tracer tracer;
    traceRegisteredRoots(tracer);
    tracer.drain();

    // Weak step: live cells drop what they hold weakly that is now dead,
    // so nothing reaches a swept cell through a WeakMap or a WeakRef
    WeakSweep weak;
    weak.frees_ = false;
    forEachCell([&](GCCell* live) {
        if (live->gcMarked_) live->sweepWeak(weak);
    });
    for (const GCCell* m : tracer.markedByValue_) const_cast<GCCell*>(m)->sweepWeak(weak);

    Collection result;
    forEachCell([&](GCCell* c) {
        ++result.cells;
        if (c->gcMarked_) {
            c->gcMarked_ = false;
        } else {
            // Unlink, remember its kind, and poison everything past the cell header.
            // Its block is what it does not own elsewhere.
            const size_t owned = c->gcOwnedBytes();
            const size_t block = c->gcSize_ > owned ? c->gcSize_ - owned : sizeof(GCCell);
            takeOff(c);
            forget(c);
            if (c->gcWeakHolder_) {
                weakHolders_.erase(c);
                c->gcWeakHolder_ = false;
            }
            c->heap_ = nullptr;
            c->gcSwept_ = true;
            --count_;
            bytes_ -= c->gcSize_;
            ++result.swept;
            result.sweptBytes += c->gcSize_;
            swept_[reinterpret_cast<const char*>(c)] = {block, kindName(*c)};
#if defined(ZEPRA_GC_ASAN)
            if (block > sizeof(GCCell)) {
                ASAN_POISON_MEMORY_REGION(reinterpret_cast<char*>(c) + sizeof(GCCell),
                                          block - sizeof(GCCell));
            }
#endif
        }
    });
    for (const GCCell* m : tracer.markedByValue_) m->gcMarked_ = false;

    result.milliseconds = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - started).count();
    if (envNumber("ZEPRA_GC_LOG", 0)) {
        std::fprintf(stderr, "[GC verify] swept %zu of %zu cells (%zu KB) in %.1f ms\n",
                     result.swept, result.cells, result.sweptBytes / 1024, result.milliseconds);
    }
    return result;
}
} // namespace Zepra::Runtime
