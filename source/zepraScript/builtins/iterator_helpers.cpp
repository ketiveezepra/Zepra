// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file iterator_helpers.cpp
 * @brief The Iterator global and the methods of Iterator.prototype
 */

#include "builtins/iterator_helpers.hpp"
#include "builtins/builtin_helpers.hpp"
#include "builtins/list_iterator.hpp"
#include "builtins/object_builtins.hpp"
#include "builtins/reflect.hpp"
#include "runtime/execution/Sandbox.h"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/string_utf16.hpp"
#include "runtime/objects/well_known_symbols.hpp"

#include <cmath>
#include <exception>
#include <limits>
#include <utility>

namespace Zepra::Builtins {

using Runtime::Array;
using Runtime::FunctionCallInfo;
using Runtime::JSError;
using Runtime::PropertyAttribute;
using Runtime::PropertyDescriptor;
using Runtime::SecurityError;
using Runtime::Tracer;
using Runtime::VM;

namespace {

constexpr double kInfinity = std::numeric_limits<double>::infinity();
constexpr double kMaxSafeInteger = 9007199254740991.0;

const std::string& iteratorKey() {
    static const std::string key = Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::Iterator);
    return key;
}

VM& runningVM() {
    VM* vm = VM::current();
    if (!vm) throw JSError("TypeError", "Iterator used outside a running script");
    return *vm;
}

// "is an Object" in the standard's sense: a BigInt is a cell but a primitive
bool isJSObject(const Value& value) { return value.isObject() && !value.isBigInt(); }

bool isCallable(const Value& value) { return value.isObject() && value.asObject()->isFunction(); }

Value call(VM& vm, const Value& function, const Value& thisValue, const std::vector<Value>& args = {}) {
    if (!isCallable(function)) throw JSError("TypeError", "The iterator's method is not a function");
    return vm.executeCallback(static_cast<Function*>(function.asObject()), thisValue, args);
}

// GetMethod: undefined when absent or null
Value getMethod(VM& vm, const Value& target, const std::string& key) {
    const Value method = vm.getMember(target, key);
    if (method.isNullOrUndefined()) return Value::undefined();
    if (!isCallable(method)) {
        throw JSError("TypeError", (key == iteratorKey() ? std::string("[Symbol.iterator]") : key) + " is not a function");
    }
    return method;
}

double toNumber(VM& vm, const Value& value) {
    const Value primitive = isJSObject(value) ? vm.toPrimitiveValue(value, false) : value;
    if (primitive.isSymbol() || primitive.isBigInt()) {
        throw JSError("TypeError", std::string("Cannot convert a ") + (primitive.isSymbol() ? "Symbol" : "BigInt") +
                                   " value to a number");
    }
    return primitive.toNumber();
}

std::string toText(VM& vm, const Value& value) {
    const Value primitive = isJSObject(value) ? vm.toPrimitiveValue(value, true) : value;
    if (primitive.isSymbol()) throw JSError("TypeError", "Cannot convert a Symbol value to a string");
    return primitive.toString();
}

bool isIntegral(double number) { return std::isfinite(number) && std::trunc(number) == number; }

bool sameValueZero(const Value& a, const Value& b) {
    if (a.isNumber() && b.isNumber()) {
        return a.asNumber() == b.asNumber() || (std::isnan(a.asNumber()) && std::isnan(b.asNumber()));
    }
    return a.strictEquals(b);
}

// =============================================================================
// Iterator records (ECMA-262 7.4)
// =============================================================================

struct IteratorRecord {
    Value iterator;
    Value next;
    bool done = false;   // it ended or threw: such an iterator is never closed

