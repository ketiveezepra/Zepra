#pragma once

/**
 * @file gc_cell.hpp
 * @brief GC cells: the registry of heap-allocated JS cells, and tracing
 *
 * Every JS object and upvalue cell derives from GCCell. A cell made with
 * `new` registers in its thread's CellHeap; one that lives by value (on the
 * stack, as a member, in a static) never registers and is never swept.
 *
 * Cells start pinned: never freed, and traced as roots. A cell marked
 * collectable() is freed by a collection once nothing reaches it (step 1.4e
 * of the beta plan: the cells bytecode makes; other kinds migrate later).
 * ZEPRA_GC=0 turns freeing off.
 */

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <new>
#include <string>
#include <vector>

namespace Zepra::Runtime {

class Value;
class GCCell;
class CellHeap;
class RootSource;
class WeakSweep;

/**
 * @brief Marks the cells reachable from what it is given
 *
 * trace() overrides hand it every cell and value they hold. Marking uses a
 * worklist, so a long chain of objects never recurses deeply.
 */
class Tracer {
public:
    void cell(const GCCell* cell);
    void value(const Value& value);

    template<typename Values>
    void values(const Values& values) {
        for (const auto& v : values) value(v);
    }
    template<typename Map>
    void mapValues(const Map& map) {
        for (const auto& entry : map) value(entry.second);
    }
    template<typename Cells>
    void cells(const Cells& cells) {
        for (const auto* c : cells) cell(c);
    }

    /// A WeakMap entry: `value` is reached only once `key` is reached
    void ephemeron(const GCCell* key, const Value& value);

private:
    friend class CellHeap;
    Tracer() = default;
    void drain();

    std::vector<const GCCell*> worklist_;
    std::vector<const GCCell*> markedByValue_;  // unregistered cells, unmarked afterwards
    std::vector<std::pair<const GCCell*, const Value*>> ephemerons_;  // keys not reached yet
    const GCCell* tracing_ = nullptr;      // whose trace() is running (verify reports)
    const RootSource* rootTracing_ = nullptr;
};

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

    /// A registered cell becomes collectable: a collection frees it once
    /// nothing reaches it. Unmarked cells are pinned (roots, never freed).
    void setGCCollectable() { if (heap_) gcCollectable_ = true; }
    bool isGCCollectable() const { return gcCollectable_; }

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

    GCCell* gcPrev_ = nullptr;
    GCCell* gcNext_ = nullptr;
    CellHeap* heap_ = nullptr;
    uint32_t gcSize_ = 0;               // from this cell to the end of its block
    mutable bool gcMarked_ = false;
    bool gcSwept_ = false;              // verify mode: swept, poisoned, never freed
    bool gcCollectable_ = false;        // freed once unreachable; otherwise pinned
    uint8_t gcAlignLog2_ = 0;           // over-aligned `new`: log2 of the alignment
};

/// Marks a cell just made with `new` collectable (see GCCell). Only for a
/// cell nothing in C++ keeps without a root.
template<typename T>
T* collectable(T* cell) {
    if (cell) cell->setGCCollectable();
    return cell;
}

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
};

/**
 * @brief A C++ holder of JS values that lives between tasks: a root
 *
 * Registers with its thread's heap for its lifetime; the collector calls
 * traceRoots() on every registered source.
 */
class RootSource {
public:
    virtual void traceRoots(Tracer& tracer) const = 0;

protected:
    RootSource();
    RootSource(const RootSource&) : RootSource() {}
    RootSource& operator=(const RootSource&) { return *this; }
    virtual ~RootSource();

private:
    friend class CellHeap;
    RootSource* rootPrev_ = nullptr;
    RootSource* rootNext_ = nullptr;
    CellHeap* rootHeap_ = nullptr;
};

/// Roots traced by a function: for holders with many fields (a VM)
class RootTracer final : public RootSource {
public:
    explicit RootTracer(std::function<void(Tracer&)> trace) : trace_(std::move(trace)) {}
    RootTracer(const RootTracer&) = delete;
    RootTracer& operator=(const RootTracer&) = delete;
    void traceRoots(Tracer& tracer) const override { if (trace_) trace_(tracer); }

private:
    std::function<void(Tracer&)> trace_;
};

/// Cells kept alive for as long as their holder lives (a realm's prototypes
/// and singletons that native code captured)
class KeptCells final : public RootSource {
public:
    KeptCells() = default;
    KeptCells(const KeptCells&) = delete;
    KeptCells& operator=(const KeptCells&) = delete;
    template<typename T>
    T* keep(T* cell) {
        if (cell) cells_.push_back(cell);
        return cell;
    }
    void traceRoots(Tracer& tracer) const override { tracer.cells(cells_); }

private:
    std::vector<const GCCell*> cells_;
};

