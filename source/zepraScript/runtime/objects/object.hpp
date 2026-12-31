#pragma once

/**
 * @file object.hpp
 * @brief JavaScript object model
 */

#include "config.hpp"
#include <algorithm>
#include <string>
#include <memory>
#include <unordered_map>
#include <vector>
#include <optional>
#include <cstdint>
#include <limits>
#include <functional>

#include "property_table.hpp"
#include "value.hpp"
#include "heap/heap.hpp"

namespace Zepra::Runtime {

// Forward declarations
class HiddenClass;

/**
 * @brief Property attributes (ECMAScript [[Attributes]])
 */
enum class PropertyAttribute : uint8 {
    None       = 0,
    Writable   = 1 << 0,
    Enumerable = 1 << 1,
    Configurable = 1 << 2,
    
    // Common combinations
    Default = Writable | Enumerable | Configurable,
    ReadOnly = Enumerable | Configurable,
    Internal = None
};

inline PropertyAttribute operator|(PropertyAttribute a, PropertyAttribute b) {
    return static_cast<PropertyAttribute>(static_cast<int>(a) | static_cast<int>(b));
}

inline PropertyAttribute operator&(PropertyAttribute a, PropertyAttribute b) {
    return static_cast<PropertyAttribute>(static_cast<int>(a) & static_cast<int>(b));
}

inline PropertyAttribute operator~(PropertyAttribute a) {
    return static_cast<PropertyAttribute>(~static_cast<int>(a) & static_cast<int>(PropertyAttribute::Default));
}

inline bool hasAttribute(PropertyAttribute attrs, PropertyAttribute flag) {
    return (static_cast<int>(attrs) & static_cast<int>(flag)) != 0;
}

/**
 * @brief Property descriptor
 */
struct PropertyDescriptor {
    Value value = Value::undefined();
    PropertyAttribute attributes = PropertyAttribute::Default;
    // An accessor whose getter and setter are both undefined still is one
    bool accessor = false;
    
    // Getter/setter for accessor properties
    Value getter = Value::undefined();
    Value setter = Value::undefined();
    
    bool isDataDescriptor() const {
        return !isAccessorDescriptor();
    }
    
    bool isAccessorDescriptor() const {
        return accessor || !getter.isUndefined() || !setter.isUndefined();
    }
    
    bool isWritable() const {
        return hasAttribute(attributes, PropertyAttribute::Writable);
    }
    
    bool isEnumerable() const {
        return hasAttribute(attributes, PropertyAttribute::Enumerable);
    }
    
    bool isConfigurable() const {
        return hasAttribute(attributes, PropertyAttribute::Configurable);
    }
};

/**
 * @brief Object types
 */
enum class ObjectType : uint8 {
    Ordinary,
    Array,
    Function,
    BoundFunction,
    String,
    Boolean,
    Number,
    Date,
    RegExp,
    Error,
    Map,
    Set,
    WeakMap,
    WeakSet,
    Promise,
    Proxy,
    ArrayBuffer,
    TypedArray,
    DataView,
    Arguments,
    Global,
    Module,
    
    // ES2021+ types
    WeakRef,
    FinalizationRegistry,
    
    // Internal types
    Environment,
    Scope,
    BigInt,
    Symbol,

    // WASM types
    Namespace,
    WasmModule,
    WasmInstance,
    WasmMemory,
    WasmTable,
    WasmGlobal,

    // An object of the embedder with a life of its own (a window, a node):
    // no plain object, so structured cloning refuses it
    Host,
};

/**
 * @brief Base class for all JavaScript objects
 * 
 * Uses hidden classes for property access optimization.
 */
class Object : public GCCell {
public:
    explicit Object(ObjectType type = ObjectType::Ordinary);
    virtual ~Object() = default;

    /// Prototype, properties, accessors, elements and internal slots.
    /// A subclass that holds more cells or values overrides this and calls it.
    void trace(Tracer& tracer) const override;
    
    ObjectType objectType() const { return objectType_; }
    
    // Property operations
    virtual Value get(const std::string& key) const;
    virtual Value get(uint32_t index) const;
    virtual bool set(const std::string& key, Value value);
    virtual bool set(uint32_t index, Value value);
    virtual bool has(const std::string& key) const;
    virtual bool has(uint32_t index) const;

    /** True when the property is stored on this object itself, not inherited (hasOwnProperty). */
    bool hasOwnProperty(const std::string& key) const;