    void trace(Tracer& tracer) const {
        tracer.value(iterator);
        tracer.value(next);
    }
};

IteratorRecord getIteratorDirect(VM& vm, const Value& object) {
    static const std::string kNext = "next";
    return {object, vm.getMember(object, kNext)};
}

IteratorRecord getIteratorFromMethod(VM& vm, const Value& object, const Value& method) {
    const Value iterator = call(vm, method, object);
    if (!isJSObject(iterator)) throw JSError("TypeError", "Result of the Symbol.iterator method is not an object");
    return getIteratorDirect(vm, iterator);
}

IteratorRecord getIterator(VM& vm, const Value& object) {
    const Value method = getMethod(vm, object, iteratorKey());
    if (method.isUndefined()) throw JSError("TypeError", "The value is not iterable");
    return getIteratorFromMethod(vm, object, method);
}

// An iterable, or an iterator taken as it is; of the primitives at most strings
IteratorRecord getIteratorFlattenable(VM& vm, const Value& object, bool acceptStrings) {
    if (!isJSObject(object) && !(acceptStrings && object.isString())) {
        throw JSError("TypeError", "The value is not an object");
    }
    const Value method = getMethod(vm, object, iteratorKey());
    if (!method.isUndefined()) return getIteratorFromMethod(vm, object, method);
    if (!isJSObject(object)) throw JSError("TypeError", "The value is not iterable");
    return getIteratorDirect(vm, object);
}

// IteratorStep: the result object of next(), undefined at the end
Value stepResult(VM& vm, IteratorRecord& record) {
    static const std::string kDone = "done";
    record.done = true;   // stays so when next() or a getter throws
    if (!isCallable(record.next)) throw JSError("TypeError", "The iterator's next is not a function");
    const Value result = call(vm, record.next, record.iterator);
    if (!isJSObject(result)) throw JSError("TypeError", "Iterator result is not an object");
    if (vm.getMember(result, kDone).toBoolean()) return Value::undefined();
    record.done = false;
    return result;
}

// IteratorStepValue: false at the end
bool stepValue(VM& vm, IteratorRecord& record, Value& value) {
    static const std::string kValue = "value";
    const Value result = stepResult(vm, record);
    if (result.isUndefined()) return false;
    record.done = true;
    value = vm.getMember(result, kValue);
    record.done = false;
    return true;
}

// IteratorClose with a normal or return completion
void closeIterator(VM& vm, IteratorRecord& record) {
    static const std::string kReturn = "return";
    if (record.done) return;
    record.done = true;
    const Value method = getMethod(vm, record.iterator, kReturn);
    if (method.isUndefined()) return;
    if (!isJSObject(call(vm, method, record.iterator))) {
        throw JSError("TypeError", "Result of the iterator's return() is not an object");
    }
}

// IteratorClose with a throw completion, which goes on: an error of return()
// is dropped. A script being stopped (SecurityError) runs no more code.
void closeAfterThrow(VM& vm, IteratorRecord& record) {
    try {
        closeIterator(vm, record);
    } catch (const SecurityError&) {
        throw;
    } catch (const std::exception&) {
    }
}

// IfAbruptCloseIterator: runs `body`, and closes the iterator when it throws
template <typename Body>
auto closingOnThrow(VM& vm, IteratorRecord& record, Body body) {
    try {
        return body();
    } catch (const SecurityError&) {
        throw;
    } catch (const std::exception&) {
        closeAfterThrow(vm, record);
        throw;
    }
}

[[noreturn]] void closeAndThrow(VM& vm, IteratorRecord& record, const char* type, const std::string& message) {
    closeAfterThrow(vm, record);
    throw JSError(type, message);
}

// IteratorCloseAll: the last one first. `completion` is the error that goes
// on, if any; the first error of a return() becomes it otherwise.
void closeAll(VM& vm, std::vector<IteratorRecord>& records, std::exception_ptr completion = nullptr) {
    for (size_t i = records.size(); i-- > 0;) {
        if (completion) {
            closeAfterThrow(vm, records[i]);
            continue;
        }
        try {
            closeIterator(vm, records[i]);
        } catch (const SecurityError&) {
            throw;
        } catch (const std::exception&) {
            completion = std::current_exception();
        }
    }
    if (completion) std::rethrow_exception(completion);
}

// IfAbruptCloseIterators
template <typename Body>
auto closingAllOnThrow(VM& vm, std::vector<IteratorRecord>& records, Body body) {
    try {
        return body();
    } catch (const SecurityError&) {
        throw;
    } catch (const std::exception&) {
        closeAll(vm, records, std::current_exception());
        throw;
    }
}

// =============================================================================
// Iterator helper objects
// =============================================================================

/**
 * What the lazy methods return: a "generator" whose body is step(). The state
 * says whether it runs now, so that a callback cannot re-enter it.
 */
class IteratorHelper : public Object {
public:
    // GeneratorResume with a normal completion
    Value resume(VM& vm) {
        validate();
        if (state_ == State::Completed) return iterationResult(vm, Value::undefined(), true);
        Value value;
        if (!run([&] { return step(vm, value); })) return iterationResult(vm, Value::undefined(), true);
        return iterationResult(vm, value, false);
    }

    // %IteratorHelperPrototype%.return
    Value finish(VM& vm) {
        validate();
        if (state_ == State::Start) {
            state_ = State::Completed;
            close(vm);
        } else if (state_ == State::Yielded) {
            run([&] { close(vm); return false; });
        }
        return iterationResult(vm, Value::undefined(), true);
    }

protected:
    /** Runs to the next yield, whose value goes to `out`; false when the body returned */
    virtual bool step(VM& vm, Value& out) = 0;
    /** Closes what it reads from: return() was called before the first step or at a yield */
    virtual void close(VM& vm) = 0;

private:
    enum class State : uint8_t { Start, Yielded, Running, Completed };

    void validate() const {
        if (state_ == State::Running) throw JSError("TypeError", "Iterator helper is already running");
    }

    template <typename Body>
    bool run(Body body) {
        state_ = State::Running;
        bool yielded = false;
        struct Leave {
            State& state;
            const bool& yielded;
            ~Leave() { state = yielded ? State::Yielded : State::Completed; }
        } leave{state_, yielded};
        yielded = body();
        return yielded;
    }

    State state_ = State::Start;
};

/** A helper over one iterator */
class SourceHelper : public IteratorHelper {
public:
    explicit SourceHelper(const IteratorRecord& source) : source_(source) {}