/// One cell kept alive by C++ (a cached prototype, a holder's field)
template<typename T>
class GCRoot final : public RootSource {
public:
    GCRoot(T* cell = nullptr) : cell_(cell) {}
    GCRoot& operator=(T* cell) { cell_ = cell; return *this; }
    T* get() const { return cell_; }
    operator T*() const { return cell_; }
    T* operator->() const { return cell_; }
    void traceRoots(Tracer& tracer) const override { tracer.cell(cell_); }

private:
    T* cell_;
};

/**
 * @brief The cells allocated on one thread
 *
 * All tabs on the main thread share one heap; a worker thread has its own.
 * Heaps are never destroyed, so a cell freed late (at exit, or after its
 * thread ended) can still unregister.
 */
class CellHeap {
public:
    static CellHeap& current();

    size_t cellCount() const;
    size_t bytes() const;
    bool contains(const GCCell* cell) const;

    struct KindCount {
        size_t cells = 0;
        size_t bytes = 0;
        size_t deadCells = 0;
        size_t deadBytes = 0;
    };

    struct DryRun {
        size_t cells = 0;
        size_t bytes = 0;
        size_t deadCells = 0;
        size_t deadBytes = 0;
        double milliseconds = 0;
        std::map<std::string, KindCount> kinds;  // by C++ class name

        /// "would free N of M cells (X of Y KB)", then the kinds that free the most
        std::string summary(size_t topKinds = 8) const;
    };

    /**
     * @brief Marks from `roots` and counts what a collection would free
     *
     * Nothing is freed and no mark is left behind. `each`, if given, sees
     * every registered cell and whether it was reached.
     */
    DryRun dryRun(const std::function<void(Tracer&)>& roots,
                  const std::function<void(const GCCell&, bool live)>& each = nullptr);

    /// Hands the tracer every registered root (VMs, GCRoots, holders)
    void traceRegisteredRoots(Tracer& tracer) const;

    struct Collection {
        size_t cells = 0;
        size_t swept = 0;        // freed (or, in verify mode, poisoned)
        size_t sweptBytes = 0;
        double milliseconds = 0; // the whole pause
        double markMilliseconds = 0;
        double finalizeMilliseconds = 0;
    };

    /**
     * @brief Frees every collectable cell nothing reaches
     *
     * Marks from the registered roots and every pinned cell, lets live cells
     * drop dead weak entries, then runs the destructors of all dead cells
     * before freeing any of them, so no destructor sees freed memory. Only
     * at a task boundary: no script runs and no C++ frame holds a JS value.
     */
    Collection collect();

    /**
     * @brief Verify mode (ZEPRA_GC_VERIFY=1): marks from the registered roots
     * and sweeps every cell not reached by poisoning it, never freeing it
     *
     * Every registered cell counts as collectable here, so a missing root
     * shows up: reaching a swept cell again aborts and names its kind, and in
     * an ASan build any use of one is reported as use-after-poison.
     */
    Collection collectForVerify();

    /// A task boundary: no script runs on this thread. Collects when the
    /// bytes allocated since the last collection pass the trigger, or with
    /// ZEPRA_GC_STRESS=N at every Nth boundary. With ZEPRA_GC_VERIFY=1 it
    /// collects for verify instead (every Nth boundary).
    void taskBoundary();

    static bool verifyMode();
    static unsigned stressInterval();

    /// Freeing is on unless ZEPRA_GC=0; tests may switch it
    bool freeingEnabled() const { return freeing_; }
    void setFreeingEnabled(bool on) { freeing_ = on; }

    /// The trigger: a collection is due once this many bytes were allocated
    /// since the last one. 8 MB, then half the live size after each
    /// collection (the heap may grow to 1.5x what survived).
    size_t triggerBytes() const { return trigger_; }
    size_t allocatedSinceCollection() const { return allocatedSince_; }
    static constexpr size_t kMinTriggerBytes = 8u << 20;

    /// Totals since the thread started
    size_t collections() const { return collections_; }
    size_t freedCells() const { return freedCells_; }
    size_t peakBytes() const { return peakBytes_; }
    void resetPeakBytes() { std::lock_guard<std::mutex> lock(mutex_); peakBytes_ = bytes_; }

    /// The kind of a cell swept in verify mode that holds `address`, or null
    const char* sweptKindAt(const void* address) const;

private:
    CellHeap() = default;
    friend class GCCell;
    friend class RootSource;

    void link(GCCell* cell, size_t size);
    void unlink(GCCell* cell);
    void linkRoot(RootSource* root);
    void unlinkRoot(RootSource* root);

    RootSource* firstRoot_ = nullptr;
    unsigned boundaries_ = 0;
    bool freeing_ = true;
    size_t trigger_ = kMinTriggerBytes;
    size_t allocatedSince_ = 0;
    size_t collections_ = 0;
    size_t freedCells_ = 0;
    size_t peakBytes_ = 0;
    std::map<const char*, std::pair<size_t, std::string>> swept_;  // start -> (size, kind)

    mutable std::mutex mutex_;
    GCCell* first_ = nullptr;
    size_t count_ = 0;
    size_t bytes_ = 0;
};

} // namespace Zepra::Runtime
