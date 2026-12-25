// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file generator.cpp
 * @brief ES6 Generator Object implementation
 *
 * Implements GeneratorObject and Generator.prototype methods (next, return, throw)
 * following the ES2024 §27.5 Generator Objects specification.
 *
 * Key pattern: GeneratorResumeKind (Next/Throw/Return) dispatches behavior.
 */

#include "builtins/generator.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/execution/js_error.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/well_known_symbols.hpp"
#include "runtime/async/promise.hpp"
#include <stdexcept>

namespace Zepra::Builtins {

GeneratorObject::GeneratorObject(Runtime::Function* function, Runtime::Value thisBinding, const std::vector<Runtime::Value>& args)
    : Object(Runtime::ObjectType::Ordinary), initialArgs(args) {
    frame.function = function;
    frame.thisValue = thisBinding;
    frame.owner = this;
    frame.suspendedIP = 0;
    frame.stackBase = 0;
    frame.isCompleted = false;
    frame.isStarted = false;
}

AsyncGeneratorObject::AsyncGeneratorObject(Runtime::Function* function, Runtime::Value thisBinding,
                                           const std::vector<Runtime::Value>& args)
    : Object(Runtime::ObjectType::Ordinary), initialArgs(args) {
    frame.function = function;
    frame.thisValue = thisBinding;
    frame.owner = this;
    frame.isAsync = true;
}

void AsyncGeneratorObject::add(const Request& request) {
    requests.push_back(request);
    gcWrite(request.value);
    gcWrite(request.promise);
}

void AsyncGeneratorObject::trace(Runtime::Tracer& tracer) const {
    Runtime::Object::trace(tracer);
    frame.trace(tracer);
    tracer.values(initialArgs);
    for (const Request& request : requests) {
        tracer.value(request.value);
        tracer.cell(request.promise);
    }
}

// ES2024 §27.5.3.2 Generator.prototype.next(value)
Runtime::Value GeneratorBuiltin::next(const Runtime::FunctionCallInfo& info) {
    Runtime::Value thisVal = info.thisValue();
    if (!thisVal.isObject()) {
        throw std::runtime_error("Generator.prototype.next called on incompatible receiver");
    }

    GeneratorObject* genObj = dynamic_cast<GeneratorObject*>(thisVal.asObject());
    if (!genObj) {
        throw std::runtime_error("Generator.prototype.next called on incompatible receiver");
    }

    if (genObj->frame.isCompleted) {
        Runtime::Object* iterResult = Runtime::collectable(new Runtime::Object());
        iterResult->set("value", Runtime::Value::undefined());
        iterResult->set("done", Runtime::Value::boolean(true));
        return Runtime::Value::object(iterResult);
    }

    // The generator body runs on the VM executing the caller, with its globals
    Runtime::VM* vm = Runtime::VM::current();
    if (!vm) {
        throw std::runtime_error("Generator.prototype.next called outside a running script");
    }
    Runtime::Value yieldVal = info.argumentCount() > 0 ? info.argument(0) : Runtime::Value::undefined();

    Runtime::Value result = vm->resumeGenerator(&(genObj->frame), yieldVal, genObj->initialArgs);

    Runtime::Object* iterResult = Runtime::collectable(new Runtime::Object());
    iterResult->set("value", result);
    iterResult->set("done", Runtime::Value::boolean(genObj->frame.isCompleted));
    return Runtime::Value::object(iterResult);
}

// ES2024 §27.5.3.4 Generator.prototype.return(value)
Runtime::Value GeneratorBuiltin::return_(const Runtime::FunctionCallInfo& info) {
    Runtime::Value thisVal = info.thisValue();
    if (!thisVal.isObject()) {
        throw std::runtime_error("Generator.prototype.return called on incompatible receiver");
    }

    GeneratorObject* genObj = dynamic_cast<GeneratorObject*>(thisVal.asObject());
    if (!genObj) {
        throw std::runtime_error("Generator.prototype.return called on incompatible receiver");
    }

    Runtime::Value retVal = info.argumentCount() > 0 ? info.argument(0) : Runtime::Value::undefined();

    Runtime::VM* vm = Runtime::VM::current();
    if (!vm) throw std::runtime_error("Generator.prototype.return called outside a running script");
    // The finally blocks around the paused yield run; one may yield or return
    // another value
    Runtime::Value result = vm->resumeGenerator(&genObj->frame, retVal, genObj->initialArgs,
                                                Runtime::VM::Resume::Return);

    Runtime::Object* iterResult = Runtime::collectable(new Runtime::Object());
    iterResult->set("value", result);
    iterResult->set("done", Runtime::Value::boolean(genObj->frame.isCompleted));
    return Runtime::Value::object(iterResult);
}

// ES2024 §27.5.3.3 Generator.prototype.throw(exception)
//
// Resumes the body with the exception thrown at its paused yield, so a
// try/catch around that yield catches it and the generator goes on. Uncaught,
// or before the first next(), it completes the generator and reaches the
// caller as the same value.
Runtime::Value GeneratorBuiltin::throw_(const Runtime::FunctionCallInfo& info) {
    Runtime::Value thisVal = info.thisValue();
    GeneratorObject* genObj = thisVal.isObject() ? dynamic_cast<GeneratorObject*>(thisVal.asObject()) : nullptr;
    if (!genObj) {
        throw std::runtime_error("Generator.prototype.throw called on incompatible receiver");
    }
    Runtime::VM* vm = Runtime::VM::current();
    if (!vm) {
        throw std::runtime_error("Generator.prototype.throw called outside a running script");
    }
    const Runtime::Value exception = info.argumentCount() > 0 ? info.argument(0) : Runtime::Value::undefined();
    Runtime::Value result = vm->resumeGenerator(&genObj->frame, exception, genObj->initialArgs, Runtime::VM::Resume::Throw);

    Runtime::Object* iterResult = Runtime::collectable(new Runtime::Object());
    iterResult->set("value", result);
    iterResult->set("done", Runtime::Value::boolean(genObj->frame.isCompleted));
    return Runtime::Value::object(iterResult);
}

Runtime::Object* GeneratorBuiltin::createGeneratorPrototype() {
    Runtime::Object* proto = new Runtime::Object();

    proto->set("next", Runtime::Value::object(
        new Runtime::Function("next", next, 1)));
    proto->set("return", Runtime::Value::object(
        new Runtime::Function("return", return_, 1)));
    proto->set("throw", Runtime::Value::object(
        new Runtime::Function("throw", throw_, 1)));

    // ES2024 §27.5.3.5 Generator.prototype[@@iterator]()
    proto->set(Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::Iterator), Runtime::Value::object(
        new Runtime::Function("[Symbol.iterator]",
            [](const Runtime::FunctionCallInfo& info) -> Runtime::Value {
                return info.thisValue();
            }, 0)));