    void trace(Tracer& tracer) const override {
        Object::trace(tracer);
        source_.trace(tracer);
    }

protected:
    void close(VM& vm) override { closeIterator(vm, source_); }

    IteratorRecord source_;
    double counter_ = 0;
};

/** One that calls back: fn(value, counter) */
class CallbackHelper : public SourceHelper {
public:
    CallbackHelper(const IteratorRecord& source, const Value& callback) : SourceHelper(source), callback_(callback) {}

    void trace(Tracer& tracer) const override {
        SourceHelper::trace(tracer);
        tracer.value(callback_);
    }

protected:
    Value callBack(VM& vm, const Value& value) {
        return call(vm, callback_, Value::undefined(), {value, Value::number(counter_++)});
    }

    Value callback_;
};

class MapHelper final : public CallbackHelper {
    using CallbackHelper::CallbackHelper;

    bool step(VM& vm, Value& out) override {
        Value value;
        if (!stepValue(vm, source_, value)) return false;
        out = closingOnThrow(vm, source_, [&] { return callBack(vm, value); });
        return true;
    }
};

class FilterHelper final : public CallbackHelper {
    using CallbackHelper::CallbackHelper;

    bool step(VM& vm, Value& out) override {
        while (stepValue(vm, source_, out)) {
            if (closingOnThrow(vm, source_, [&] { return callBack(vm, out); }).toBoolean()) return true;
        }
        return false;
    }
};

class FlatMapHelper final : public CallbackHelper {
    using CallbackHelper::CallbackHelper;

public:
    void trace(Tracer& tracer) const override {
        CallbackHelper::trace(tracer);
        inner_.trace(tracer);
    }

private:
    bool step(VM& vm, Value& out) override {
        for (;;) {
            if (!inner_.done && closingOnThrow(vm, source_, [&] { return stepValue(vm, inner_, out); })) return true;
            inner_ = {Value::undefined(), Value::undefined(), true};
            Value value;
            if (!stepValue(vm, source_, value)) return false;
            inner_ = closingOnThrow(vm, source_, [&] {
                return getIteratorFlattenable(vm, callBack(vm, value), false);
            });
            gcWrite(inner_.iterator);
            gcWrite(inner_.next);
        }
    }

    void close(VM& vm) override {
        closingOnThrow(vm, source_, [&] { closeIterator(vm, inner_); });
        closeIterator(vm, source_);
    }

    IteratorRecord inner_{Value::undefined(), Value::undefined(), true};
};

class TakeHelper final : public SourceHelper {
public:
    TakeHelper(const IteratorRecord& source, double limit) : SourceHelper(source), remaining_(limit) {}

private:
    bool step(VM& vm, Value& out) override {
        if (remaining_ == 0) {
            closeIterator(vm, source_);
            return false;
        }
        --remaining_;   // infinity stays
        return stepValue(vm, source_, out);
    }

    double remaining_;
};

class DropHelper final : public SourceHelper {
public:
    DropHelper(const IteratorRecord& source, double limit) : SourceHelper(source), remaining_(limit) {}

private:
    bool step(VM& vm, Value& out) override {
        for (; remaining_ > 0; --remaining_) {
            if (stepResult(vm, source_).isUndefined()) return false;
        }
        return stepValue(vm, source_, out);
    }

    double remaining_;
};

/** chunks(size), and windows(size): the same but it keeps all but the first value for the next one */
class BufferHelper final : public SourceHelper {
public:
    enum class Mode : uint8_t { Chunks, Windows, PartialWindows };

    BufferHelper(const IteratorRecord& source, double size, Mode mode)
        : SourceHelper(source), size_(static_cast<size_t>(size)), mode_(mode) {}

    void trace(Tracer& tracer) const override {
        SourceHelper::trace(tracer);
        tracer.values(buffer_);
    }

private:
    bool step(VM& vm, Value& out) override {
        if (source_.done) return false;   // its last, partial buffer was yielded
        Value value;
        while (stepValue(vm, source_, value)) {
            if (buffer_.size() == size_) buffer_.erase(buffer_.begin());
            buffer_.push_back(value);
            gcWrite(value);
            if (buffer_.size() < size_) continue;
            out = Value::object(new Array(buffer_));
            if (mode_ == Mode::Chunks) buffer_.clear();
            return true;
        }
        const bool partial = !buffer_.empty() && buffer_.size() < size_ && mode_ != Mode::Windows;
        if (partial) out = Value::object(new Array(std::move(buffer_)));
        buffer_.clear();
        return partial;
    }

    std::vector<Value> buffer_;
    size_t size_;
    Mode mode_;
};

/** Iterator.concat: opens each iterable when the one before it has ended */
class ConcatHelper final : public IteratorHelper {
public:
    struct Item {
        Value iterable;
        Value open;   // its [Symbol.iterator]
    };

    explicit ConcatHelper(std::vector<Item> items) : items_(std::move(items)) {}

