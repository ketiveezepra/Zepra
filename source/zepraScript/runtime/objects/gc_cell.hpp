#pragma once

/**
 * @file gc_cell.hpp
 * @brief GC cells: the registry of heap-allocated JS cells, and tracing
 *
 * Every JS object and upvalue cell derives from GCCell. A cell made with
 * `new` registers in its thread's CellHeap; one that lives by value (on the
 * stack, as a member, in a static) never registers and is never swept.
 *
 * Step 1.4a of the beta plan: cells are registered and traced, and a dry run
 * reports what a collection would free. Nothing is freed yet.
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

    /// True for a cell made with `new` and so known to its heap
    bool isGCRegistered() const { return heap_ != nullptr; }

protected:
    GCCell() noexcept;
    // A copy is a new cell: it never takes over the original's registration
    GCCell(const GCCell&) noexcept : GCCell() {}
    GCCell& operator=(const GCCell&) noexcept { return *this; }

private:
    friend class CellHeap;
    friend class Tracer;

    GCCell* gcPrev_ = nullptr;
    GCCell* gcNext_ = nullptr;
    CellHeap* heap_ = nullptr;
    uint32_t gcSize_ = 0;
    mutable bool gcMarked_ = false;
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

private:
    CellHeap() = default;
    friend class GCCell;

    void link(GCCell* cell, size_t size);
    void unlink(GCCell* cell);

    mutable std::mutex mutex_;
    GCCell* first_ = nullptr;
    size_t count_ = 0;
    size_t bytes_ = 0;
};

} // namespace Zepra::Runtime
