#pragma once

/**
 * @file proxy.hpp
 * @brief JavaScript Proxy and Reflect implementation
 */

#include "config.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/objects/object_operations.hpp"
#include <functional>

namespace Zepra::Runtime {

class Context;  // Forward declaration

/**
 * @brief Proxy handler traps
 */
struct ProxyHandler {
    // Object operations
    std::function<Value(Object*, const std::string&, Object*)> get;
    std::function<bool(Object*, const std::string&, Value, Object*)> set;
    std::function<bool(Object*, const std::string&)> has;
    std::function<bool(Object*, const std::string&)> deleteProperty;
    std::function<std::vector<std::string>(Object*)> ownKeys;
    
    // Function operations  
    std::function<Value(Object*, Value, std::vector<Value>&)> apply;
    std::function<Value(Object*, std::vector<Value>&)> construct;
    
    // Property descriptor operations
    std::function<Value(Object*, const std::string&)> getOwnPropertyDescriptor;
    std::function<bool(Object*, const std::string&, Value)> defineProperty;
    
    // Prototype operations
    std::function<Object*(Object*)> getPrototypeOf;
    std::function<bool(Object*, Object*)> setPrototypeOf;
    
    // Extensibility
    std::function<bool(Object*)> isExtensible;
    std::function<bool(Object*)> preventExtensions;
};

/**
 * @brief JavaScript Proxy object (a non-callable target)
 *
 * Every operation looks its trap up on the handler when it runs (handlers
 * may change) and calls it through the running VM with the handler as
 * `this`; without a trap the operation goes to the target. A function
 * target gets a callable wrapper instead (see createCallable).
 */
class Proxy : public Object {
public:
    Proxy(Object* target, Object* handler);

    /// What operations go to; for a redirecting proxy that depends on who asks
    Object* target() const { return redirects_ ? destination() : target_; }
    Object* handlerObject() const { return handler_; }

    bool isRevoked() const { return revoked_; }
    void revoke() { revoked_ = true; target_ = nullptr; handler_ = nullptr; }

    Value get(const std::string& key) const override {
        return getFor(key, Value::object(const_cast<Proxy*>(this)));
    }
    Value get(uint32_t index) const override { return get(std::to_string(index)); }
    bool set(const std::string& key, Value value) override { return setFor(key, value, Value::object(this)); }
    // [[Get]]/[[Set]] on behalf of `receiver`: the object the script named,
    // which inherits from this proxy or is the proxy itself
    Value getFor(const std::string& key, const Value& receiver) const;
    bool setFor(const std::string& key, const Value& value, const Value& receiver);
    // The script proxy behind an object for which isAnyProxy() holds; null
    // for the page's own live objects (dataset, style), which only answer
    // get/set themselves
    static Proxy* from(Object* object);
    // What a redirecting proxy stands for now, else the object itself: for
    // native code that needs the object behind (an event target, ...)
    static Object* behind(Object* object) {
        auto* proxy = object && object->objectType() == ObjectType::Proxy ? dynamic_cast<Proxy*>(object) : nullptr;
        return proxy && proxy->redirects_ ? proxy->destination() : object;
    }
    static Value getThrough(Object* object, const std::string& key, const Value& receiver);
    static bool setThrough(Object* object, const std::string& key, const Value& value, const Value& receiver);
    bool set(uint32_t index, Value value) override { return set(std::to_string(index), value); }
    bool has(const std::string& key) const override;
    bool has(uint32_t index) const override { return has(std::to_string(index)); }
    bool hasProperty(const std::string& key) const { return has(key); }
    bool deleteProperty(const std::string& key) override;
    bool deleteProperty(uint32_t index) override { return deleteProperty(std::to_string(index)); }
    // The other internal methods (ECMA-262 10.5), each with the checks that
    // keep a trap's answer consistent with the target
    std::optional<PropertyDescriptor> getOwn(const std::string& key) const;
    bool defineOwn(const std::string& key, const Ops::DescriptorFields& fields);
    std::vector<std::string> ownKeys() const;   // strings and symbol keys
    Object* getPrototype() const;
    bool setPrototypeThrough(Object* prototype);
    bool isExtensibleThrough() const;
    bool preventExtensionsThrough();
    Value applyThrough(const Value& thisValue, const std::vector<Value>& args) const;
    Value constructThrough(const std::vector<Value>& args, Object* newTarget) const;

    /// Whether the handler has the trap now
    bool hasTrap(const std::string& name) const { return trap(name) != nullptr; }
    std::vector<uint32_t> symbolKeys(bool enumerableOnly) const;
    bool exoticOwnKeys(std::vector<std::string>& out, bool enumerableOnly) const override;