    void trace(Tracer& tracer) const override {
        Object::trace(tracer);
        for (const Item& item : items_) {
            tracer.value(item.iterable);
            tracer.value(item.open);
        }
        current_.trace(tracer);
    }

private:
    bool step(VM& vm, Value& out) override {
        for (;;) {
            if (!current_.done && stepValue(vm, current_, out)) return true;
            current_ = {Value::undefined(), Value::undefined(), true};
            if (index_ == items_.size()) return false;
            const Item item = std::exchange(items_[index_++], {});
            current_ = getIteratorFromMethod(vm, item.iterable, item.open);
            gcWrite(current_.iterator);
            gcWrite(current_.next);
        }
    }

    void close(VM& vm) override { closeIterator(vm, current_); }

    std::vector<Item> items_;
    size_t index_ = 0;
    IteratorRecord current_{Value::undefined(), Value::undefined(), true};
};

/** Iterator.zip and Iterator.zipKeyed */
class ZipHelper final : public IteratorHelper {
public:
    enum class Mode : uint8_t { Shortest, Longest, Strict };

    ZipHelper(std::vector<IteratorRecord> sources, Mode mode, std::vector<Value> padding)
        : sources_(std::move(sources)), padding_(std::move(padding)), mode_(mode) {}

    /** zipKeyed: the results are objects with these property names */
    void setKeys(std::vector<std::string> keys) {
        keys_ = std::move(keys);
        keyed_ = true;
    }

    void trace(Tracer& tracer) const override {
        Object::trace(tracer);
        for (const IteratorRecord& source : sources_) source.trace(tracer);
        tracer.values(padding_);
    }

private:
    bool step(VM& vm, Value& out) override {
        if (sources_.empty()) return false;
        std::vector<Value> results;
        results.reserve(sources_.size());
        for (size_t i = 0; i < sources_.size(); ++i) {
            IteratorRecord& source = sources_[i];
            Value value;
            // Only "longest" goes on with sources that have ended
            const bool ended = source.done ||
                !closingAllOnThrow(vm, sources_, [&] { return stepValue(vm, source, value); });
            if (ended) {
                if (mode_ == Mode::Shortest) {
                    closeAll(vm, sources_);
                    return false;
                }
                if (mode_ == Mode::Strict) {
                    requireAllEnded(vm, i);
                    return false;
                }
                bool open = false;
                for (const IteratorRecord& other : sources_) open = open || !other.done;
                if (!open) return false;
                value = padding_[i];
            }
            results.push_back(value);
        }
        out = finishResults(vm, std::move(results));
        return true;
    }

    // "strict": source `i` has ended, so it must be the first and every other must end too
    void requireAllEnded(VM& vm, size_t i) {
        closingAllOnThrow(vm, sources_, [&] {
            bool same = i == 0;
            for (size_t k = 1; same && k < sources_.size(); ++k) same = stepResult(vm, sources_[k]).isUndefined();
            if (!same) throw JSError("TypeError", "The zipped iterators have different lengths");
        });
    }

    Value finishResults(VM& vm, std::vector<Value> results) const {
        if (!keyed_) return Value::object(new Array(std::move(results)));
        const Value object = Value::object(new Object());
        for (size_t i = 0; i < keys_.size(); ++i) vm.setMember(object, keys_[i], results[i]);
        return object;
    }

    void close(VM& vm) override { closeAll(vm, sources_); }

    std::vector<IteratorRecord> sources_;   // one that ended is `done`
    std::vector<Value> padding_;            // "longest": one value per source
    std::vector<std::string> keys_;
    Mode mode_;
    bool keyed_ = false;
};

template <typename Helper, typename... Args>
Value makeHelper(VM& vm, Args&&... args) {
    auto* helper = new Helper(std::forward<Args>(args)...);
    helper->setPrototype(IteratorPrototype::of(vm)->helperPrototype());
    return Value::object(helper);
}

/** What Iterator.from gives for an iterator that does not inherit from Iterator.prototype */
class WrappedIterator final : public Object {
public:
    explicit WrappedIterator(const IteratorRecord& iterated) : iterated_(iterated) {}

    const IteratorRecord& iterated() const { return iterated_; }

    void trace(Tracer& tracer) const override {
        Object::trace(tracer);
        iterated_.trace(tracer);
    }

private:
    IteratorRecord iterated_;
};

template <typename T>
T& receiver(const FunctionCallInfo& info, const char* method) {
    const Value self = info.thisValue();
    auto* object = self.isObject() ? dynamic_cast<T*>(self.asObject()) : nullptr;
    if (!object) throw JSError("TypeError", std::string(method) + " called on an incompatible receiver");
    return *object;
}

Object* createHelperPrototype(Object* iteratorPrototype) {
    auto* prototype = new Object();
    prototype->setPrototype(iteratorPrototype);
    defineStandardMethod(prototype, "next", [](const FunctionCallInfo& info) -> Value {
        return receiver<IteratorHelper>(info, "Iterator helper next").resume(runningVM());
    }, 0);
    defineStandardMethod(prototype, "return", [](const FunctionCallInfo& info) -> Value {
        return receiver<IteratorHelper>(info, "Iterator helper return").finish(runningVM());
    }, 0);
    PropertyDescriptor tag;
    tag.value = makeString("Iterator Helper");
    tag.attributes = PropertyAttribute::Configurable;
    prototype->defineProperty(Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::ToStringTag), tag);
    return prototype;
}

