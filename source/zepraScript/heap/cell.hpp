#pragma once

// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file cell.hpp
 * @brief GCCell, the base of every garbage-collected cell, and its write barrier
 *
 * A cell made with `new` registers in its thread's CellHeap (heap.hpp); one
 * that lives by value (on the stack, as a member, in a static) never
 * registers and is never swept.
 */

#include <cstddef>
#include <cstdint>
#include <new>

namespace Zepra::Runtime {

class Value;
class CellHeap;
class Tracer;
class WeakSweep;

/**
 * @brief Base of every garbage-collected cell
 */
class GCCell {
public:
    // Only allocations through these register; placement new does not
    static void* operator new(std::size_t size);
    static void* operator new(std::size_t size, std::align_val_t align);
    static void* operator new(std::size_t, void* where) noexcept { return where; }
    static void operator delete(void* p) noexcept;
    static void operator delete(void* p, std::align_val_t align) noexcept;
    static void operator delete(void*, void*) noexcept {}

    virtual ~GCCell();

    /// Hands the tracer every cell and value this cell holds
    virtual void trace(Tracer&) const {}

    /// After marking, before sweeping: a live cell drops what it holds
    /// weakly that is dead (WeakMap/WeakSet entries, WeakRef targets,
    /// FinalizationRegistry targets). Must not allocate cells.
    virtual void sweepWeak(const WeakSweep&) {}

    /// True for a cell made with `new` and so known to its heap
    bool isGCRegistered() const { return heap_ != nullptr; }

    /// The write barrier: call it whenever this cell starts holding `target`
    /// (a property, element, slot, captured value, entry, reaction...).
    /// Cheap for a young cell; an old one joins the remembered set.
    void gcWrite(const GCCell* target) const { if (gcMarked_ || !heap_) gcWriteSlow(target); }
    void gcWrite(const Value& target) const { if (gcMarked_ || !heap_) gcWriteSlow(target); }

    /// Survived a collection
    bool isGCOld() const { return heap_ && gcMarked_; }

    /// Cells with a sweepWeak() override say so, so a collection visits
    /// only them in its weak step
    virtual bool gcHoldsWeak() const { return false; }

protected:
    GCCell() noexcept;
    // A copy is a new cell: it never takes over the original's registration
    GCCell(const GCCell&) noexcept : GCCell() {}
    GCCell& operator=(const GCCell&) noexcept { return *this; }

public:
    /// Verify mode: a collection swept (poisoned) this cell. Only the header
    /// may be read then, so weak lists check this before touching a cell.
    bool gcSwept() const { return gcSwept_; }

private:
    friend class CellHeap;
    friend class Tracer;
    friend class WeakSweep;

    void gcWriteSlow(const GCCell* target) const;
    void gcWriteSlow(const Value& target) const;

    GCCell* gcPrev_ = nullptr;
    GCCell* gcNext_ = nullptr;
    CellHeap* heap_ = nullptr;
    uint32_t gcSize_ = 0;               // from this cell to the end of its block
    uint8_t gcAlignLog2_ = 0;           // over-aligned `new`: log2 of the alignment
    uint8_t gcList_ = 0;                // CellHeap::List
    mutable bool gcMarked_ : 1 = false;       // reached; stays set on old cells
    bool gcSwept_ : 1 = false;                // verify mode: swept, poisoned, never freed
    mutable bool gcRemembered_ : 1 = false;   // in the heap's remembered set
    bool gcWeakHolder_ : 1 = false;           // in the heap's list of old weak holders
};

/// Does nothing: every cell is collectable since step 1.4j. New code leaves
/// it out; the calls left over go in a cleanup of their own.
template<typename T>
T* collectable(T* cell) { return cell; }

/// The cell a value holds (an object or a string), or null
const GCCell* cellOf(const Value& value);

/// What a collection's weak step asks: does this cell survive it?
class WeakSweep {
public:
    /// Null, reached by the marking, or a cell no heap knows (by value)
    bool isLive(const GCCell* cell) const {
        return !cell || (!cell->gcSwept_ && (cell->gcMarked_ || !cell->heap_));
    }
    bool isLive(const Value& value) const { return isLive(cellOf(value)); }
    /// False in a verify collection, which poisons dead cells but never
    /// frees them
    bool frees() const { return frees_; }

private:
    friend class CellHeap;
    bool frees_ = true;
};
} // namespace Zepra::Runtime