    virtual bool deleteProperty(const std::string& key);
    virtual bool deleteProperty(uint32_t index);
    
    // Property descriptor operations
    bool defineProperty(const std::string& key, const PropertyDescriptor& desc);
    std::optional<PropertyDescriptor> getOwnPropertyDescriptor(const std::string& key) const;

    /// [[GetOwnProperty]] of an ordinary object, as a script sees it: also
    /// what is not a named property (dense elements, an array's length, the
    /// characters of a string, a function's length and name)
    std::optional<PropertyDescriptor> describeOwnProperty(const std::string& key) const;

    /**
     * @brief Finds a named property on this object or its prototype chain
     *
     * Returns false when absent. Otherwise sets either `value` (a data
     * property) or `accessor` (a getter/setter pair; `value` untouched).
     */
    /// A proxy on the chain answers for everything above it: the walk stops
    /// there, returns false and reports it in `proxy`. `readOnly` is set for a
    /// data property that is not writable.
    bool lookupProperty(const std::string& key, Value& value,
                        const PropertyDescriptor*& accessor,
                        Object** proxy = nullptr, bool* readOnly = nullptr) const;

    bool isAnyProxy() const { return objectType_ == ObjectType::Proxy || callableProxy_; }
    /// True once any object got a proxy as its prototype (index writes, which
    /// otherwise skip the chain, must then look for it)
    static bool proxyPrototypesInUse() { return proxyPrototypes_; }
    
    /// True once any object got an index property that is an accessor or not
    /// writable: reads and writes by index then look for it past a gap
    static bool specialIndicesInUse() { return specialIndices_; }
    /// Some index property is kept by name, not in the dense storage
    bool hasKeyedIndices() const { return hasKeyedIndices_; }
    /// Any own index property, by name, in the element storage or a character
    bool hasIndices() const { return hasKeyedIndices_ || !elements_.empty() || objectType_ == ObjectType::String; }
    /// The dense storage has an own property at `index` (not a gap)
    bool hasElement(size_t index) const;

    /// SetIntegrityLevel: seals or freezes the own properties of an ordinary
    /// object and makes it non-extensible. Dense elements keep their place.
    void lockOwnProperties(bool freeze);
    /// TestIntegrityLevel of a non-extensible ordinary object
    bool ownPropertiesLocked(bool frozen) const;
    /// An array whose length was made read-only
    bool isLengthReadOnly() const { return lengthReadOnly_; }
    void setLengthReadOnly() { lengthReadOnly_ = true; }

    /// Clears [[Enumerable]] on every own named property: built-in objects'
    /// members are non-enumerable (ECMA-262 §18)
    void makeOwnPropertiesNonEnumerable();

    // Property enumeration
    std::vector<std::string> getOwnPropertyNames() const;
    /// The own string keys as a script lists them (Reflect.ownKeys): those
    /// of getOwnPropertyNames() and, for an array, "length"
    std::vector<std::string> ownStringKeys() const;

    /// A script function's `prototype` object is made on first use. What
    /// describes, lists or locks own properties makes it first; no-op for
    /// anything else. (vm.cpp)
    void storeLazyPrototype() const;
    /// Likewise a function's own `length` and `name`: they are answered from
    /// its code until something describes, changes or deletes them. For an
    /// arguments object, its own Symbol.iterator (describeOwnProperty). (vm.cpp)
    void storeLazyNameAndLength() const;
    /// An `arguments` object, which is an array but does not say so
    void markArguments() { arguments_ = true; }
    bool isArguments() const { return arguments_; }

    bool ownsStoredNameAndLength() const { return nameAndLengthStored_; }
    /// The ids of the symbols keying own properties, in insertion order
    std::vector<uint32_t> ownSymbolKeys() const;
    /// Those of them that are enumerable: what { ...o }, rest and
    /// Object.assign copy besides keys()
    std::vector<uint32_t> enumerableSymbolKeys() const;
    std::vector<std::string> keys() const;  // Enumerable only
    /// Exotic objects (Proxy, element.dataset) list their own string keys
    /// themselves: true with `out` filled, all of them or the enumerable
    /// ones; false for ordinary objects
    virtual bool exoticOwnKeys(std::vector<std::string>& out, bool enumerableOnly) const {
        (void)out; (void)enumerableOnly;
        return false;
    }
    /// The host computes its elements (a live NodeList): get(index) below
    /// length() are own read-only properties
    virtual bool hasComputedElements() const { return false; }
    /// The host's named properties (form.email): asked when neither the
    /// object nor its prototype chain has `name`
    virtual bool namedProperty(const std::string& name, Value& out) const {
        (void)name; (void)out;
        return false;
    }
    /// The own string keys an ordinary object has (what keys() and
    /// getOwnPropertyNames() return without exoticOwnKeys)
    std::vector<std::string> ordinaryOwnKeys(bool enumerableOnly) const;
    std::vector<std::string> orderedNamedKeys() const;  // Named keys, insertion order
    