Object* createWrapPrototype(Object* iteratorPrototype) {
    auto* prototype = new Object();
    prototype->setPrototype(iteratorPrototype);
    defineStandardMethod(prototype, "next", [](const FunctionCallInfo& info) -> Value {
        const IteratorRecord& iterated = receiver<WrappedIterator>(info, "Wrapped iterator next").iterated();
        return call(runningVM(), iterated.next, iterated.iterator);
    }, 0);
    defineStandardMethod(prototype, "return", [](const FunctionCallInfo& info) -> Value {
        const Value iterator = receiver<WrappedIterator>(info, "Wrapped iterator return").iterated().iterator;
        VM& vm = runningVM();
        const Value method = getMethod(vm, iterator, "return");
        if (method.isUndefined()) return iterationResult(vm, Value::undefined(), true);
        return call(vm, method, iterator);
    }, 0);
    return prototype;
}

// =============================================================================
// Iterator.prototype
// =============================================================================

// `this` before its next was read: an argument that is refused closes it
IteratorRecord thisIterator(const FunctionCallInfo& info, const char* method) {
    if (!isJSObject(info.thisValue())) {
        throw JSError("TypeError", std::string("Iterator.prototype.") + method + " called on a value that is not an object");
    }
    return {info.thisValue(), Value::undefined()};
}

// The methods that take a callback: checks it, then reads next
IteratorRecord thisWithCallback(VM& vm, const FunctionCallInfo& info, const char* method) {
    IteratorRecord record = thisIterator(info, method);
    if (!isCallable(info.argument(0))) {
        closeAndThrow(vm, record, "TypeError", std::string("Iterator.prototype.") + method + " needs a function");
    }
    return getIteratorDirect(vm, record.iterator);
}

// take and drop
double limitArgument(VM& vm, IteratorRecord& record, const Value& argument) {
    const double number = closingOnThrow(vm, record, [&] { return toNumber(vm, argument); });
    const double limit = std::trunc(number);
    if (std::isnan(limit) || limit < 0 || (limit > kMaxSafeInteger && limit != kInfinity)) {
        closeAndThrow(vm, record, "RangeError", "The limit must be a positive safe integer or Infinity");
    }
    return limit;
}

// chunks and windows
double sizeArgument(VM& vm, IteratorRecord& record, const Value& argument, const char* what) {
    if (!argument.isNumber() || !isIntegral(argument.asNumber())) {
        closeAndThrow(vm, record, "TypeError", std::string(what) + " must be an integer");
    }
    const double size = argument.asNumber();
    if (size < 1 || size > 4294967295.0) {
        closeAndThrow(vm, record, "RangeError", std::string(what) + " must be between 1 and 2^32 - 1");
    }
    return size;
}

template <typename Helper>
Value callbackHelper(const FunctionCallInfo& info, const char* method) {
    VM& vm = runningVM();
    const IteratorRecord source = thisWithCallback(vm, info, method);
    return makeHelper<Helper>(vm, source, info.argument(0));
}

template <typename Helper>
Value limitHelper(const FunctionCallInfo& info, const char* method) {
    VM& vm = runningVM();
    IteratorRecord record = thisIterator(info, method);
    const double limit = limitArgument(vm, record, info.argument(0));
    return makeHelper<Helper>(vm, getIteratorDirect(vm, record.iterator), limit);
}

Value chunks(const FunctionCallInfo& info) {
    VM& vm = runningVM();
    IteratorRecord record = thisIterator(info, "chunks");
    const double size = sizeArgument(vm, record, info.argument(0), "The chunk size");
    return makeHelper<BufferHelper>(vm, getIteratorDirect(vm, record.iterator), size, BufferHelper::Mode::Chunks);
}

Value windows(const FunctionCallInfo& info) {
    VM& vm = runningVM();
    IteratorRecord record = thisIterator(info, "windows");
    const double size = sizeArgument(vm, record, info.argument(0), "The window size");
    auto mode = BufferHelper::Mode::Windows;
    const Value undersized = info.argument(1);
    if (!undersized.isUndefined()) {
        const std::string text = undersized.isString() ? undersized.asString()->value() : std::string();
        if (text == "allow-partial") mode = BufferHelper::Mode::PartialWindows;
        else if (text != "only-full") {
            closeAndThrow(vm, record, "TypeError", "undersized must be \"only-full\" or \"allow-partial\"");
        }
    }
    return makeHelper<BufferHelper>(vm, getIteratorDirect(vm, record.iterator), size, mode);
}

Value reduce(const FunctionCallInfo& info) {
    VM& vm = runningVM();
    IteratorRecord source = thisWithCallback(vm, info, "reduce");
    double counter = 0;
    Value accumulator = info.argument(1);
    if (info.argumentCount() < 2) {
        if (!stepValue(vm, source, accumulator)) {
            throw JSError("TypeError", "Reduce of empty iterator with no initial value");
        }
        counter = 1;
    }
    Value value;
    while (stepValue(vm, source, value)) {
        accumulator = closingOnThrow(vm, source, [&] {
            return call(vm, info.argument(0), Value::undefined(), {accumulator, value, Value::number(counter++)});
        });
    }
    return accumulator;
}