    // ES2024 §27.5.3.6 Generator.prototype[@@toStringTag]
    proto->set(Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::ToStringTag),
               Runtime::Value::string(new Runtime::String("Generator")));

    return proto;
}

Runtime::Object* GeneratorBuiltin::createAsyncIteratorPrototype() {
    auto* proto = new Runtime::Object();
    proto->set(Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::AsyncIterator), Runtime::Value::object(
        new Runtime::Function("[Symbol.asyncIterator]",
            [](const Runtime::FunctionCallInfo& info) -> Runtime::Value { return info.thisValue(); }, 0)));
    return proto;
}

template <Runtime::VM::Resume Kind>
static Runtime::Value asyncGeneratorMethod(const Runtime::FunctionCallInfo& info) {
    Runtime::VM* vm = Runtime::VM::current();
    if (!vm) throw std::runtime_error("Async generator resumed outside a running script");
    return vm->asyncGeneratorRequest(info.thisValue(), Kind,
                                     info.argumentCount() > 0 ? info.argument(0) : Runtime::Value::undefined());
}

Runtime::Object* GeneratorBuiltin::createAsyncGeneratorPrototype() {
    using Resume = Runtime::VM::Resume;
    auto* proto = new Runtime::Object();
    proto->set("next", Runtime::Value::object(new Runtime::Function("next", asyncGeneratorMethod<Resume::Next>, 1)));
    proto->set("return", Runtime::Value::object(new Runtime::Function("return", asyncGeneratorMethod<Resume::Return>, 1)));
    proto->set("throw", Runtime::Value::object(new Runtime::Function("throw", asyncGeneratorMethod<Resume::Throw>, 1)));
    proto->set(Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::ToStringTag),
               Runtime::Value::string(new Runtime::String("AsyncGenerator")));
    return proto;
}

} // namespace Zepra::Builtins
