// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file disposable_stack.cpp
 * @brief DisposableStack, AsyncDisposableStack
 */

#include "builtins/disposable_stack.hpp"

#include "builtins/builtin_helpers.hpp"
#include "builtins/list_iterator.hpp"
#include "runtime/async/promise.hpp"
#include "runtime/execution/js_error.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/object_operations.hpp"
#include "runtime/objects/well_known_symbols.hpp"

#include <stdexcept>
#include <utility>
#include <vector>

namespace Zepra::Builtins {

namespace Ops = Runtime::Ops;
using Runtime::Function;
using Runtime::FunctionCallInfo;
using Runtime::JSError;
using Runtime::Object;
using Runtime::Promise;
using Runtime::Value;
using Runtime::VM;

namespace {

VM& runningVM() {
    if (VM* vm = VM::current()) return *vm;
    throw std::runtime_error("No running VM");
}

struct Resource {
    enum class Kind {
        Use,       // value[Symbol.dispose]() or value[Symbol.asyncDispose]()
        UseSync,   // value[Symbol.dispose]() in an async stack: its result is not awaited
        Adopt,     // method(value)
        Defer,     // method()
    };
    Value value;
    Value method;   // undefined: null or undefined was used in an async stack
    Kind kind;

    Value dispose(VM& vm) const {
        if (kind == Kind::Adopt) return Runtime::callValue(&vm, method, Value::undefined(), {value});
        return Runtime::callValue(&vm, method, kind == Kind::Defer ? Value::undefined() : value, {});
    }
};

class DisposableStackObject final : public Object {
public:
    explicit DisposableStackObject(bool async) : async_(async) {}

    bool isAsync() const { return async_; }
    bool disposed() const { return disposed_; }

    void add(const Resource& resource) {
        resources_.push_back(resource);
        gcWrite(resource.value);
        gcWrite(resource.method);
    }
    /// The resources; the stack is disposed from now on
    std::vector<Resource> take() {
        disposed_ = true;
        return std::exchange(resources_, {});
    }

    void trace(Runtime::Tracer& tracer) const override {
        Object::trace(tracer);
        for (const Resource& resource : resources_) {
            tracer.value(resource.value);
            tracer.value(resource.method);
        }
    }

private:
    const bool async_;
    bool disposed_ = false;
    std::vector<Resource> resources_;
};

const char* className(bool async) { return async ? "AsyncDisposableStack" : "DisposableStack"; }

DisposableStackObject* thisStack(const FunctionCallInfo& info, bool async, const char* method) {
    const Value self = info.thisValue();
    auto* stack = Ops::isObject(self) ? dynamic_cast<DisposableStackObject*>(self.asObject()) : nullptr;
    if (stack && stack->isAsync() == async) return stack;
    throw JSError("TypeError", std::string("Method ") + className(async) + ".prototype." + method +
                               " called on incompatible receiver");
}

DisposableStackObject* pendingStack(const FunctionCallInfo& info, bool async, const char* method) {
    DisposableStackObject* stack = thisStack(info, async, method);
    if (stack->disposed()) throw JSError("ReferenceError", std::string(className(async)) + " is already disposed");
    return stack;
}

// GetMethod (7.3.11)
Value methodOf(VM& vm, const Value& object, const std::string& key) {
    const Value method = vm.getMember(object, key);
    if (method.isUndefined() || method.isNull()) return Value::undefined();
    if (!Ops::isCallable(method)) throw JSError("TypeError", "The dispose method is not a function");
    return method;
}

// The errors thrown while resources are released: a later one wraps the one before
struct ErrorChain {
    bool any = false;
    Value error;

    void add(VM& vm, Function* suppressedError, const Value& thrown) {
        error = any ? vm.construct(suppressedError, {thrown, error}) : thrown;
        any = true;
    }
};

void disposeNow(VM& vm, std::vector<Resource> resources, Function* suppressedError) {
    ErrorChain errors;
    while (!resources.empty()) {
        const Resource resource = resources.back();
        resources.pop_back();
        Value thrown;
        if (!Runtime::catchAsValue(&vm, [&] { resource.dispose(vm); }, thrown)) errors.add(vm, suppressedError, thrown);
    }
    if (errors.any) throw Runtime::ThrownException(errors.error);
}

// DisposeResources for an async stack: one resource, a wait for its result,
// then the next. The promise it waits for keeps this cell alive.
class AsyncDisposal final : public Runtime::GCCell {
public:
    AsyncDisposal(std::vector<Resource> resources, Promise* result, Function* suppressedError)
        : resources_(std::move(resources)), result_(result), suppressedError_(suppressedError) {}

