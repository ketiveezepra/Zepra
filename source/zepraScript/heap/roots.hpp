#pragma once

// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file roots.hpp
 * @brief Roots: the C++ holders that keep cells alive between tasks
 */

#include "heap/tracer.hpp"

#include <functional>
#include <vector>

namespace Zepra::Runtime {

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
    /// No root from now on: cells trace what it holds
    void unregisterRoot();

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
} // namespace Zepra::Runtime
