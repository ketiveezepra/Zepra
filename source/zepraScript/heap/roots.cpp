// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file roots.cpp
 * @brief Registered roots: the C++ holders a collection starts from
 */

#include "heap/heap_internal.hpp"

namespace Zepra::Runtime {

RootSource::RootSource() { CellHeap::current().linkRoot(this); }

RootSource::~RootSource() { unregisterRoot(); }

void RootSource::unregisterRoot() {
    if (rootHeap_) rootHeap_->unlinkRoot(this);
}

void CellHeap::linkRoot(RootSource* root) {
    std::lock_guard<std::mutex> lock(mutex_);
    root->rootHeap_ = this;
    root->rootPrev_ = nullptr;
    root->rootNext_ = firstRoot_;
    if (firstRoot_) firstRoot_->rootPrev_ = root;
    firstRoot_ = root;
}

void CellHeap::unlinkRoot(RootSource* root) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (root->rootPrev_) root->rootPrev_->rootNext_ = root->rootNext_;
    else firstRoot_ = root->rootNext_;
    if (root->rootNext_) root->rootNext_->rootPrev_ = root->rootPrev_;
    root->rootPrev_ = root->rootNext_ = nullptr;
    root->rootHeap_ = nullptr;
}

void CellHeap::traceRegisteredRoots(Tracer& tracer) const {
    for (const RootSource* r = firstRoot_; r; r = r->rootNext_) {
        tracer.rootTracing_ = r;
        r->traceRoots(tracer);
    }
    tracer.rootTracing_ = nullptr;
}
} // namespace Zepra::Runtime
