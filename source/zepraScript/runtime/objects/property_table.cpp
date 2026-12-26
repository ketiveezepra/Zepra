// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file property_table.cpp
 * @brief Shared property names and the per-object property table
 */

#include "runtime/objects/property_table.hpp"
#include "runtime/objects/object.hpp"

#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <unordered_set>

namespace Zepra::Runtime {

// =============================================================================
// PropertyName
// =============================================================================

namespace {

struct NameKey {
    std::string_view text;
    size_t hash;
};
struct NameHash {
    using is_transparent = void;
    size_t operator()(const PropertyName* n) const noexcept { return n->hash(); }
    size_t operator()(const NameKey& k) const noexcept { return k.hash; }
};
struct NameEqual {
    using is_transparent = void;
    bool operator()(const PropertyName* a, const PropertyName* b) const noexcept { return a == b; }
    bool operator()(const PropertyName* a, const NameKey& b) const noexcept {
        return a->hash() == b.hash && a->text() == b.text;
    }
    bool operator()(const NameKey& a, const PropertyName* b) const noexcept { return (*this)(b, a); }
};

// Page and worker threads share the names: a lock for each part of the table
struct alignas(64) NameShard {
    std::mutex mutex;
    std::unordered_set<PropertyName*, NameHash, NameEqual> names;
};
constexpr size_t kShards = 64;

NameShard& shardOf(size_t hash) {
    static NameShard* shards = new NameShard[kShards];  // never destroyed: objects may outlive statics
    return shards[(hash >> 32) % kShards];
}

} // namespace

PropertyName* PropertyName::acquire(std::string_view text, size_t hash) {
    NameShard& shard = shardOf(hash);
    std::lock_guard<std::mutex> lock(shard.mutex);
    auto it = shard.names.find(NameKey{text, hash});
    if (it != shard.names.end()) {
        (*it)->refs_.fetch_add(1, std::memory_order_relaxed);
        return *it;
    }
    void* memory = ::operator new(sizeof(PropertyName) + text.size(), std::align_val_t{alignof(PropertyName)});
    auto* name = new (memory) PropertyName(hash, static_cast<uint32_t>(text.size()));
    if (!text.empty()) std::memcpy(static_cast<void*>(name + 1), text.data(), text.size());
    // Its address must fit the bits a slot has for it
    if (reinterpret_cast<uint64_t>(name) & 0xFFFF00000000000Full) std::abort();
    shard.names.insert(name);
    return name;
}

void PropertyName::release() {
    // Only under the lock may the count reach 0: acquire() could be finding it
    uint32_t refs = refs_.load(std::memory_order_relaxed);
    while (refs > 1) {
        if (refs_.compare_exchange_weak(refs, refs - 1, std::memory_order_acq_rel)) return;
    }
    NameShard& shard = shardOf(hash_);
    std::lock_guard<std::mutex> lock(shard.mutex);
    if (refs_.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
    shard.names.erase(this);
    this->~PropertyName();
    ::operator delete(static_cast<void*>(this), std::align_val_t{alignof(PropertyName)});
}

size_t PropertyName::count() {
    size_t total = 0;
    for (size_t i = 0; i < kShards; ++i) {
        NameShard& shard = shardOf(i << 32);
        std::lock_guard<std::mutex> lock(shard.mutex);
        total += shard.names.size();
    }
    return total;
}

// =============================================================================
// PropertyTable
// =============================================================================

const Value& PropertyTable::Slot::value() const { return isAccessor() ? accessor_->value : value_; }

void PropertyTable::Slot::setValue(const Value& value) {
    if (isAccessor()) accessor_->value = value;
    else value_ = value;
}

PropertyTable::Slot* PropertyTable::search(std::string_view key, size_t hash) {
    Slot* all = slots();
    if (!block_->index) {
        for (uint32_t i = 0; i < block_->size; ++i) {
            if (all[i].matches(key, hash)) return &all[i];
        }
        return nullptr;
    }
    for (uint32_t i = static_cast<uint32_t>(hash) & block_->indexMask;; i = (i + 1) & block_->indexMask) {
        const uint32_t place = block_->index[i];
        if (place == 0) return nullptr;
        if (all[place - 1].matches(key, hash)) return &all[place - 1];
    }
}

void PropertyTable::insertIndex(size_t hash, uint32_t place) {
    uint32_t i = static_cast<uint32_t>(hash) & block_->indexMask;
    while (block_->index[i] != 0) i = (i + 1) & block_->indexMask;
    block_->index[i] = place + 1;
}

// Moves the live slots, in order, to a block of `capacity` places
void PropertyTable::reallocate(uint32_t capacity) {
    static_assert(sizeof(Slot) == 16);
    void* memory = ::operator new(sizeof(Block) + capacity * sizeof(Slot));
    Block* old = block_;
    Slot* from = old ? slots() : nullptr;
    block_ = new (memory) Block();
    block_->capacity = capacity;
    if (capacity > kLinear) {
        uint32_t entries = 32;
        while (entries < capacity + capacity / 2) entries *= 2;
        block_->indexMask = entries - 1;
        block_->index = std::make_unique<uint32_t[]>(entries);
    }
    if (!old) return;
    block_->internalSlots = std::move(old->internalSlots);
    for (uint32_t i = 0; i < old->size; ++i) {
        if (!from[i].used()) continue;
        new (&slots()[block_->size]) Slot(from[i]);
        if (block_->index) insertIndex(from[i].pointer()->hash(), block_->size);
        ++block_->size;
    }
    block_->live = block_->size;
    old->~Block();
    ::operator delete(static_cast<void*>(old));
}

PropertyTable::Slot& PropertyTable::add(std::string_view key, uint8_t attributes, const Value& value) {
    const Value kept = value;  // it may lie in this table
    if (!block_) {
        reallocate(2);
    } else if (block_->size == block_->capacity) {
        // Deleted places are used again before the table grows
        const uint32_t live = block_->live;
        uint32_t capacity = block_->capacity;
        if (live >= capacity - capacity / 4) capacity = capacity < 16 ? std::max(2u, capacity * 2) : capacity + capacity / 2;
        reallocate(capacity);
    }
    const size_t hash = PropertyName::hashOf(key);
    const uint32_t place = block_->size;
    Slot* slot = new (&slots()[place]) Slot();
    slot->tag_ = reinterpret_cast<uint64_t>(PropertyName::acquire(key, hash)) | Slot::hashBits(hash) | (attributes & 7);
    slot->value_ = kept;
    if (block_->index) insertIndex(hash, place);
    ++block_->size;
    ++block_->live;
    return *slot;
}

void PropertyTable::setAccessor(Slot& slot, const PropertyDescriptor& descriptor) {
    if (slot.isAccessor()) {
        *slot.accessor_ = descriptor;
    } else {
        slot.accessor_ = new PropertyDescriptor(descriptor);
        slot.tag_ |= Slot::kAccessor;
    }
    slot.accessor_->accessor = true;
    slot.setAttributes(static_cast<uint8_t>(descriptor.attributes));
}

void PropertyTable::setData(Slot& slot, const Value& value, uint8_t attributes) {
    const Value kept = value;
    if (slot.isAccessor()) {
        delete slot.accessor_;
        slot.tag_ &= ~Slot::kAccessor;
    }
    slot.value_ = kept;
    slot.setAttributes(attributes);
}

void PropertyTable::remove(Slot& slot) {
    if (slot.isAccessor()) delete slot.accessor_;
    slot.pointer()->release();
    slot.tag_ = 0;
    slot.value_ = Value::undefined();
    if (--block_->live == 0) {  // start again: a cache filled and emptied over and over
        block_->size = 0;
        if (block_->index) std::fill_n(block_->index.get(), block_->indexMask + 1, 0u);
    }
}

void PropertyTable::destroy() {
    forEach([](Slot& slot) {
        if (slot.isAccessor()) delete slot.accessor_;
        slot.pointer()->release();
    });
    block_->~Block();
    ::operator delete(static_cast<void*>(block_));
    block_ = nullptr;
}

void PropertyTable::trace(Tracer& tracer) const {
    if (!block_) return;
    forEach([&](const Slot& slot) {
        tracer.value(slot.value());
        if (const PropertyDescriptor* pair = slot.accessor()) {
            tracer.value(pair->getter);
            tracer.value(pair->setter);
        }
    });
    if (block_->internalSlots) tracer.mapValues(*block_->internalSlots);
}

const Value* PropertyTable::internalSlot(const std::string& name) const {
    if (!block_ || !block_->internalSlots) return nullptr;
    auto it = block_->internalSlots->find(name);
    return it == block_->internalSlots->end() ? nullptr : &it->second;
}

void PropertyTable::setInternalSlot(const std::string& name, const Value& value) {
    if (!block_) reallocate(0);
    if (!block_->internalSlots) block_->internalSlots = std::make_unique<std::unordered_map<std::string, Value>>();
    (*block_->internalSlots)[name] = value;
}

} // namespace Zepra::Runtime
