// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file heap_census.cpp
 * @brief The dry run: what a collection would free, counted by kind
 */

#include "heap/heap_internal.hpp"

namespace Zepra::Runtime {

CellHeap::DryRun CellHeap::dryRun(const std::function<void(Tracer&)>& roots,
                                   const std::function<void(const GCCell&, bool live)>& each) {
    auto started = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(mutex_);
    unstick();  // old cells stay marked; the dry run needs a clean slate

    Tracer tracer;
    if (roots) roots(tracer);
    tracer.drain();

    DryRun run;
    forEachCell([&](GCCell* c) {
        KindCount& kind = run.kinds[kindName(*c)];
        ++run.cells;
        ++kind.cells;
        run.bytes += c->gcSize_;
        kind.bytes += c->gcSize_;
        if (each) each(*c, c->gcMarked_);
        if (!c->gcMarked_) {
            ++run.deadCells;
            ++kind.deadCells;
            run.deadBytes += c->gcSize_;
            kind.deadBytes += c->gcSize_;
        }
        c->gcMarked_ = false;
    });
    for (const GCCell* c : tracer.markedByValue_) c->gcMarked_ = false;

    run.milliseconds = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - started).count();
    return run;
}

std::string CellHeap::DryRun::summary(size_t topKinds) const {
    char line[256];
    std::snprintf(line, sizeof line, "would free %zu of %zu cells (%zu of %zu KB) in %.1f ms",
                  deadCells, cells, deadBytes / 1024, bytes / 1024, milliseconds);
    std::string out = line;

    std::vector<std::pair<std::string, KindCount>> sorted(kinds.begin(), kinds.end());
    std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) {
        return a.second.deadBytes != b.second.deadBytes ? a.second.deadBytes > b.second.deadBytes
                                                        : a.first < b.first;
    });
    for (size_t i = 0; i < sorted.size() && i < topKinds; ++i) {
        const KindCount& k = sorted[i].second;
        std::snprintf(line, sizeof line, "\n  %-28s %zu of %zu (%zu KB)", sorted[i].first.c_str(),
                      k.deadCells, k.cells, k.deadBytes / 1024);
        out += line;
    }
    return out;
}
} // namespace Zepra::Runtime