Value toArray(const FunctionCallInfo& info) {
    VM& vm = runningVM();
    IteratorRecord source = getIteratorDirect(vm, thisIterator(info, "toArray").iterator);
    std::vector<Value> items;
    Value value;
    while (stepValue(vm, source, value)) items.push_back(value);
    return Value::object(new Array(std::move(items)));
}

// forEach, some, every and find: calls the callback with each value until
// `stop(value, answer)`, which closes the iterator; false when it never did
template <typename Stop>
bool visit(const FunctionCallInfo& info, const char* method, Stop stop) {
    VM& vm = runningVM();
    IteratorRecord source = thisWithCallback(vm, info, method);
    double counter = 0;
    Value value;
    while (stepValue(vm, source, value)) {
        const Value answer = closingOnThrow(vm, source, [&] {
            return call(vm, info.argument(0), Value::undefined(), {value, Value::number(counter++)});
        });
        if (stop(value, answer)) {
            closeIterator(vm, source);
            return true;
        }
    }
    return false;
}

Value includes(const FunctionCallInfo& info) {
    VM& vm = runningVM();
    IteratorRecord record = thisIterator(info, "includes");
    const Value skipped = info.argument(1);
    double skip = 0;
    if (!skipped.isUndefined()) {
        skip = skipped.isNumber() ? skipped.asNumber() : std::nan("");
        if (!isIntegral(skip) && !std::isinf(skip)) {
            closeAndThrow(vm, record, "TypeError", "The number of skipped elements must be an integer or infinite");
        }
        if (skip < 0 || (skip > kMaxSafeInteger && skip != kInfinity)) {
            closeAndThrow(vm, record, "RangeError", "The number of skipped elements is out of range");
        }
    }
    IteratorRecord source = getIteratorDirect(vm, record.iterator);
    Value value;
    while (stepValue(vm, source, value)) {
        if (skip > 0) {
            --skip;
        } else if (sameValueZero(value, info.argument(0))) {
            closeIterator(vm, source);
            return Value::boolean(true);
        }
    }
    return Value::boolean(false);
}

Value join(const FunctionCallInfo& info) {
    VM& vm = runningVM();
    IteratorRecord record = thisIterator(info, "join");
    const std::string separator = info.argument(0).isUndefined()
        ? std::string(",")
        : closingOnThrow(vm, record, [&] { return toText(vm, info.argument(0)); });
    IteratorRecord source = getIteratorDirect(vm, record.iterator);
    std::string text;
    auto append = [&text](const std::string& piece) {
        if (Runtime::Utf16::needsSurrogateJoin(text, piece)) text = Runtime::Utf16::joinSurrogates(text, piece);
        else text += piece;
    };
    bool first = true;
    Value value;
    while (stepValue(vm, source, value)) {
        if (!first) append(separator);
        first = false;
        if (!value.isNullOrUndefined()) append(closingOnThrow(vm, source, [&] { return toText(vm, value); }));
    }
    return makeString(text);
}

// Iterator.prototype.constructor and [Symbol.toStringTag] are accessors: pages
// assign them on objects that inherit from here (regenerator-runtime does), and
// a read-only data property would refuse that (SetterThatIgnoresPrototypeProperties)
void defineWeirdAccessor(Object* home, const std::string& key, const std::string& name, const Value& value) {
    PropertyDescriptor accessor;
    accessor.attributes = PropertyAttribute::Configurable;
    accessor.getter = Value::object(Runtime::retaining(
        standardFunction("get " + name, [value](const FunctionCallInfo&) -> Value { return value; }, 0), value));
    accessor.setter = Value::object(Runtime::retaining(standardFunction("set " + name,
        [home, key, name](const FunctionCallInfo& info) -> Value {
            const Value self = info.thisValue();
            if (!isJSObject(self)) throw JSError("TypeError", "Cannot set " + name + " on a value that is not an object");
            Object* object = self.asObject();
            bool set = false;
            if (object == home) {
                // As if it were a read-only property of this object
            } else if (object->isAnyProxy() || object->describeOwnProperty(key)) {
                set = runningVM().setMember(object, key, info.argument(0), self);
            } else {
                PropertyDescriptor own;
                own.value = info.argument(0);
                set = object->defineProperty(key, own);
            }
            if (!set) throw JSError("TypeError", "Cannot assign to read only property '" + name + "'");
            return Value::undefined();
        }, 1), home));
    home->defineProperty(key, accessor);
}

