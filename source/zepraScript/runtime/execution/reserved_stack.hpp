#pragma once

/**
 * @file reserved_stack.hpp
 * @brief The VM's stacks: address space reserved once, memory taken as used
 *
 * A stack here never moves, so a pointer into it (an open upvalue's slot)
 * stays valid while its slot is in use. Only the pages a script has written
 * are resident, and release() gives pages back once a deep call chain is over.
 */

#include "memory/reserved_memory.hpp"
#include "runtime/objects/value.hpp"

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <type_traits>

namespace Zepra::Runtime {

using Memory::ReservedMemory;

/**
 * @brief The operand stack: the part of std::vector<Value> the VM uses, over
 * reserved memory
 *
 * capacity() is the hard limit and never changes. softLimit() is how far the
 * stack has been allowed to grow so far: VM::push checks against it, so the
 * VM learns when a script went deep and can give the pages back afterwards
 * (shrink()). Growing only moves the soft limit; no value moves.
 */
class ValueStack {
    static_assert(std::is_trivially_copyable<Value>::value && std::is_trivially_destructible<Value>::value,
                  "stack slots are raw memory");
public:
    /// What stays resident after a deep call chain ends: 64 KB of values
    static constexpr size_t kInitialSoftLimit = 8192;

    explicit ValueStack(size_t capacity)
        : memory_(capacity * sizeof(Value)),
          data_(static_cast<Value*>(memory_.data())),
          capacity_(capacity),
          softLimit_(capacity < kInitialSoftLimit ? capacity : kInitialSoftLimit) {}

    size_t size() const { return size_; }
    bool empty() const { return size_ == 0; }
    size_t capacity() const { return capacity_; }
    size_t softLimit() const { return softLimit_; }

    Value* data() { return data_; }
    const Value* data() const { return data_; }
    Value* begin() { return data_; }
    Value* end() { return data_ + size_; }
    const Value* begin() const { return data_; }
    const Value* end() const { return data_ + size_; }

    Value& operator[](size_t i) { return data_[i]; }
    const Value& operator[](size_t i) const { return data_[i]; }
    Value& back() { return data_[size_ - 1]; }
    const Value& back() const { return data_[size_ - 1]; }

    /// The caller has checked size() < softLimit() (VM::push)
    void push_back(Value value) { data_[size_++] = value; }
    void pop_back() { --size_; }

    /// Drops [first, end()): the stack only ever loses values from its top
    void erase(Value* first, Value* last) {
        (void)last;
        size_ = static_cast<size_t>(first - data_);
    }

    /// New slots are undefined, as std::vector::resize makes them
    void resize(size_t count) {
        if (count > size_) {
            if (!ensure(count)) throw std::runtime_error("Stack overflow");   // a RangeError in script
            for (size_t i = size_; i < count; ++i) data_[i] = Value();
        }
        size_ = count;
    }

    /// Allows the stack to hold `count` values; false past capacity(). The
    /// soft limit doubles, so a deepening call chain comes here a few times.
    bool ensure(size_t count) {
        if (count <= softLimit_) return true;
        if (count > capacity_) return false;
        size_t limit = softLimit_;
        while (limit < count) limit *= 2;
        softLimit_ = limit < capacity_ ? limit : capacity_;
        return true;
    }

    bool grown() const { return softLimit_ > kInitialSoftLimit; }

    /// After a deep call chain: gives back every page above the values in
    /// use (at least the initial part stays) and lowers the soft limit again
    void shrink() {
        if (!grown()) return;
        size_t keep = kInitialSoftLimit;
        while (keep < size_) keep *= 2;
        if (keep >= softLimit_) return;
        memory_.release(keep * sizeof(Value), softLimit_ * sizeof(Value));
        softLimit_ = keep;
    }

    size_t residentBytes() const { return memory_.residentBytes(); }

private:
    ReservedMemory memory_;
    Value* data_;
    size_t size_ = 0;
    size_t capacity_;
    size_t softLimit_;
};

} // namespace Zepra::Runtime
