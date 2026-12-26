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
    /// Cheap for a young cell; an old one joins the remembered set, and
    /// while a major collection is marking in steps an old target it has not
    /// reached yet is marked (heap.hpp, "Marking in steps").
    void gcWrite(const GCCell* target) const { if (gcMarked_ || !heap_) gcWriteSlow(target); }
    void gcWrite(const Value& target) const { if (gcMarked_ || !heap_) gcWriteSlow(target); }

    /// Survived a collection
    bool isGCOld() const { return heap_ && gcMarked_; }

    /// Cells with a sweepWeak() override say so, so a collection visits
    /// only them in its weak step
    virtual bool gcHoldsWeak() const { return false; }

    /// Bytes outside the cell that only it owns and has reported with
    /// gcAddOwned() (a string's text, a buffer's data)
    virtual size_t gcOwnedBytes() const { return 0; }

protected:
    GCCell() noexcept;
    // A copy is a new cell: it never takes over the original's registration
    GCCell(const GCCell&) noexcept : GCCell() {}
    GCCell& operator=(const GCCell&) noexcept { return *this; }

    /// Counts `bytes` this cell now owns outside itself, until it is freed:
    /// they bring the next collection nearer, as cells do. Never collects.
    void gcAddOwned(size_t bytes) const { if (heap_ && bytes != 0) gcAddOwnedSlow(bytes); }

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
    void gcAddOwnedSlow(size_t bytes) const;

    GCCell* gcPrev_ = nullptr;
    GCCell* gcNext_ = nullptr;
    CellHeap* heap_ = nullptr;
    mutable uint32_t gcSize_ = 0;       // from this cell to the end of its block, plus what it owns
    uint8_t gcAlignLog2_ = 0;           // over-aligned `new`: log2 of the alignment
    uint8_t gcList_ = 0;                // CellHeap::List
    mutable uint8_t gcEpoch_ = 0;       // old cells: the major collection that last reached it
    mutable bool gcMarked_ : 1 = false;       // reached; stays set on old cells
    bool gcSwept_ : 1 = false;                // verify mode: swept, poisoned, never freed
    mutable bool gcRemembered_ : 1 = false;   // in the heap's remembered set
    bool gcWeakHolder_ : 1 = false;           // in the heap's list of old weak holders
    mutable bool gcQueued_ : 1 = false;       // on the worklist of a major marking in steps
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
    /// Null, reached by the marking, or a cell no heap knows (by value).
    /// A major collection marks old cells with its epoch, since their mark
    /// bit stays set for as long as they are old.
    bool isLive(const GCCell* cell) const {
        if (!cell) return true;
        if (cell->gcSwept_) return false;
        if (!cell->heap_) return true;
        if (major_ && cell->gcList_ != 0) return cell->gcEpoch_ == epoch_;
        return cell->gcMarked_;
    }
    bool isLive(const Value& value) const { return isLive(cellOf(value)); }
    /// False in a verify collection, which poisons dead cells but never
    /// frees them
    bool frees() const { return frees_; }

private:
    friend class CellHeap;
    bool frees_ = true;
    bool major_ = false;   // a major collection's: old cells are live by epoch
    uint8_t epoch_ = 0;
};
} // namespace Zepra::Runtime