void fillIteratorPrototype(Object* prototype) {
    auto method = [prototype](const char* name, size_t arity, Runtime::BuiltinFn fn) {
        defineStandardMethod(prototype, name, std::move(fn), arity);
    };
    method("map", 1, [](const FunctionCallInfo& info) { return callbackHelper<MapHelper>(info, "map"); });
    method("filter", 1, [](const FunctionCallInfo& info) { return callbackHelper<FilterHelper>(info, "filter"); });
    method("flatMap", 1, [](const FunctionCallInfo& info) { return callbackHelper<FlatMapHelper>(info, "flatMap"); });
    method("take", 1, [](const FunctionCallInfo& info) { return limitHelper<TakeHelper>(info, "take"); });
    method("drop", 1, [](const FunctionCallInfo& info) { return limitHelper<DropHelper>(info, "drop"); });
    method("chunks", 1, chunks);
    method("windows", 1, windows);
    method("reduce", 1, reduce);
    method("toArray", 0, toArray);
    method("forEach", 1, [](const FunctionCallInfo& info) {
        visit(info, "forEach", [](const Value&, const Value&) { return false; });
        return Value::undefined();
    });
    method("some", 1, [](const FunctionCallInfo& info) {
        return Value::boolean(visit(info, "some", [](const Value&, const Value& answer) { return answer.toBoolean(); }));
    });
    method("every", 1, [](const FunctionCallInfo& info) {
        return Value::boolean(!visit(info, "every", [](const Value&, const Value& answer) { return !answer.toBoolean(); }));
    });
    method("find", 1, [](const FunctionCallInfo& info) {
        Value found;
        visit(info, "find", [&found](const Value& value, const Value& answer) {
            if (!answer.toBoolean()) return false;
            found = value;
            return true;
        });
        return found;
    });
    method("includes", 1, includes);
    method("join", 1, join);

    defineStandardMethod(prototype, "[Symbol.dispose]", [](const FunctionCallInfo& info) -> Value {
        VM& vm = runningVM();
        const Value method = getMethod(vm, info.thisValue(), "return");
        if (!method.isUndefined()) call(vm, method, info.thisValue());
        return Value::undefined();
    }, 0, Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::Dispose));
}

// =============================================================================
// Statics
// =============================================================================

Value from(const FunctionCallInfo& info) {
    VM& vm = runningVM();
    const IteratorRecord record = getIteratorFlattenable(vm, info.argument(0), true);
    IteratorPrototype* prototype = IteratorPrototype::of(vm);
    if (inheritsFrom(record.iterator.asObject(), prototype)) return record.iterator;
    auto* wrapper = new WrappedIterator(record);
    wrapper->setPrototype(prototype->wrapPrototype());
    return Value::object(wrapper);
}

Value concat(const FunctionCallInfo& info) {
    VM& vm = runningVM();
    std::vector<ConcatHelper::Item> items;
    items.reserve(info.argumentCount());
    for (const Value& item : info.arguments()) {
        if (!isJSObject(item)) throw JSError("TypeError", "Iterator.concat takes iterable objects");
        const Value open = getMethod(vm, item, iteratorKey());
        if (open.isUndefined()) throw JSError("TypeError", "Iterator.concat takes iterable objects");
        items.push_back({item, open});
    }
    return makeHelper<ConcatHelper>(vm, std::move(items));
}

struct ZipOptions {
    ZipHelper::Mode mode = ZipHelper::Mode::Shortest;
    Value padding;
};

ZipOptions zipOptions(VM& vm, const FunctionCallInfo& info, const char* method) {
    const std::string name = std::string("Iterator.") + method;
    if (!isJSObject(info.argument(0))) throw JSError("TypeError", name + " takes an object of iterables");
    ZipOptions options;
    const Value argument = info.argument(1);
    if (argument.isUndefined()) return options;
    if (!isJSObject(argument)) throw JSError("TypeError", name + ": the options are not an object");

    const Value mode = vm.getMember(argument, "mode");
    if (!mode.isUndefined()) {
        const std::string text = mode.isString() ? mode.asString()->value() : std::string();
        if (text == "longest") options.mode = ZipHelper::Mode::Longest;
        else if (text == "strict") options.mode = ZipHelper::Mode::Strict;
        else if (text != "shortest") {
            throw JSError("TypeError", name + ": the mode must be \"shortest\", \"longest\" or \"strict\"");
        }
    }
    if (options.mode == ZipHelper::Mode::Longest) {
        options.padding = vm.getMember(argument, "padding");
        if (!options.padding.isUndefined() && !isJSObject(options.padding)) {
            throw JSError("TypeError", name + ": the padding is not an object");
        }
    }
    return options;
}

Value zip(const FunctionCallInfo& info) {
    VM& vm = runningVM();
    const ZipOptions options = zipOptions(vm, info, "zip");

    std::vector<IteratorRecord> sources;
    IteratorRecord input = getIterator(vm, info.argument(0));
    Value item;
    while (closingAllOnThrow(vm, sources, [&] { return stepValue(vm, input, item); })) {
        try {
            sources.push_back(getIteratorFlattenable(vm, item, false));
        } catch (const SecurityError&) {
            throw;
        } catch (const std::exception&) {
            // The input itself is closed after the iterators it gave
            sources.insert(sources.begin(), input);
            closeAll(vm, sources, std::current_exception());
        }
    }

    std::vector<Value> padding;
    if (options.mode == ZipHelper::Mode::Longest) {
        padding.resize(sources.size());
        if (!options.padding.isUndefined()) {
            closingAllOnThrow(vm, sources, [&] {
                IteratorRecord values = getIterator(vm, options.padding);
                for (size_t i = 0; i < padding.size() && stepValue(vm, values, padding[i]); ++i) {}
                closeIterator(vm, values);
            });
        }
    }
    return makeHelper<ZipHelper>(vm, std::move(sources), options.mode, std::move(padding));
}