    // Prototype chain
    Object* prototype() const { return prototype_; }
    void setPrototype(Object* proto) {
        prototype_ = proto;
        nullPrototype_ = false;
        if (proto && proto->isAnyProxy()) proxyPrototypes_ = true;
        if (proto && proto->objectType_ == ObjectType::String) specialIndices_ = true;  // its characters are read-only
        gcWrite(proto);
    }
    
    /// Object.setPrototypeOf(x, null). Arrays and functions store no link to
    /// their built-in prototype, so having none is noted apart.
    void setNullPrototype() {
        prototype_ = nullptr;
        nullPrototype_ = true;
    }
    bool hasNullPrototype() const { return nullPrototype_; }
    /// Holds the vars a direct eval added to a function: no object a script
    /// can reach, so a function called from it by name has no receiver
    void markVarScope() { varScope_ = true; }
    bool isVarScope() const { return varScope_; }

    // Type checking
    bool isArray() const { return objectType_ == ObjectType::Array; }
    bool isFunction() const { 
        return objectType_ == ObjectType::Function || 
               objectType_ == ObjectType::BoundFunction; 
    }
    bool isCallable() const;

    /// Annex B [[IsHTMLDDA]] (document.all): an object that ToBoolean makes
    /// false, typeof reports as "undefined" and == treats like undefined
    bool isHTMLDDA() const { return htmlDDA_; }
    /// A Proxy whose target is a function: callable, with property traps
    bool isCallableProxy() const { return callableProxy_; }
    void markHTMLDDA() { htmlDDA_ = true; }
    bool isConstructor() const;
    
    // Extensibility
    bool isExtensible() const { return extensible_; }
    void preventExtensions() { extensible_ = false; }
    
    // Alias for getOwnPropertyNames for convenience
    std::vector<std::string> ownPropertyNames() const { return getOwnPropertyNames(); }
    
    // Array-like behavior
    virtual size_t length() const;
    virtual void setLength(size_t len);
    
    // Internal slots
    Value internalSlot(const std::string& name) const;
    void setInternalSlot(const std::string& name, Value value);
    
protected:
    void adoptKeyedIndices(size_t from);
    bool addElement(uint32_t index, Value value);
    bool defineIndexProperty(size_t index, const std::string& key, const PropertyDescriptor& desc);
    PropertyAttribute elementAttributes() const {
        return elementsFrozen_ ? PropertyAttribute::Enumerable
             : elementsSealed_ ? PropertyAttribute::Enumerable | PropertyAttribute::Writable
                               : PropertyAttribute::Default;
    }

    ObjectType objectType_;
    Object* prototype_ = nullptr;
    static inline bool proxyPrototypes_ = false;
    static inline bool specialIndices_ = false;
    PropertyTable properties_;      // named properties and internal slots
    std::vector<Value> elements_;   // indexed properties
    // Last, so the small members of a subclass fill the bytes after them
    bool extensible_ = true;
    bool htmlDDA_ = false;              // Annex B [[IsHTMLDDA]]
    bool callableProxy_ = false;        // A Proxy of a function (CallableProxy)
    bool hasKeyedIndices_ : 1 = false;  // Some index key is in properties_
    bool elementsSealed_ : 1 = false;   // No dense element is configurable
    bool elementsFrozen_ : 1 = false;   // ... or writable
    bool lengthReadOnly_ : 1 = false;   // An array's length
    bool arguments_ : 1 = false;        // See markArguments()
    bool nullPrototype_ : 1 = false;    // See setNullPrototype()
    bool varScope_ : 1 = false;         // See markVarScope()
    mutable bool nameAndLengthStored_ : 1 = false;  // See storeLazyNameAndLength()
};

/**
 * @brief One value kept alive by C++ across a task boundary
 */
class ValueRoot final : public RootSource {
public:
    explicit ValueRoot(const Value& value = Value::undefined()) : value_(value) {}
    ValueRoot& operator=(const Value& value) { value_ = value; return *this; }
    const Value& get() const { return value_; }
    void traceRoots(Tracer& tracer) const override { tracer.value(value_); }

private:
    Value value_;
};

/**
 * @brief String object wrapper
 */
class String : public Object {
public:
    String(std::string value);