    // A Proxy, or for a callable target a function honoring apply/construct
    static Object* create(Object* target, Object* handler);
    static std::pair<Object*, std::function<void()>> createRevocable(Object* target, Object* handler);

protected:
    /**
     * @brief A proxy without a handler that sends every operation to
     * destination(), with itself as the receiver
     *
     * For host objects that keep their identity while what they stand for
     * changes (the WindowProxy of a frame). As HTML has it for those, the
     * prototype cannot be set and the object is always extensible.
     */
    Proxy() : Proxy(nullptr, nullptr) { redirects_ = true; }
    /// Called for each operation, never null; may throw a JSError
    virtual Object* destination() const { return target_; }

private:
    // The handler's trap `name`, or null; TypeError once revoked
    Function* trap(const std::string& name) const;
    Value callTrap(Function* fn, std::vector<Value> args) const;
    Object* liveTarget(const char* operation) const;

    Object* target_;
    Object* handler_;
    bool revoked_ = false;
    bool redirects_ = false;

public:
    // Every cell and value this object holds (the GC traces through it)
    void trace(Tracer& tracer) const override {
        Object::trace(tracer);
        tracer.cell(target_);
        tracer.cell(handler_);
    }
};

/**
 * @brief A Proxy whose target is a function
 *
 * Calls run the apply/construct traps; property reads, writes, `in`,
 * delete and key listing go through `inner`, a Proxy of the same target
 * and handler, so get/set/has/ownKeys traps apply too (Framer Motion's
 * `motion.div` is a get trap on a function proxy).
 */
class CallableProxy : public Function {
public:
    CallableProxy(std::string name, BuiltinFn call, size_t arity, Proxy* inner);
    Proxy* inner() const { return inner_; }

    Value get(const std::string& key) const override { return inner_->get(key); }
    Value get(uint32_t index) const override { return inner_->get(std::to_string(index)); }
    bool set(const std::string& key, Value value) override { return inner_->set(key, value); }
    bool set(uint32_t index, Value value) override { return inner_->set(std::to_string(index), value); }
    bool has(const std::string& key) const override { return inner_->has(key); }
    bool has(uint32_t index) const override { return inner_->has(std::to_string(index)); }
    bool deleteProperty(const std::string& key) override { return inner_->deleteProperty(key); }
    bool deleteProperty(uint32_t index) override { return inner_->deleteProperty(std::to_string(index)); }
    bool exoticOwnKeys(std::vector<std::string>& out, bool enumerableOnly) const override {
        return inner_->exoticOwnKeys(out, enumerableOnly);
    }

private:
    Proxy* inner_;

public:
    // Every cell and value this object holds (the GC traces through it)
    void trace(Tracer& tracer) const override {
        Function::trace(tracer);
        tracer.cell(inner_);
    }
};

/**
 * @brief JavaScript Reflect object methods
 */
class Reflect {
public:
    // Object operations
    static Value get(Object* target, const std::string& key, Object* receiver = nullptr);
    static bool set(Object* target, const std::string& key, Value value, Object* receiver = nullptr);
    static bool has(Object* target, const std::string& key);
    static bool deleteProperty(Object* target, const std::string& key);
    static std::vector<std::string> ownKeys(Object* target);
    
    // Function operations
    static Value apply(Object* target, Value thisArg, const std::vector<Value>& args);
    static Value construct(Object* target, const std::vector<Value>& args);
    
    // Property operations
    static Value getOwnPropertyDescriptor(Object* target, const std::string& key);
    static bool defineProperty(Object* target, const std::string& key, Object* descriptor);
    
    // Prototype operations
    static Object* getPrototypeOf(Object* target);
    static bool setPrototypeOf(Object* target, Object* proto);
    
    // Extensibility
    static bool isExtensible(Object* target);
    static bool preventExtensions(Object* target);
};

/**
 * @brief Reflect builtin functions
 */
class ReflectBuiltin {
public:
    static Value get(Context* ctx, const std::vector<Value>& args);
    static Value set(Context* ctx, const std::vector<Value>& args);
    static Value has(Context* ctx, const std::vector<Value>& args);
    static Value deleteProperty(Context* ctx, const std::vector<Value>& args);
    static Value ownKeys(Context* ctx, const std::vector<Value>& args);
    static Value apply(Context* ctx, const std::vector<Value>& args);
    static Value construct(Context* ctx, const std::vector<Value>& args);
};

} // namespace Zepra::Runtime