    void run(VM& vm) {
        while (!resources_.empty()) {
            const Resource resource = resources_.back();
            resources_.pop_back();
            if (resource.method.isUndefined()) {
                needsAwait_ = true;
                continue;
            }
            Value returned;
            Value thrown;
            const bool completed = Runtime::catchAsValue(&vm, [&] { returned = resource.dispose(vm); }, thrown);
            if (resource.kind == Resource::Kind::UseSync) {
                // What the method returns is dropped, what it throws rejects a promise
                returned = completed ? Value::undefined() : Value::object(Promise::rejected(thrown));
            } else if (!completed) {
                addError(vm, thrown);
                continue;
            }
            hasAwaited_ = true;
            if (wait(vm, returned)) return;
        }
        if (needsAwait_ && !hasAwaited_) {
            hasAwaited_ = true;
            if (wait(vm, Value::undefined())) return;
        }
        if (errors_.any) result_->reject(errors_.error);
        else result_->resolve(Value::undefined());
    }

    void trace(Runtime::Tracer& tracer) const override {
        for (const Resource& resource : resources_) {
            tracer.value(resource.value);
            tracer.value(resource.method);
        }
        tracer.cell(result_);
        tracer.cell(suppressedError_);
        tracer.value(errors_.error);
    }

private:
    void addError(VM& vm, const Value& thrown) {
        errors_.add(vm, suppressedError_, thrown);
        gcWrite(errors_.error);
    }

    // False when there is nothing to wait for (reading value.constructor threw)
    bool wait(VM& vm, const Value& value) {
        Promise* promise = nullptr;
        Value thrown;
        if (!Runtime::catchAsValue(&vm, [&] { promise = Promise::promiseResolve(value); }, thrown)) {
            addError(vm, thrown);
            return false;
        }
        promise->addNativeReactions([this](const Value&) { run(runningVM()); },
                                    [this](const Value& reason) {
                                        VM& vm = runningVM();
                                        addError(vm, reason);
                                        run(vm);
                                    },
                                    {this});
        return true;
    }

    std::vector<Resource> resources_;
    Promise* result_;
    Function* suppressedError_;
    ErrorChain errors_;
    bool needsAwait_ = false;
    bool hasAwaited_ = false;
};

Value use(const FunctionCallInfo& info, bool async) {
    DisposableStackObject* stack = pendingStack(info, async, "use");
    const Value value = info.argument(0);
    if (value.isUndefined() || value.isNull()) {
        // An async stack still waits once for it
        if (async) stack->add({Value::undefined(), Value::undefined(), Resource::Kind::Use});
        return value;
    }
    if (!Ops::isObject(value)) throw JSError("TypeError", "A disposable resource must be an object, null or undefined");
    VM& vm = runningVM();
    const std::string disposeKey = Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::Dispose);
    Resource resource{value, Value::undefined(), Resource::Kind::Use};
    if (async) {
        resource.method = methodOf(vm, value, Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::AsyncDispose));
        if (resource.method.isUndefined()) resource.kind = Resource::Kind::UseSync;
    }
    if (resource.method.isUndefined()) resource.method = methodOf(vm, value, disposeKey);
    if (resource.method.isUndefined()) {
        throw JSError("TypeError", async ? "The resource has no Symbol.asyncDispose or Symbol.dispose method"
                                         : "The resource has no Symbol.dispose method");
    }
    stack->add(resource);
    return value;
}

const Value& callbackOf(const Value& value) {
    if (!Ops::isCallable(value)) throw JSError("TypeError", "The onDispose callback is not a function");
    return value;
}

} // namespace