    /**
     * @brief The concatenation `left + right`, without copying either side.
     *
     * Use concatenate(), which picks a rope only where it pays. The text is
     * built on its first read (value(), utf16(), non-ASCII length()), then
     * the node holds a flat string like any other. Building a string with
     * `s += piece` was quadratic in time and, since strings are not
     * collected, in memory: every intermediate copy stayed allocated.
     */
    String(const String* left, const String* right);
    ~String() override;

    // left + right, as a flat string or a rope (callers never see which)
    static String* concatenate(const String* left, const String* right);

    // The text in WTF-8 (UTF-8 plus 3-byte lone surrogates; see string_utf16.hpp)
    const std::string& value() const {
        if (rope_) flatten();
        return text_.flat;
    }
    // Length of the WTF-8 text in bytes, without flattening a rope
    size_t byteLength() const { return rope_ ? text_.halves.bytes : text_.flat.size(); }
    // Length in UTF-16 code units, as JavaScript sees it
    size_t length() const override {
        return isAscii() ? byteLength() : utf16().size();
    }
    
    // ASCII strings index bytes directly; computed once (ropes know it from
    // their halves)
    bool isAscii() const {
        if (ascii_ < 0) ascii_ = asciiText(value()) ? 1 : 0;
        return ascii_ == 1;
    }
    // UTF-16 code units, built on first use and cached (for non-ASCII text)
    const std::u16string& utf16() const;
    // Code unit at `index` (< length())
    char16_t codeUnitAt(size_t index) const {
        return isAscii() ? static_cast<unsigned char>(value()[index]) : utf16()[index];
    }
    // Code units [from, to) as WTF-8 text
    std::string substringUnits(size_t from, size_t to) const;
    
    // Character access (UTF-16 code units)
    Value charAt(size_t index) const;
    int charCodeAt(size_t index) const;
    
    // String methods
    String* concat(const String* other) const;
    String* substring(size_t start, size_t end) const;
    String* toLowerCase() const;
    String* toUpperCase() const;
    String* trim() const;
    
    int indexOf(const std::string& search, size_t start = 0) const;
    int lastIndexOf(const std::string& search) const;
    bool includes(const std::string& search, size_t start = 0) const;
    bool startsWith(const std::string& prefix, size_t start = 0) const;
    bool endsWith(const std::string& suffix) const;

    // An unflattened rope holds its two halves
    void trace(Tracer& tracer) const override {
        Object::trace(tracer);
        if (!rope_) return;
        tracer.cell(text_.halves.left);
        tracer.cell(text_.halves.right);
    }
    // The flat text and the cached UTF-16 form
    size_t gcOwnedBytes() const override;

private:
    static bool asciiText(const std::string& text);
    // The text ends with a lone lead surrogate / starts with a lone trail
    // surrogate, so a concatenation must join the halves into one character
    bool endsWithLeadSurrogate() const;
    bool startsWithTrailSurrogate() const;
    void flatten() const;

    mutable bool rope_ = false;       // not flattened yet
    int8_t ropeEdges_ = 0;            // bit 0: ends with lead, bit 1: starts with trail
    mutable int8_t ascii_ = -1;       // -1: not computed yet
    // Flat text, or while rope_ the two halves and the byte length of both
    mutable union Text {
        std::string flat;
        struct {
            const String* left;
            const String* right;
            size_t bytes;
        } halves;
        explicit Text(std::string text) : flat(std::move(text)) {}
        Text(const String* left, const String* right, size_t bytes) : halves{left, right, bytes} {}
        ~Text() {}  // ~String destroys the text
    } text_;
    mutable std::unique_ptr<std::u16string> utf16_;   // non-ASCII only
};

/**
 * @brief Array object
 */
class Array : public Object {
public:
    Array();
    Array(size_t length);
    Array(std::vector<Value> elements);
    
    // Array-specific operations
    void push(Value value);
    Value pop();
    void unshift(Value value);
    Value shift();
    
