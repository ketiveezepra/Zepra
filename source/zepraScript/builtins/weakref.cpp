// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file weakref.cpp
 * @brief WeakRef and FinalizationRegistry (ECMA-262 26.1, 26.2)
 *
 * Both hold their targets weakly: the collector's weak step (sweepWeak)
 * clears what died. A registry then queues its callbacks as jobs.
 */

#include "builtins/weakref.hpp"
#include "builtins/builtin_helpers.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/symbol.hpp"
#include "runtime/objects/well_known_symbols.hpp"
#include <algorithm>
#include <vector>

namespace Zepra::Builtins {

using Runtime::Value;
using Runtime::Object;
using Runtime::ObjectType;
using Runtime::Function;
using Runtime::FunctionCallInfo;
using Runtime::JSError;
using Runtime::VM;

namespace {

// CanBeHeldWeakly (ECMA-262 9.13): an object, or a symbol that is not in the
// global symbol registry (Symbol.for), which could be made again at any time
bool canBeHeldWeakly(const Value& v) {
    if (v.isSymbol()) return !Runtime::SymbolRegistry::instance().symbolKeyFor(v);
    return v.isObject() && !v.isBigInt();
}

class WeakRefObject final : public Object {
public:
    explicit WeakRefObject(const Value& target) : Object(ObjectType::WeakRef), target_(target) {
        gcWrite(target);  // weak, but a minor's weak step must visit this
    }

    const Value& target() const { return target_; }

    bool gcHoldsWeak() const override { return true; }
    void sweepWeak(const Runtime::WeakSweep& weak) override {
        if (!weak.isLive(target_)) target_ = Value::undefined();
    }

private:
    Value target_;  // not traced
};

class FinalizationRegistryObject final : public Object {
public:
    FinalizationRegistryObject(Function* callback, VM* vm)
        : Object(ObjectType::FinalizationRegistry), callback_(callback), vm_(vm) {
        gcWrite(callback);
    }

    void registerTarget(const Value& target, const Value& heldValue, const Value& token) {
        registrations_.push_back({target, heldValue, token});
        gcWrite(heldValue);
        // Weak, but a young target or token must bring this registry to the
        // next minor collection's weak step
        gcWrite(target);
        gcWrite(token);
    }

    bool unregister(const Value& token) {
        auto gone = std::remove_if(registrations_.begin(), registrations_.end(),
                                   [&](const Registration& r) { return r.token.strictEquals(token); });
        const bool removed = gone != registrations_.end();
        registrations_.erase(gone, registrations_.end());
        return removed;
    }

    void trace(Runtime::Tracer& tracer) const override {
        Object::trace(tracer);
        tracer.cell(callback_);
        for (const auto& r : registrations_) tracer.value(r.heldValue);
    }

    bool gcHoldsWeak() const override { return true; }
    void sweepWeak(const Runtime::WeakSweep& weak) override {
        for (auto& r : registrations_) {
            if (!r.dead && !weak.isLive(r.target)) {
                r.target = Value::undefined();
                r.dead = true;
                queueCleanup();
            }
            // A dead token can no longer be passed in
            if (!weak.isLive(r.token)) r.token = Value::undefined();
        }
    }

private:
    struct Registration {
        Value target;
        Value heldValue;
        Value token;
        bool dead = false;  // the target was collected: its callback is due
    };

    void queueCleanup() {
        if (cleanupQueued_) return;
        cleanupQueued_ = true;
        vm_->enqueueJob([this] { cleanupOne(); }, {this});
    }

    /// CleanupFinalizationRegistry (9.12), one held value a job, so a
    /// callback that throws does not stop the others
    void cleanupOne() {
        cleanupQueued_ = false;
        const auto isDead = [](const Registration& r) { return r.dead; };
        auto due = std::find_if(registrations_.begin(), registrations_.end(), isDead);
        if (due == registrations_.end()) return;
        const Value held = due->heldValue;
        registrations_.erase(due);
        if (std::any_of(registrations_.begin(), registrations_.end(), isDead)) queueCleanup();
        vm_->call(callback_, Value::undefined(), {held});
    }