std::string propertyName(const Value& key) {
    return key.isSymbol() ? Runtime::symbolPropertyKey(key.asSymbol()) : key.toString();
}

Value zipKeyed(const FunctionCallInfo& info) {
    VM& vm = runningVM();
    const ZipOptions options = zipOptions(vm, info, "zipKeyed");
    const Value iterables = info.argument(0);

    // Through the built-ins, which know how a proxy answers
    const std::vector<Value> ownKeysArguments{iterables};
    const Value allKeys = ReflectBuiltin::ownKeys(
        FunctionCallInfo(info.context(), Value::undefined(), ownKeysArguments));
    std::vector<IteratorRecord> sources;
    std::vector<std::string> keys;
    closingAllOnThrow(vm, sources, [&] {
        for (const Value& key : static_cast<Array*>(allKeys.asObject())->elements()) {
            const std::vector<Value> arguments{iterables, key};
            const Value descriptor = ObjectBuiltin::getOwnPropertyDescriptor(
                FunctionCallInfo(info.context(), Value::undefined(), arguments));
            if (!descriptor.isObject() || !vm.getMember(descriptor, "enumerable").toBoolean()) continue;
            std::string name = propertyName(key);
            const Value value = vm.getMember(iterables, name);
            if (value.isUndefined()) continue;
            keys.push_back(std::move(name));
            sources.push_back(getIteratorFlattenable(vm, value, false));
        }
    });

    std::vector<Value> padding;
    if (options.mode == ZipHelper::Mode::Longest) {
        padding.resize(sources.size());
        if (!options.padding.isUndefined()) {
            closingAllOnThrow(vm, sources, [&] {
                for (size_t i = 0; i < keys.size(); ++i) padding[i] = vm.getMember(options.padding, keys[i]);
            });
        }
    }
    const Value helper = makeHelper<ZipHelper>(vm, std::move(sources), options.mode, std::move(padding));
    static_cast<ZipHelper*>(helper.asObject())->setKeys(std::move(keys));
    return helper;
}

} // namespace

void forEachValue(VM& vm, const Value& iterable, const std::function<void(const Value&)>& each) {
    const Value method = getMethod(vm, iterable, iteratorKey());
    if (method.isUndefined()) throw JSError("TypeError", "The value is not iterable");
    if (iterable.isObject() && iterable.asObject()->isArray()) {
        // An array with the built-in iterator: no result object per element
        const Value builtin = vm.getMember(Value::object(vm.homeOf(iterable.asObject()).intrinsic(VM::Intrinsic::Array)), "values");
        if (builtin.isObject() && builtin.asObject() == method.asObject()) {
            vm.forOf(iterable, [&each](const Value& value) { each(value); return true; });
            return;
        }
    }
    IteratorRecord record = getIteratorFromMethod(vm, iterable, method);
    Value value;
    while (stepValue(vm, record, value)) closingOnThrow(vm, record, [&] { each(value); });
}

Function* createIteratorConstructor(VM& vm) {
    IteratorPrototype* prototype = IteratorPrototype::of(vm);

    // Abstract: only a subclass can be constructed. `new Iterator()` arrives
    // with an object that inherits from Iterator.prototype directly.
    auto* constructor = Runtime::retaining(new Function("Iterator", [prototype](const FunctionCallInfo& info) -> Value {
        const Value self = info.thisValue();
        if (!isJSObject(self) || self.asObject()->prototype() == prototype ||
            !inheritsFrom(self.asObject(), prototype)) {
            throw JSError("TypeError", "Iterator is an abstract class: only its subclasses can be constructed");
        }
        return Value::undefined();
    }, 0), prototype);
    PropertyDescriptor own;
    own.attributes = PropertyAttribute::Configurable;
    own.value = Value::number(0);
    constructor->defineProperty("length", own);
    own.value = makeString("Iterator");
    constructor->defineProperty("name", own);
    defineConstant(constructor, "prototype", Value::object(prototype));
    defineStandardMethod(constructor, "from", from, 1);
    defineStandardMethod(constructor, "concat", concat, 0);
    defineStandardMethod(constructor, "zip", zip, 1);
    defineStandardMethod(constructor, "zipKeyed", zipKeyed, 1);

    fillIteratorPrototype(prototype);
    defineWeirdAccessor(prototype, "constructor", "constructor", Value::object(constructor));
    defineWeirdAccessor(prototype, Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::ToStringTag),
                        "[Symbol.toStringTag]", makeString("Iterator"));
    prototype->setHelperPrototypes(createHelperPrototype(prototype), createWrapPrototype(prototype));
    return constructor;
}

} // namespace Zepra::Builtins
