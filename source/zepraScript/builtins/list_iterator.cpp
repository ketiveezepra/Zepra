// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file list_iterator.cpp
 * @brief %IteratorPrototype%, and iterator objects over a fixed list of values
 */

#include "builtins/list_iterator.hpp"
#include "builtins/builtin_helpers.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/well_known_symbols.hpp"

namespace Zepra::Builtins {

using Runtime::FunctionCallInfo;
using Runtime::JSError;
using Runtime::PropertyAttribute;
using Runtime::PropertyDescriptor;
using Runtime::VM;

Value iterationResult(VM& vm, const Value& value, bool done) {
    static const std::string kValue = "value";
    static const std::string kDone = "done";
    auto* result = new Object();
    result->setPrototype(vm.intrinsic(VM::Intrinsic::Object));
    result->set(kValue, value);
    result->set(kDone, Value::boolean(done));
    return Value::object(result);
}

Runtime::Function* standardFunction(const std::string& name, Runtime::BuiltinFn fn, size_t arity) {
    auto* function = new Runtime::Function(name, std::move(fn), arity);
    function->setMethod();
    PropertyDescriptor own;
    own.attributes = PropertyAttribute::Configurable;
    own.value = Value::number(static_cast<double>(arity));
    function->defineProperty("length", own);
    own.value = makeString(name);
    function->defineProperty("name", own);
    return function;
}

Runtime::Function* defineStandardMethod(Object* target, const std::string& name, Runtime::BuiltinFn fn, size_t arity,
                                        const std::string& key) {
    auto* function = standardFunction(name, std::move(fn), arity);
    defineHidden(target, key.empty() ? name : key, Value::object(function));
    return function;
}

IteratorPrototype* IteratorPrototype::of(VM& vm) {
    return static_cast<IteratorPrototype*>(vm.intrinsic(VM::Intrinsic::Iterator));
}

Object* IteratorPrototype::listPrototype(ListIteratorKind kind) {
    static constexpr const char* kTags[] = {"Array Iterator",  "Map Iterator",           "Set Iterator",
                                            "String Iterator", "RegExp String Iterator", "Segmenter String Iterator"};
    static_assert(std::size(kTags) == static_cast<size_t>(ListIteratorKind::Count));
    Object*& slot = lists_[static_cast<size_t>(kind)];
    if (slot) return slot;

    auto* prototype = new Object();
    prototype->setPrototype(this);
    defineStandardMethod(prototype, "next", [kind](const FunctionCallInfo& info) -> Value {
        const Value self = info.thisValue();
        auto* iterator = self.isObject() ? dynamic_cast<ListIterator*>(self.asObject()) : nullptr;
        if (!iterator || iterator->kind() != kind) {
            throw JSError("TypeError", "next method called on an incompatible receiver");
        }
        Value value;
        const bool more = iterator->next(value);
        return iterationResult(*VM::current(), value, !more);
    }, 0);
    PropertyDescriptor tag;
    tag.value = makeString(kTags[static_cast<size_t>(kind)]);
    tag.attributes = PropertyAttribute::Configurable;
    prototype->defineProperty(Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::ToStringTag), tag);

    slot = prototype;
    gcWrite(prototype);
    return prototype;
}

void IteratorPrototype::setHelperPrototypes(Object* helper, Object* wrap) {
    helper_ = helper;
    wrap_ = wrap;
    gcWrite(helper);
    gcWrite(wrap);
}

void IteratorPrototype::trace(Runtime::Tracer& tracer) const {
    Object::trace(tracer);
    for (Object* prototype : lists_) tracer.cell(prototype);
    tracer.cell(helper_);
    tracer.cell(wrap_);
}

Object* IteratorBuiltin::createIteratorPrototype() {
    auto* prototype = new IteratorPrototype();
    // An iterator is its own iterable
    defineStandardMethod(prototype, "[Symbol.iterator]", [](const FunctionCallInfo& info) -> Value {
        return info.thisValue();
    }, 0, Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::Iterator));
    return prototype;
}

Value IteratorBuiltin::makeListIterator(std::vector<Value> items, ListIteratorKind kind) {
    auto* iterator = new ListIterator(std::move(items), kind);
    if (VM* vm = VM::current()) iterator->setPrototype(IteratorPrototype::of(*vm)->listPrototype(kind));
    return Value::object(iterator);
}

Value IteratorBuiltin::makeLiveIterator(const Value& collection, std::shared_ptr<CollectionCursor> cursor,
                                        ListIterator::LiveStep step, ListIteratorKind kind) {
    auto* iterator = new ListIterator(collection, std::move(cursor), std::move(step), kind);
    if (VM* vm = VM::current()) iterator->setPrototype(IteratorPrototype::of(*vm)->listPrototype(kind));
    return Value::object(iterator);
}

} // namespace Zepra::Builtins
