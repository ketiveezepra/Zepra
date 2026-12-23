// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file cell.cpp
 * @brief Registration of cells made with `new`, and their kind names
 */

#include "heap/cell_blocks.hpp"
#include "heap/heap_internal.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"

#include <typeinfo>
#include <unordered_map>

#if defined(__GNUG__)
#include <cxxabi.h>
#endif

namespace Zepra::Runtime {

std::string kindName(const GCCell& cell) {
    const std::type_info& type = typeid(cell);
    static thread_local std::unordered_map<const std::type_info*, std::string> names;
    auto it = names.find(&type);
    if (it != names.end()) return it->second;
    std::string name = type.name();
#if defined(__GNUG__)
    int status = 0;
    if (char* demangled = abi::__cxa_demangle(type.name(), nullptr, nullptr, &status)) {
        if (status == 0) name = demangled;
        std::free(demangled);
    }
#endif
    for (const char* prefix : {"Zepra::Runtime::", "Zepra::Browser::", "Zepra::WebCore::", "Zepra::"}) {
        if (name.rfind(prefix, 0) == 0) { name.erase(0, std::char_traits<char>::length(prefix)); break; }
    }
    names.emplace(&type, name);
    return name;
}

// =============================================================================
// Registration
// =============================================================================
//
// operator new notes the block it returns; GCCell's constructor registers the
// cell if it lies in a noted block. So only `new` registers: a cell by value
// or made by placement new is never in a noted block. Arguments of the outer
// `new` may themselves allocate cells, so a few blocks can be pending at once.

namespace {

struct PendingBlock {
    const char* start;
    size_t size;
    uint8_t alignLog2;  // 0: plain `new`
};

constexpr int kMaxPending = 32;
thread_local PendingBlock t_pending[kMaxPending];
thread_local int t_pendingCount = 0;

void notePending(void* p, size_t size, uint8_t alignLog2 = 0) {
    // Past the limit the cell simply stays unregistered (never swept)
    if (t_pendingCount < kMaxPending) {
        t_pending[t_pendingCount++] = {static_cast<const char*>(p), size, alignLog2};
    }
}

// Removes the pending block holding `p`, if any, and gives the bytes from
// `p` to the block's end (a cell may sit past another base class)
bool takePending(const void* p, size_t& size, uint8_t& alignLog2) {
    const char* c = static_cast<const char*>(p);
    for (int i = t_pendingCount - 1; i >= 0; --i) {
        if (c >= t_pending[i].start && c < t_pending[i].start + t_pending[i].size) {
            size = t_pending[i].size - static_cast<size_t>(c - t_pending[i].start);
            alignLog2 = t_pending[i].alignLog2;
            t_pending[i] = t_pending[--t_pendingCount];
            return true;
        }
    }
    return false;
}

void dropPending(const void* p) {
    for (int i = t_pendingCount - 1; i >= 0; --i) {
        if (t_pending[i].start == p) {
            t_pending[i] = t_pending[--t_pendingCount];
            return;
        }
    }
}

} // namespace

// A small cell comes from a block of its size class (cell_blocks.hpp), any
// other from the general heap
void* GCCell::operator new(std::size_t size) {
    void* p = CellBlocks::allocate(size);
    if (!p) p = ::operator new(size);
    notePending(p, size);
    return p;
}

void* GCCell::operator new(std::size_t size, std::align_val_t align) {
    void* p = ::operator new(size, align);
    uint8_t log2 = 0;
    while ((size_t{1} << log2) < static_cast<size_t>(align)) ++log2;
    notePending(p, size, log2);
    return p;
}

void GCCell::operator delete(void* p) noexcept {
    dropPending(p);  // a constructor threw before the cell registered
    if (!CellBlocks::release(p)) ::operator delete(p);
}

void GCCell::operator delete(void* p, std::align_val_t align) noexcept {
    dropPending(p);
    ::operator delete(p, align);
}

GCCell::GCCell() noexcept {
    size_t size = 0;
    uint8_t alignLog2 = 0;
    if (t_pendingCount > 0 && takePending(this, size, alignLog2)) {
        gcAlignLog2_ = alignLog2;
        CellHeap::current().link(this, size);
    }
}

GCCell::~GCCell() {
    if (gcSwept_) {
        const char* kind = CellHeap::current().sweptKindAt(this);
        std::fprintf(stderr, "[GC verify] a swept %s was destroyed: something still owned it\n",
                     kind ? kind : "cell");
        std::abort();
    }
    if (heap_) heap_->unlink(this);
}

const GCCell* cellOf(const Value& value) {
    if (value.isObject()) return value.asObject();
    if (value.isString()) return value.asString();
    return nullptr;
}
} // namespace Zepra::Runtime
