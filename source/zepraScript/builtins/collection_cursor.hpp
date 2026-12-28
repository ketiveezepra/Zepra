// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#pragma once

/**
 * @file collection_cursor.hpp
 * @brief The places of the iterators that walk a Map or Set while it changes
 *
 * A Map or Set iterator reads the collection as it is at each step (ECMA-262
 * 24.1.5.1 CreateMapIterator, 24.2.6.1 CreateSetIterator): an entry added
 * during the walk is visited, a deleted one is not. An iterator therefore
 * holds an index into the collection's entry list, not a copy of it. The
 * collection drops its dead entries from time to time, which moves the
 * others; it then moves the indices of its open iterators the same way.
 *
 * The index lives in a block of its own that the iterator owns and the
 * collection only refers to weakly, so neither object points into the other:
 * either may be collected first.
 */

#include <algorithm>
#include <cstddef>
#include <memory>
#include <vector>

namespace Zepra::Builtins {

/** One iterator's place: the index of the next entry it reads */
struct CollectionCursor {
    size_t index = 0;
};

/** The open cursors of one collection */
class CursorList {
public:
    /** A new cursor at the first entry */
    std::shared_ptr<CollectionCursor> open() {
        if (cursors_.size() >= pruneAt_) {
            prune();
            pruneAt_ = std::max<size_t>(16, cursors_.size() * 2);
        }
        auto cursor = std::make_shared<CollectionCursor>();
        cursors_.push_back(cursor);
        return cursor;
    }

    /** Calls fn(index&) for every cursor whose iterator still exists */
    template <typename Fn>
    void forEach(Fn fn) {
        size_t kept = 0;
        for (size_t i = 0; i < cursors_.size(); ++i) {
            if (auto cursor = cursors_[i].lock()) {
                fn(cursor->index);
                if (kept != i) cursors_[kept] = std::move(cursors_[i]);
                ++kept;
            }
        }
        cursors_.resize(kept);
    }

private:
    void prune() {
        cursors_.erase(std::remove_if(cursors_.begin(), cursors_.end(),
                                      [](const std::weak_ptr<CollectionCursor>& c) { return c.expired(); }),
                       cursors_.end());
    }

    std::vector<std::weak_ptr<CollectionCursor>> cursors_;
    size_t pruneAt_ = 16;
};

} // namespace Zepra::Builtins