Function* createDisposableStackConstructor(bool async, Function* suppressedError) {
    auto* prototype = new Object();
    auto* constructor = Runtime::retaining(new Function(className(async), [prototype, async](const FunctionCallInfo& info) -> Value {
        // `new` arrives with a fresh object inheriting from the prototype; a plain call does not
        const Value self = info.thisValue();
        if (!Ops::isObject(self) || !inheritsFrom(self.asObject(), prototype) ||
            dynamic_cast<DisposableStackObject*>(self.asObject())) {
            throw JSError("TypeError", std::string("Constructor ") + className(async) + " requires 'new'");
        }
        auto* stack = Runtime::collectable(new DisposableStackObject(async));
        stack->setPrototype(self.asObject()->prototype());
        return Value::object(stack);
    }, 0), prototype);
    defineConstant(constructor, "prototype", Value::object(prototype));
    defineHidden(prototype, "constructor", Value::object(constructor));

    defineStandardMethod(prototype, "use", [async](const FunctionCallInfo& info) { return use(info, async); }, 1);
    defineStandardMethod(prototype, "adopt", [async](const FunctionCallInfo& info) -> Value {
        DisposableStackObject* stack = pendingStack(info, async, "adopt");
        const Value value = info.argument(0);
        const Value onDispose = info.argument(1);
        stack->add({value, callbackOf(onDispose), Resource::Kind::Adopt});
        return value;
    }, 2);
    defineStandardMethod(prototype, "defer", [async](const FunctionCallInfo& info) -> Value {
        DisposableStackObject* stack = pendingStack(info, async, "defer");
        const Value onDispose = info.argument(0);
        stack->add({Value::undefined(), callbackOf(onDispose), Resource::Kind::Defer});
        return Value::undefined();
    }, 1);
    // move(): a new stack with the resources; this one is disposed, its resources are not
    Runtime::retaining(defineStandardMethod(prototype, "move", [prototype, async](const FunctionCallInfo& info) -> Value {
        DisposableStackObject* stack = pendingStack(info, async, "move");
        auto* moved = Runtime::collectable(new DisposableStackObject(async));
        moved->setPrototype(prototype);
        for (const Resource& resource : stack->take()) moved->add(resource);
        return Value::object(moved);
    }, 0), prototype);

    Function* dispose;
    if (async) {
        dispose = defineStandardMethod(prototype, "disposeAsync", [suppressedError](const FunctionCallInfo& info) -> Value {
            VM& vm = runningVM();
            auto* result = Runtime::collectable(new Promise());
            DisposableStackObject* stack = nullptr;
            Value thrown;
            if (!Runtime::catchAsValue(&vm, [&] { stack = thisStack(info, true, "disposeAsync"); }, thrown)) {
                result->reject(thrown);
            } else if (stack->disposed()) {
                result->resolve(Value::undefined());
            } else {
                Runtime::collectable(new AsyncDisposal(stack->take(), result, suppressedError))->run(vm);
            }
            return Value::object(result);
        }, 0);
    } else {
        dispose = defineStandardMethod(prototype, "dispose", [suppressedError](const FunctionCallInfo& info) -> Value {
            DisposableStackObject* stack = thisStack(info, false, "dispose");
            if (!stack->disposed()) disposeNow(runningVM(), stack->take(), suppressedError);
            return Value::undefined();
        }, 0);
    }
    Runtime::retaining(dispose, suppressedError);
    defineHidden(prototype, Runtime::symbolPropertyKey(async ? Runtime::WellKnownSymbols::AsyncDispose
                                                             : Runtime::WellKnownSymbols::Dispose), Value::object(dispose));

    Runtime::PropertyDescriptor disposed;
    disposed.accessor = true;
    disposed.getter = Value::object(standardFunction("get disposed", [async](const FunctionCallInfo& info) -> Value {
        return Value::boolean(thisStack(info, async, "disposed")->disposed());
    }, 0));
    disposed.attributes = Runtime::PropertyAttribute::Configurable;
    prototype->defineProperty("disposed", disposed);
    defineHiddenReadOnly(prototype, Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::ToStringTag),
                         makeString(className(async)));
    return constructor;
}

void defineAsyncIteratorDispose(Object* prototype) {
    defineStandardMethod(prototype, "[Symbol.asyncDispose]", [](const FunctionCallInfo& info) -> Value {
        VM& vm = runningVM();
        auto* result = Runtime::collectable(new Promise());
        Value thrown;
        const bool completed = Runtime::catchAsValue(&vm, [&] {
            const Value method = methodOf(vm, info.thisValue(), "return");
            if (method.isUndefined()) {
                result->resolve(Value::undefined());
                return;
            }
            Promise* closed = Promise::promiseResolve(Runtime::callValue(&vm, method, info.thisValue(), {}));
            closed->addNativeReactions([result](const Value&) { result->resolve(Value::undefined()); },
                                       [result](const Value& reason) { result->reject(reason); }, {result});
        }, thrown);
        if (!completed) result->reject(thrown);
        return Value::object(result);
    }, 0, Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::AsyncDispose));
}

} // namespace Zepra::Builtins