    Value at(size_t index) const;
    void splice(size_t start, size_t deleteCount, const std::vector<Value>& items);
    Array* slice(size_t start, size_t end) const;
    Array* concat(const Array* other) const;
    
    int indexOf(const Value& value, size_t start = 0) const;
    bool includes(const Value& value, size_t start = 0) const;
    
    // Additional modifying operations
    void reverse();
    void fill(Value value, size_t start = 0, size_t end = static_cast<size_t>(-1));
    void set(size_t index, Value value);
    
    // Iteration
    template<typename Fn>
    void forEach(Fn&& fn) const {
        for (size_t i = 0; i < elements_.size(); ++i) {
            fn(elements_[i], i);
        }
    }
    
    /// The realm (VM::realm()) it was made in, 0 for none: it inherits from that
    /// realm's Array.prototype wherever it goes (VM::homeOf)
    uint32_t realm() const { return realm_; }

    size_t length() const override { return std::max(elements_.size(), sparseLength_); }
    void setLength(size_t len) override;

    // For a copy made from a description (structured clone), whose numbers may
    // be a lie: neither stores the empty slots that come before.
    /// A longer length alone
    void growSparse(size_t len);
    /// An element at `index`, by name when that is not next to the stored ones
    void setSparse(uint32_t index, Value value);
    
    // Direct element access
    const std::vector<Value>& elements() const { return elements_; }

    // Holes (`Array(3)`, `a.length = 5`): read as undefined like any slot,
    // but the iteration methods (map, forEach, filter, ...) skip them. A slot
    // stops being a hole once anything but undefined is stored in it.
    bool isHole(size_t index) const {
        return holes_ && holes_->has(index) && elements_[index].isUndefined();
    }
    void markHoles(size_t from, size_t to) {
        if (to > elements_.size()) to = elements_.size();
        if (from >= to) return;
        if (!holes_) holes_ = std::make_unique<HoleMarks>();
        holes_->add(from, to);
    }
    /// The slot now holds undefined as a value
    void fillHole(size_t index) {
        if (holes_) holes_->remove(index);
    }
    /// Whether some slot is a hole. Forgets the marks once none is, so an
    /// array that was filled is as fast as any other.
    bool hasHoles() {
        if (!holes_) return false;
        if (nextHole(0, elements_.size()) < elements_.size()) return true;
        holes_.reset();
        return false;
    }
    /// The first hole in [from, to), or `to`. Forgets the marks of filled
    /// slots on its way, so they are passed over once.
    size_t nextHole(size_t from, size_t to) {
        if (!holes_) return to;
        const size_t end = std::min(to, elements_.size());
        while ((from = holes_->next(from, end)) < end) {
            if (elements_[from].isUndefined()) return from;
            holes_->remove(from);
        }
        return to;
    }
    /// The first element (not a hole) in [from, to), or `to`
    size_t nextElement(size_t from, size_t to) const {
        const size_t end = std::min(to, elements_.size());
        while (from < end && isHole(from)) ++from;
        return from < end ? from : to;
    }
    /// One past the last element (not a hole) before `to`, or 0
    size_t previousElement(size_t to) const {
        to = std::min(to, elements_.size());
        while (to > 0 && isHole(to - 1)) --to;
        return to;
    }

private:
    /// One bit per slot; the slots past the last word are not marked. Inserting
    /// and erasing slots moves the marks a word at a time.
    class HoleMarks {
    public:
        bool has(size_t i) const { return i / 64 < words_.size() && (words_[i / 64] >> (i % 64) & 1); }
        void remove(size_t i) {
            if (i / 64 < words_.size()) words_[i / 64] &= ~(uint64_t(1) << (i % 64));
        }
        void add(size_t from, size_t to);
        /// The first mark in [i, end), SIZE_MAX without one
        size_t next(size_t i, size_t end) const;
        /// Drops the marks from `size` on
        void truncate(size_t size);
        void insertSlots(size_t at, size_t count);
        void eraseSlots(size_t at, size_t count);
        bool empty() const { return words_.empty(); }

    private:
        /// The bits of word w that stand for slots at or after i
        static uint64_t maskFrom(size_t w, size_t i) {
            return i <= w * 64 ? ~uint64_t(0) : i >= w * 64 + 64 ? 0 : ~uint64_t(0) << (i % 64);
        }
        void trim() {
            while (!words_.empty() && !words_.back()) words_.pop_back();
        }
        std::vector<uint64_t> words_;
    };