    Function* callback_;
    VM* vm_;  // its realm's: gone only when this registry is garbage
    bool cleanupQueued_ = false;
    std::vector<Registration> registrations_;
};

VM* runningVM(const char* what) {
    VM* vm = VM::current();
    if (!vm) throw JSError("TypeError", std::string(what) + " used outside a running script");
    return vm;
}

template<typename T>
T* receiver(const FunctionCallInfo& info, const char* method) {
    const Value self = info.thisValue();
    auto* object = self.isObject() ? dynamic_cast<T*>(self.asObject()) : nullptr;
    if (!object) throw JSError("TypeError", std::string(method) + " called on an incompatible receiver");
    return object;
}

void requireNew(const FunctionCallInfo& info, const Object* prototype, const char* name) {
    const Value self = info.thisValue();
    if (!self.isObject() || !inheritsFrom(self.asObject(), prototype)) {
        throw JSError("TypeError", std::string("Constructor ") + name + " requires 'new'");
    }
}

Object* makePrototype(Object* objectPrototype, const char* tag) {
    auto* prototype = new Object();
    prototype->setPrototype(objectPrototype);
    defineConstant(prototype, Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::ToStringTag), makeString(tag));
    return prototype;
}

Function* link(Function* constructor, Object* prototype) {
    Runtime::retaining(constructor, prototype);
    defineHidden(constructor, "prototype", Value::object(prototype));
    defineHidden(prototype, "constructor", Value::object(constructor));
    return constructor;
}

} // namespace

Function* createWeakRefConstructor(Object* objectPrototype) {
    Object* prototype = makePrototype(objectPrototype, "WeakRef");
    defineHidden(prototype, "deref", Value::object(new Function("deref", [](const FunctionCallInfo& info) -> Value {
        const Value target = receiver<WeakRefObject>(info, "WeakRef.prototype.deref")->target();
        // The script may go on using it, and ask again, until its job ends
        if (VM* vm = VM::current()) vm->keepDuringJob(target);
        return target;
    }, 0)));

    return link(new Function("WeakRef", [prototype](const FunctionCallInfo& info) -> Value {
        requireNew(info, prototype, "WeakRef");
        const Value target = info.argument(0);
        if (!canBeHeldWeakly(target)) throw JSError("TypeError", "WeakRef: invalid target");
        runningVM("WeakRef")->keepDuringJob(target);
        auto* ref = new WeakRefObject(target);
        ref->setPrototype(info.thisValue().asObject()->prototype());
        return Value::object(ref);
    }, 1), prototype);
}

Function* createFinalizationRegistryConstructor(Object* objectPrototype) {
    Object* prototype = makePrototype(objectPrototype, "FinalizationRegistry");
    defineHidden(prototype, "register", Value::object(new Function("register", [](const FunctionCallInfo& info) -> Value {
        auto* registry = receiver<FinalizationRegistryObject>(info, "FinalizationRegistry.prototype.register");
        const Value target = info.argument(0), held = info.argument(1), token = info.argument(2);
        if (!canBeHeldWeakly(target)) throw JSError("TypeError", "FinalizationRegistry.register: invalid target");
        if (target.strictEquals(held)) {
            throw JSError("TypeError", "FinalizationRegistry.register: target and held value must not be the same");
        }
        if (!canBeHeldWeakly(token) && !token.isUndefined()) {
            throw JSError("TypeError", "FinalizationRegistry.register: invalid unregister token");
        }
        registry->registerTarget(target, held, token);
        return Value::undefined();
    }, 2)));
    defineHidden(prototype, "unregister", Value::object(new Function("unregister", [](const FunctionCallInfo& info) -> Value {
        auto* registry = receiver<FinalizationRegistryObject>(info, "FinalizationRegistry.prototype.unregister");
        const Value token = info.argument(0);
        if (!canBeHeldWeakly(token)) {
            throw JSError("TypeError", "FinalizationRegistry.unregister: invalid unregister token");
        }
        return Value::boolean(registry->unregister(token));
    }, 1)));

    return link(new Function("FinalizationRegistry", [prototype](const FunctionCallInfo& info) -> Value {
        requireNew(info, prototype, "FinalizationRegistry");
        const Value callback = info.argument(0);
        auto* function = callback.isObject() ? dynamic_cast<Function*>(callback.asObject()) : nullptr;
        if (!function) throw JSError("TypeError", "FinalizationRegistry: cleanup must be callable");
        auto* registry = new FinalizationRegistryObject(function, runningVM("FinalizationRegistry"));
        registry->setPrototype(info.thisValue().asObject()->prototype());
        return Value::object(registry);
    }, 1), prototype);
}

} // namespace Zepra::Builtins
