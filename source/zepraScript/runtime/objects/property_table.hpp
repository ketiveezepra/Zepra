#pragma once

/**
 * @file property_table.hpp
 * @brief The named properties of one object, in insertion order
 *
 * One block of memory per object that has properties, 16 bytes a property,
 * made on first use. Names are shared by the whole engine (PropertyName), so
 * a thousand objects with an `id` hold its text once. Up to kLinear slots are
 * searched in order; a larger table has a hash index beside it.
 */

#include "value.hpp"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>

namespace Zepra::Runtime {

struct PropertyDescriptor;
class Tracer;

/**
 * @brief A property's name: one copy for the whole process, counted
 *
 * Tables of any thread may hold it. The text follows the header.
 */
class alignas(16) PropertyName {
public:
    static size_t hashOf(std::string_view text) { return std::hash<std::string_view>{}(text); }

    /// The shared name with this text; the caller owns one count
    static PropertyName* acquire(std::string_view text, size_t hash);
    void release();

    std::string_view text() const { return {reinterpret_cast<const char*>(this + 1), length_}; }
    size_t hash() const { return hash_; }

    /// How many names the process holds (tests)
    static size_t count();

private:
    PropertyName(size_t hash, uint32_t length) : hash_(hash), length_(length) {}

    size_t hash_;
    uint32_t length_;
    std::atomic<uint32_t> refs_{1};
};

class PropertyTable {
public:
    /// One property. The name's pointer leaves 4 low bits (names are aligned
    /// to 16) for the attributes, and 16 high ones for part of its hash, so a
    /// search reads a name only when it is almost surely the right one.
    class Slot {
    public:
        bool used() const { return tag_ != 0; }
        const PropertyName* name() const { return pointer(); }
        /// PropertyAttribute bits
        uint8_t attributes() const { return static_cast<uint8_t>(tag_ & 7); }
        void setAttributes(uint8_t attributes) { tag_ = (tag_ & ~uint64_t{7}) | (attributes & 7); }

        /// A getter/setter pair; its descriptor stays at one address
        bool isAccessor() const { return (tag_ & kAccessor) != 0; }
        PropertyDescriptor* accessor() const { return isAccessor() ? accessor_ : nullptr; }

        /// The plain value (an accessor has one too: what was last stored)
        const Value& value() const;
        void setValue(const Value& value);

    private:
        friend class PropertyTable;
        static constexpr uint64_t kAccessor = 8;
        static constexpr uint64_t kPointer = 0x0000FFFFFFFFFFF0ull;
        static uint64_t hashBits(size_t hash) { return static_cast<uint64_t>(hash) & 0xFFFF000000000000ull; }
        PropertyName* pointer() const { return reinterpret_cast<PropertyName*>(tag_ & kPointer); }
        bool matches(std::string_view key, size_t hash) const {
            return tag_ != 0 && (tag_ & 0xFFFF000000000000ull) == hashBits(hash) && pointer()->text() == key;
        }

        uint64_t tag_;  // 0: a deleted property's place
        union {
            Value value_;
            PropertyDescriptor* accessor_;
        };
        Slot() : tag_(0), value_() {}
    };

    PropertyTable() = default;
    ~PropertyTable() { if (block_) destroy(); }
    PropertyTable(const PropertyTable&) = delete;
    PropertyTable& operator=(const PropertyTable&) = delete;

    size_t size() const { return block_ ? block_->live : 0; }
    bool empty() const { return size() == 0; }

    /// The slot, valid until a property is added or removed; null when absent
    Slot* find(std::string_view key) {
        if (!block_ || block_->live == 0) return nullptr;
        return search(key, PropertyName::hashOf(key));
    }
    const Slot* find(std::string_view key) const { return const_cast<PropertyTable*>(this)->find(key); }

    /// Adds a property known to be absent, last in the order
    Slot& add(std::string_view key, uint8_t attributes, const Value& value);
    /// Makes a slot a getter/setter pair (or replaces the pair)
    static void setAccessor(Slot& slot, const PropertyDescriptor& descriptor);
    /// Makes a slot a data property
    static void setData(Slot& slot, const Value& value, uint8_t attributes);
    void remove(Slot& slot);

    /// Calls f(slot) for each property in insertion order. f must not add.
    template<typename F>
    void forEach(F&& f) {
        if (!block_) return;
        for (uint32_t i = 0; i < block_->size; ++i) {
            if (slots()[i].used()) f(slots()[i]);
        }
    }
    template<typename F>
    void forEach(F&& f) const {
        const_cast<PropertyTable*>(this)->forEach([&](Slot& slot) { f(static_cast<const Slot&>(slot)); });
    }

    void trace(Tracer& tracer) const;

    /// Internal slots ([[DateValue]], ...): few objects have any
    const Value* internalSlot(const std::string& name) const;
    void setInternalSlot(const std::string& name, const Value& value);

private:
    static constexpr uint32_t kLinear = 8;

    struct alignas(16) Block {  // the slots follow
        uint32_t size = 0;      // places used, deleted ones included
        uint32_t live = 0;
        uint32_t capacity = 0;
        uint32_t indexMask = 0;
        std::unique_ptr<uint32_t[]> index;  // place + 1, or 0; more than kLinear only
        std::unique_ptr<std::unordered_map<std::string, Value>> internalSlots;
    };

    Slot* slots() const { return reinterpret_cast<Slot*>(block_ + 1); }
    Slot* search(std::string_view key, size_t hash);
    void insertIndex(size_t hash, uint32_t place);
    void reallocate(uint32_t capacity);
    void destroy();

    Block* block_ = nullptr;
};

} // namespace Zepra::Runtime