    uint32_t realm_;   // first: it fits in the padding at the end of Object
    std::unique_ptr<HoleMarks> holes_;  // few arrays have any
    /// The length of an array whose last elements, or its empty end, are too
    /// far out for the element storage (a[5e6] = 1, a.length = 4e9), else 0.
    /// It goes back to 0 once the storage reaches it, before that can shrink.
    /// Its elements past the storage are kept by name, so while it is set,
    /// hasKeyedIndices() is true and elements() is not the whole array.
    size_t sparseLength_ = 0;
    friend class Object;

public:
    // A mapped arguments object (ECMA-262 10.4.4): while the call that made it
    // runs, each of its first elements and the parameter it stands for change
    // together. `frame` names that call (VMCallFrame::serial); the VM writes
    // both sides (OP_SET_PARAMETER, VM::setElement).
    void mapArguments(uint64_t frame, size_t count) {
        ArgumentsMap* map = argumentsMap();
        if (!map || !frame || !count) return;
        map->frame = frame;
        map->mapped = count >= 64 ? ~uint64_t(0) : (uint64_t(1) << count) - 1;
    }
    /// The call whose parameters element `index` follows, 0 when it follows none
    uint64_t mappedArgumentFrame(size_t index) const {
        const ArgumentsMap* map = const_cast<Array*>(this)->argumentsMap();
        if (!map || index >= 64 || !(map->mapped >> index & 1)) return 0;
        return map->frame;
    }
    /// The element goes its own way from now on (it was deleted, or
    /// redefined as an accessor or as read-only)
    void unmapArgument(size_t index) {
        ArgumentsMap* map = argumentsMap();
        if (map && index < 64) map->mapped &= ~(uint64_t(1) << index);
    }
    /// The parameter that element `index` stands for takes `value`, while the
    /// call that made this arguments object still runs. (vm.cpp)
    void writeMappedParameter(size_t index, const Value& value) const;

protected:
    struct ArgumentsMap {
        uint64_t frame = 0;
        uint64_t mapped = 0;   // bit i: element i follows parameter i (the first 64 only)
    };
    /// Null for every array but a MappedArguments, so that a plain array
    /// does not pay for the map
    virtual ArgumentsMap* argumentsMap() { return nullptr; }
};

/// The arguments object of a sloppy function with simple parameters
class MappedArguments final : public Array {
public:
    explicit MappedArguments(const std::vector<Value>& args) : Array(args) {}

protected:
    ArgumentsMap* argumentsMap() override { return &map_; }

private:
    ArgumentsMap map_;
};

/**
 * @brief Error object (ES2022 with cause support)
 */
class Error : public Object {
public:
    Error(const std::string& message, const std::string& name = "Error");
    Error(const std::string& message, const std::string& name, Value cause);
    
    const std::string& message() const { return message_; }
    const std::string& name() const { return name_; }
    Value cause() const { return cause_; }
    
    // Stack trace (if available)
    const std::string& stack() const { return stack_; }
    void setStack(const std::string& stack) { stack_ = stack; }
    
    // Error construction helpers
    static Error* typeError(const std::string& message);
    static Error* rangeError(const std::string& message);
    static Error* referenceError(const std::string& message);
    static Error* syntaxError(const std::string& message);
    static Error* uriError(const std::string& message);
    static Error* evalError(const std::string& message);
    static Error* aggregateError(const std::string& message, const std::vector<Value>& errors);
    
    // With cause (ES2022)
    static Error* withCause(const std::string& name, const std::string& message, Value cause);
    
private:
    void defineHidden(const std::string& key, Value value);
    void defineStandardProperties();

    std::string message_;
    std::string name_;
    Value cause_;
    std::string stack_;

public:
    // Every cell and value this object holds (the GC traces through it)
    void trace(Tracer& tracer) const override {
        Object::trace(tracer);
        tracer.value(cause_);
    }
};

/**
 * @brief structuredClone helper for deep cloning (ES2021)
 */
class StructuredClone {
public:
    static Value clone(const Value& value);
    static Value clone(const Value& value, const std::vector<Object*>& transfer);
    
private:
    static Value cloneInternal(const Value& value, std::unordered_map<Object*, Object*>& seen);
    static Object* cloneObject(Object* obj, std::unordered_map<Object*, Object*>& seen);
    static Array* cloneArray(Array* arr, std::unordered_map<Object*, Object*>& seen);
};

} // namespace Zepra::Runtime
