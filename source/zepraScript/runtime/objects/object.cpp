// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file object.cpp
 * @brief JavaScript object implementation
 */

#include "runtime/objects/object.hpp"
#include "runtime/objects/string_utf16.hpp"
#include "runtime/objects/proxy.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/objects/well_known_symbols.hpp"
#include "runtime/execution/vm.hpp"
#include "builtins/array.hpp"
#include <algorithm>
#include <bit>
#include <charconv>
#include <memory>

namespace Zepra::Runtime {

// =============================================================================
// Object
// =============================================================================

Object::Object(ObjectType type) : objectType_(type) {}

static constexpr uint8_t kDefaultAttributes = static_cast<uint8_t>(PropertyAttribute::Default);

static PropertyAttribute attributesOf(const PropertyTable::Slot& slot) {
    return static_cast<PropertyAttribute>(slot.attributes());
}

// The element slot a canonical array-index key ("0", "17"; not "01" or
// "-1") names, or SIZE_MAX when the key is not one
static size_t canonicalIndexOf(std::string_view key) {
    if (key.empty() || key.size() > 10 || key[0] < '0' || key[0] > '9') return SIZE_MAX;
    if (key.size() > 1 && key[0] == '0') return SIZE_MAX;
    uint64_t index = 0;
    for (char c : key) {
        if (c < '0' || c > '9') return SIZE_MAX;
        index = index * 10 + static_cast<uint64_t>(c - '0');
    }
    return index < 0xFFFFFFFFull ? static_cast<size_t>(index) : SIZE_MAX;
}

// A String object owns its characters and its length (ECMA-262 10.4.3). They
// are answered from its text: storing them would make Object(text) linear.
static bool isStringCharacter(const Object* object, size_t index) {
    return object->objectType() == ObjectType::String && index != SIZE_MAX &&
           index < static_cast<const String*>(object)->length();
}

static bool isStringPart(const Object* object, const std::string& key) {
    return object->objectType() == ObjectType::String &&
           (key == "length" || isStringCharacter(object, canonicalIndexOf(key)));
}

static Value stringPart(const Object* object, const std::string& key) {
    const auto* text = static_cast<const String*>(object);
    if (key == "length") return Value::number(static_cast<double>(text->length()));
    return text->charAt(canonicalIndexOf(key));
}

Value Object::get(const std::string& key) const {
    // Check own properties
    if (const auto* own = properties_.find(key)) return own->value();

    // An index key written as a string ("0" from Object.keys, JSON, assign)
    // names the dense element storage
    if (!elements_.empty()) {
        const size_t index = canonicalIndexOf(key);
        if (hasElement(index)) return elements_[index];
    }
    if (isStringPart(this, key)) return stringPart(this, key);

    // Check prototype chain
    if (prototype_) {
        return prototype_->get(key);
    }
    
    return Value::undefined();
}

Value Object::get(uint32_t index) const {
    if (index < elements_.size() && !elements_[index].isUndefined()) return elements_[index];
    // An index property kept by key. An accessor reads as undefined here;
    // the VM, which can run its getter, looks for one then.
    if (hasKeyedIndices_) {
        if (const auto* own = properties_.find(std::to_string(index))) return own->value();
    }
    if (isStringCharacter(this, index)) return static_cast<const String*>(this)->charAt(index);
    // An array's own undefined hides what its prototypes have
    if (prototype_ && hasElement(index)) return Value::undefined();
    if (index >= elements_.size()) {
        // Keyed storage (own, then the prototypes' named properties)
        Value named = get(std::to_string(index));
        if (!named.isUndefined()) return named;
    }

    // Elements of the prototype chain: Object.create(o) must see o[0]
    // (Polymer's mixin dedupe sets are chains of objects keyed by integers)
    for (const Object* p = prototype_; p && p->objectType() != ObjectType::Proxy; p = p->prototype_) {
        if (index < p->elements_.size() && !p->elements_[index].isUndefined()) {
            return p->elements_[index];
        }
    }
    return Value::undefined();
}

bool Object::set(const std::string& key, Value value) {
    if (auto* own = properties_.find(key)) {
        if (!hasAttribute(attributesOf(*own), PropertyAttribute::Writable)) return false;
        own->setValue(value);
        gcWrite(value);
        return true;
    }
    if (isStringPart(this, key)) return false;
    const size_t index = canonicalIndexOf(key);
    if (index != SIZE_MAX && (index < elements_.size() || isArray())) {
        return Object::set(static_cast<uint32_t>(index), value);
    }
    // A non-extensible object takes no new properties (private fields are
    // still added: they are not properties)
    if (!extensible_ && key.compare(0, 10, "@@private:") != 0) return false;
    properties_.add(key, kDefaultAttributes, value);
    gcWrite(value);
    if (index != SIZE_MAX) hasKeyedIndices_ = true;
    return true;
}

// Indices far beyond the current end (sparse arrays such as a[4e9], and the
// well-known symbol IDs 0xFFFF00xx) go to keyed storage: growing the dense
// array to them would allocate up to 32 GB. get/has/delete by index already
// fall back to the keyed form.
static constexpr size_t kMaxDenseGap = size_t(1) << 16;

bool Object::set(uint32_t index, Value value) {
    if (index < elements_.size() && !elements_[index].isUndefined() && !value.isUndefined() && !elementsFrozen_) {
        elements_[index] = value;
        gcWrite(value);
        return true;
    }
    return addElement(index, value);
}

// A new index property, or one that the plain store above does not cover
bool Object::addElement(uint32_t index, Value value) {
    if (hasKeyedIndices_) {
        if (auto* own = properties_.find(std::to_string(index))) {
            if (own->isAccessor() || !hasAttribute(attributesOf(*own), PropertyAttribute::Writable)) return false;
            own->setValue(value);
            gcWrite(value);
            return true;
        }
    }
    if (isStringCharacter(this, index)) return false;
    const size_t size = elements_.size();
    auto* array = isArray() ? dynamic_cast<Array*>(this) : nullptr;
    const bool present = index < size && hasElement(index);
    if (present ? elementsFrozen_ : !extensible_) return false;
    // Outside an array a dense undefined means "no property", so such a
    // value is kept by name; so are indices far beyond the end
    const bool byName = (value.isUndefined() && !array) || (index >= size && index - size > kMaxDenseGap);
    if (lengthReadOnly_ && index >= length()) return false;
    if (byName) {
        if (array && index >= size) array->sparseLength_ = std::max(array->length(), size_t(index) + 1);
        if (present) elements_[index] = Value::undefined();
        // One that was there keeps its attributes (those of a sealed object)
        properties_.add(std::to_string(index), present ? static_cast<uint8_t>(elementAttributes()) : kDefaultAttributes, value);
        gcWrite(value);
        hasKeyedIndices_ = true;
        return true;
    }
    if (index >= size) {
        elements_.resize(static_cast<size_t>(index) + 1, Value::undefined());
        // Reached by the storage, which may shrink again: pop() must not leave
        // a length() past its end
        if (array && array->sparseLength_ <= elements_.size()) array->sparseLength_ = 0;
        if (hasKeyedIndices_) adoptKeyedIndices(size);
        if (array && index > size) array->markHoles(size, index);
    }
    elements_[index] = value;
    if (array && value.isUndefined()) array->fillHole(index);
    gcWrite(value);
    return true;
}

// Index keys stored by name (set beyond kMaxDenseGap, or as strings) that the
// dense storage now covers move into it: reads by index look there first, so
// webpack's module table (ids such as 92310 and 138480 added out of order)
// lost entries once a smaller id grew the array past them
void Object::adoptKeyedIndices(size_t from) {
    const size_t size = elements_.size();
    auto adopt = [&](size_t index, PropertyTable::Slot& slot) {
        if (slot.isAccessor() || slot.attributes() != kDefaultAttributes || slot.value().isUndefined()) return false;
        elements_[index] = slot.value();
        properties_.remove(slot);
        return true;
    };
    // Appending looks up only the new indices: walking all properties each
    // time would be quadratic. The walk, which also finds out whether any
    // index is left, is done when the storage passes a power of two.
    if (size - from <= properties_.size() && std::bit_width(from) == std::bit_width(size)) {
        for (size_t index = from; index < size; ++index) {
            if (auto* slot = properties_.find(std::to_string(index))) adopt(index, *slot);
        }
        return;
    }
    bool remaining = false;
    properties_.forEach([&](PropertyTable::Slot& slot) {
        const size_t index = canonicalIndexOf(slot.name()->text());
        if (index == SIZE_MAX) return;
        if (index < from || index >= size || !adopt(index, slot)) remaining = true;
    });
    hasKeyedIndices_ = remaining || (isArray() && length() > size);
}

bool Object::hasElement(size_t index) const {
    if (index >= elements_.size()) return false;
    if (!elements_[index].isUndefined()) return true;
    // A slot holding undefined is an element of an array unless it is a hole
    const auto* array = isArray() ? dynamic_cast<const Array*>(this) : nullptr;
    return array && !array->isHole(index);
}

bool Object::has(const std::string& key) const {
    if (properties_.find(key)) return true;
    if (!elements_.empty() && hasElement(canonicalIndexOf(key))) return true;
    if (isStringPart(this, key)) return true;
    if (prototype_) {
        return prototype_->has(key);
    }
    return false;
}

bool Object::has(uint32_t index) const {
    if (hasElement(index)) return true;
    if (has(std::to_string(index))) return true;
    // Elements of the prototype chain count too (`0 in Object.create([1])`)
    for (const Object* p = prototype_; p && p->objectType() != ObjectType::Proxy; p = p->prototype_) {
        if (index < p->elements_.size() && !p->elements_[index].isUndefined()) return true;
    }
    return false;
}

bool Object::hasOwnProperty(const std::string& key) const {
    if (properties_.find(key)) return true;

    return (!elements_.empty() && hasElement(canonicalIndexOf(key))) || isStringPart(this, key);
}

bool Object::deleteProperty(const std::string& key) {
    if (isFunction()) {
        if (key == "prototype") storeLazyPrototype();
        else if (key == "length" || key == "name") storeLazyNameAndLength();
    } else if (isArray() && key == "length") {
        return arguments_;
    } else if (isStringPart(this, key)) {
        return false;
    }
    if (arguments_) storeLazyNameAndLength();   // its Symbol.iterator can be deleted
    if (!elements_.empty()) {
        const size_t index = canonicalIndexOf(key);
        if (hasElement(index)) return Object::deleteProperty(static_cast<uint32_t>(index));
    }
    if (auto* own = properties_.find(key)) {
        if (!hasAttribute(attributesOf(*own), PropertyAttribute::Configurable)) return false;
        properties_.remove(*own);
    }
    return true;
}

// Named keys in insertion order. A key that was deleted and added again
// counts where it was added last.
std::vector<std::string> Object::orderedNamedKeys() const {
    std::vector<std::string> keys;
    keys.reserve(properties_.size());
    properties_.forEach([&](const PropertyTable::Slot& slot) { keys.emplace_back(slot.name()->text()); });
    return keys;
}

bool Object::deleteProperty(uint32_t index) {
    if (hasElement(index)) {
        if (elementsSealed_) return false;
        elements_[index] = Value::undefined();
        if (auto* array = isArray() ? dynamic_cast<Array*>(this) : nullptr) {
            array->markHoles(index, size_t(index) + 1);
            // A deleted element of a mapped arguments object no longer
            // follows its parameter (ECMA-262 10.4.4.5)
            if (arguments_) array->unmapArgument(index);
        }
        return true;
    }
    const bool removed = deleteProperty(std::to_string(index));
    if (removed && arguments_) {
        if (auto* array = dynamic_cast<Array*>(this)) array->unmapArgument(index);
    }
    return removed;
}

bool Object::defineProperty(const std::string& key, const PropertyDescriptor& desc) {
    if (isStringPart(this, key)) return false;
    const size_t index = canonicalIndexOf(key);
    if (index != SIZE_MAX) return defineIndexProperty(index, key, desc);
    const uint8_t attributes = static_cast<uint8_t>(desc.attributes);
    auto* own = properties_.find(key);
    if (!own) {
        if (!extensible_) return false;
        own = &properties_.add(key, attributes, desc.value);
    }
    if (desc.isAccessorDescriptor()) PropertyTable::setAccessor(*own, desc);
    else PropertyTable::setData(*own, desc.value, attributes);
    gcWrite(desc.value);
    gcWrite(desc.getter);
    gcWrite(desc.setter);
    return true;
}

// The dense storage has no room for attributes: an index property lives there
// only while it has those of the other elements, and by name otherwise
bool Object::defineIndexProperty(size_t index, const std::string& key, const PropertyDescriptor& desc) {
    auto* own = hasKeyedIndices_ ? properties_.find(key) : nullptr;
    const bool dense = !own && hasElement(index);
    auto* array = isArray() ? dynamic_cast<Array*>(this) : nullptr;
    if (!own && !dense) {
        if (!extensible_ || (lengthReadOnly_ && index >= length())) return false;
    }
    if (arguments_ && array) {
        // [[DefineOwnProperty]] of a mapped arguments object (ECMA-262
        // 10.4.4.2): an accessor or a read-only element leaves the map, a
        // value goes to the parameter as well
        if (desc.isAccessorDescriptor()) {
            array->unmapArgument(index);
        } else {
            array->writeMappedParameter(index, desc.value);
            if (!hasAttribute(desc.attributes, PropertyAttribute::Writable)) array->unmapArgument(index);
        }
    }
    if (!own && !desc.isAccessorDescriptor() && desc.attributes == elementAttributes() &&
        (array || !desc.value.isUndefined())) {
        if (!dense) return addElement(static_cast<uint32_t>(index), desc.value);
        elements_[index] = desc.value;
        if (array && desc.value.isUndefined()) array->fillHole(index);
        gcWrite(desc.value);
        return true;
    }
    if (dense) {
        elements_[index] = Value::undefined();
        if (array) array->markHoles(index, index + 1);
    } else if (array && index >= array->length()) {
        if (index - elements_.size() <= kMaxDenseGap) array->setLength(index + 1);
        else array->sparseLength_ = index + 1;
    }
    const uint8_t attributes = static_cast<uint8_t>(desc.attributes);
    if (!own) own = &properties_.add(key, attributes, desc.value);
    hasKeyedIndices_ = true;
    if (desc.isAccessorDescriptor()) PropertyTable::setAccessor(*own, desc);
    else PropertyTable::setData(*own, desc.value, attributes);
    if (own->isAccessor() || !hasAttribute(desc.attributes, PropertyAttribute::Writable)) specialIndices_ = true;
    gcWrite(desc.value);
    gcWrite(desc.getter);
    gcWrite(desc.setter);
    return true;
}

void Object::lockOwnProperties(bool freeze) {
    storeLazyPrototype();
    storeLazyNameAndLength();
    extensible_ = false;
    elementsSealed_ = true;
    if (freeze) {
        elementsFrozen_ = true;
        if (isArray()) lengthReadOnly_ = true;
    }
    properties_.forEach([&](PropertyTable::Slot& slot) {
        if (slot.name()->text().substr(0, 10) == "@@private:") return;
        PropertyAttribute attributes = attributesOf(slot) & ~PropertyAttribute::Configurable;
        if (freeze) attributes = attributes & ~PropertyAttribute::Writable;
        slot.setAttributes(static_cast<uint8_t>(attributes));
        if (PropertyDescriptor* pair = slot.accessor()) pair->attributes = attributes;
    });
    if (hasKeyedIndices_) specialIndices_ = true;
}

bool Object::ownPropertiesLocked(bool frozen) const {
    storeLazyPrototype();
    storeLazyNameAndLength();
    if (!(frozen ? elementsFrozen_ : elementsSealed_)) {
        for (size_t i = 0; i < elements_.size(); ++i) {
            if (hasElement(i)) return false;
        }
    }
    if (frozen && isArray() && !lengthReadOnly_) return false;
    bool locked = true;
    properties_.forEach([&](const PropertyTable::Slot& slot) {
        if (!locked || slot.name()->text().substr(0, 10) == "@@private:") return;
        const PropertyAttribute attributes = attributesOf(slot);
        if (hasAttribute(attributes, PropertyAttribute::Configurable) ||
            (frozen && !slot.isAccessor() && hasAttribute(attributes, PropertyAttribute::Writable))) locked = false;
    });
    return locked;
}

bool Object::lookupProperty(const std::string& key, Value& value,
                            const PropertyDescriptor*& accessor, Object** proxy, bool* readOnly) const {
    const size_t index = canonicalIndexOf(key);
    for (const Object* o = this; o; o = o->prototype_) {
        if (o->isAnyProxy() && o != this) {
            if (proxy) *proxy = const_cast<Object*>(o);
            return false;
        }
        if (const auto* own = o->properties_.find(key)) {
            accessor = own->accessor();
            if (!accessor) {
                value = own->value();
                if (readOnly) *readOnly = (own->attributes() & static_cast<uint8_t>(PropertyAttribute::Writable)) == 0;
            }
            return true;
        }
        if (index < o->elements_.size() && o->hasElement(index)) {
            value = o->elements_[index];
            accessor = nullptr;
            if (readOnly) *readOnly = o->elementsFrozen_;
            return true;
        }
        if (isStringPart(o, key)) {
            value = stringPart(o, key);
            accessor = nullptr;
            if (readOnly) *readOnly = true;
            return true;
        }
    }
    return false;
}

std::optional<PropertyDescriptor> Object::getOwnPropertyDescriptor(const std::string& key) const {
    const auto* own = properties_.find(key);
    if (!own) return std::nullopt;
    if (const PropertyDescriptor* pair = own->accessor()) return *pair;
    PropertyDescriptor desc;
    desc.value = own->value();
    desc.attributes = attributesOf(*own);
    return desc;
}

std::optional<PropertyDescriptor> Object::describeOwnProperty(const std::string& key) const {
    if (isFunction()) {
        if (key == "prototype") storeLazyPrototype();
        else if (key == "length" || key == "name") storeLazyNameAndLength();
    }
    if (auto named = getOwnPropertyDescriptor(key)) return named;
    PropertyDescriptor desc;
    const size_t index = canonicalIndexOf(key);
    if (hasElement(index)) {
        desc.value = elements_[index];
        desc.attributes = elementAttributes();
        return desc;
    }
    if (isArray() && key == "length") {
        desc.value = Value::number(static_cast<double>(length()));
        desc.attributes = lengthReadOnly_ ? PropertyAttribute::None : PropertyAttribute::Writable;
        // An arguments object's length is an ordinary property (10.4.4.6)
        if (arguments_) desc.attributes = desc.attributes | PropertyAttribute::Configurable;
        return desc;
    }
    if (arguments_) {
        // Symbol.iterator is the original Array.prototype.values (10.4.4.6
        // step 7). It is answered here and not stored: most calls that use
        // `arguments` never ask for it. storeLazyNameAndLength() stores it
        // before it can change; from then on it is found above, or deleted.
        static const std::string iteratorKey = symbolPropertyKey(WellKnownSymbols::Iterator);
        VM* vm = !nameAndLengthStored_ && key == iteratorKey ? VM::current() : nullptr;
        if (!vm) return std::nullopt;
        desc.value = vm->homeOf(this).intrinsic(VM::Intrinsic::Array)->internalSlot("values");
        desc.attributes = PropertyAttribute::Writable | PropertyAttribute::Configurable;
        return desc;
    }
    if (objectType_ == ObjectType::TypedArray && index < length()) {
        desc.value = get(static_cast<uint32_t>(index));
        return desc;
    }
    if (hasComputedElements() && index < length()) {
        desc.value = get(static_cast<uint32_t>(index));
        desc.attributes = PropertyAttribute::Enumerable | PropertyAttribute::Configurable;
        return desc;
    }
    if (isStringPart(this, key)) {
        desc.value = stringPart(this, key);
        desc.attributes = key == "length" ? PropertyAttribute::None : PropertyAttribute::Enumerable;
        return desc;
    }
    // collection.name, unless the interface has a member of that name (Web
    // IDL 3.9.7, named property visibility)
    if (hasComputedElements() && !(prototype_ && prototype_->has(key)) && namedProperty(key, desc.value)) {
        desc.attributes = PropertyAttribute::Configurable;
        return desc;
    }
    return std::nullopt;
}

// Symbol-keyed and class-private (#name) properties share the string key
// space under reserved "@@" prefixes; they are never property names
static bool isInternalPropertyKey(std::string_view key) {
    return key.size() > 2 && key[0] == '@' && key[1] == '@' &&
           (key.compare(2, 7, "symbol:") == 0 || key.compare(2, 8, "private:") == 0);
}

// Integer keys come first, ascending (ECMA-262 OrdinaryOwnPropertyKeys),
// including the ones kept by name rather than in the dense storage
static void orderIndexKeysFirst(std::vector<std::string>& keys) {
    std::vector<std::pair<size_t, std::string>> indices;
    std::vector<std::string> named;
    for (auto& key : keys) {
        size_t index = canonicalIndexOf(key);
        if (index != SIZE_MAX) indices.emplace_back(index, std::move(key));
        else named.push_back(std::move(key));
    }
    std::stable_sort(indices.begin(), indices.end(),
                     [](const auto& a, const auto& b) { return a.first < b.first; });
    keys.clear();
    for (size_t i = 0; i < indices.size(); i++) {
        if (i > 0 && indices[i].first == indices[i - 1].first) continue;
        keys.push_back(std::move(indices[i].second));
    }
    for (auto& key : named) keys.push_back(std::move(key));
}

std::vector<std::string> Object::getOwnPropertyNames() const {
    std::vector<std::string> exotic;
    if (exoticOwnKeys(exotic, false)) return exotic;
    return ordinaryOwnKeys(false);
}

std::vector<std::string> Object::ownStringKeys() const {
    storeLazyNameAndLength();
    storeLazyPrototype();
    std::vector<std::string> names = getOwnPropertyNames();
    if (isFunction() && !callableProxy_) {
        // Created with the function, whenever they were stored
        auto front = std::find_if(names.begin(), names.end(),
                                  [](const std::string& name) { return canonicalIndexOf(name) == SIZE_MAX; });
        for (const char* first : {"length", "name", "prototype"}) {
            auto at = std::find(front, names.end(), first);
            if (at == names.end()) continue;
            std::rotate(front, at, at + 1);
            ++front;
        }
        return names;
    }
    if (!isArray() || properties_.find("length")) return names;
    // Created with the array: after the indices, before any other name
    auto at = std::find_if(names.begin(), names.end(),
                           [](const std::string& name) { return canonicalIndexOf(name) == SIZE_MAX; });
    names.insert(at, "length");
    return names;
}

std::vector<uint32_t> Object::ownSymbolKeys() const {
    std::vector<uint32_t> symbols;
    if (isAnyProxy()) {
        if (const Proxy* proxy = Proxy::from(const_cast<Object*>(this))) return proxy->symbolKeys(false);
        return symbols;
    }
    if (arguments_) storeLazyNameAndLength();   // its own Symbol.iterator
    static const std::string prefix = "@@symbol:";
    for (const std::string& key : orderedNamedKeys()) {
        if (key.compare(0, prefix.size(), prefix) != 0) continue;
        char* end = nullptr;
        unsigned long id = std::strtoul(key.c_str() + prefix.size(), &end, 10);
        if (end && *end == '\0') symbols.push_back(static_cast<uint32_t>(id));
    }
    return symbols;
}

std::vector<uint32_t> Object::enumerableSymbolKeys() const {
    std::vector<uint32_t> symbols;
    if (isAnyProxy()) {
        if (const Proxy* proxy = Proxy::from(const_cast<Object*>(this))) return proxy->symbolKeys(true);
        return symbols;
    }
    static constexpr std::string_view prefix = "@@symbol:";
    properties_.forEach([&](const PropertyTable::Slot& slot) {
        const std::string_view key = slot.name()->text();
        if (key.size() <= prefix.size() || key.compare(0, prefix.size(), prefix) != 0) return;
        if (!hasAttribute(attributesOf(slot), PropertyAttribute::Enumerable)) return;
        uint32_t id = 0;
        auto [end, error] = std::from_chars(key.data() + prefix.size(), key.data() + key.size(), id);
        if (error == std::errc() && end == key.data() + key.size()) symbols.push_back(id);
    });
    return symbols;
}

void Object::makeOwnPropertiesNonEnumerable() {
    properties_.forEach([](PropertyTable::Slot& slot) {
        if (isInternalPropertyKey(slot.name()->text())) return;
        const PropertyAttribute attributes = attributesOf(slot) & ~PropertyAttribute::Enumerable;
        slot.setAttributes(static_cast<uint8_t>(attributes));
        if (PropertyDescriptor* pair = slot.accessor()) pair->attributes = attributes;
    });
}

std::vector<std::string> Object::keys() const {
    std::vector<std::string> exotic;
    if (exoticOwnKeys(exotic, true)) return exotic;
    return ordinaryOwnKeys(true);
}

std::vector<std::string> Object::ordinaryOwnKeys(bool enumerableOnly) const {
    std::vector<std::string> result;
    result.reserve(properties_.size() + elements_.size());

    // Indexed properties
    const size_t characters = objectType_ == ObjectType::String ? length() : 0;
    for (size_t i = 0; i < characters; i++) result.push_back(std::to_string(i));
    for (size_t i = 0; i < elements_.size(); i++) {
        if (hasElement(i)) result.push_back(std::to_string(i));
    }
    if (objectType_ == ObjectType::TypedArray) {
        for (size_t i = 0, count = length(); i < count; i++) result.push_back(std::to_string(i));
    }

    if (objectType_ == ObjectType::String && !enumerableOnly) result.push_back("length");

    // Named properties, in insertion order; symbol and private keys are not string keys
    properties_.forEach([&](const PropertyTable::Slot& slot) {
        if (isInternalPropertyKey(slot.name()->text())) return;
        if (enumerableOnly && !hasAttribute(attributesOf(slot), PropertyAttribute::Enumerable)) return;
        result.emplace_back(slot.name()->text());
    });
    if (hasKeyedIndices_) orderIndexKeysFirst(result);
    return result;
}

bool Object::isCallable() const {
    return isFunction();
}

bool Object::isConstructor() const {
    if (!isFunction()) return false;
    return static_cast<const Function*>(this)->isConstructor();
}

size_t Object::length() const {
    return elements_.size();
}

void Object::setLength(size_t len) {
    elements_.resize(len, Value::undefined());
}

void Object::trace(Tracer& tracer) const {
    tracer.cell(prototype_);
    properties_.trace(tracer);
    tracer.values(elements_);
}

Value Object::internalSlot(const std::string& name) const {
    const Value* value = properties_.internalSlot(name);
    return value ? *value : Value::undefined();
}

void Object::setInternalSlot(const std::string& name, Value value) {
    properties_.setInternalSlot(name, value);
    gcWrite(value);
}

// =============================================================================
// String
// =============================================================================

// The prototype every String of this thread starts with. One per thread: each
// thread collects its own cells, so a page and a worker cannot share one.
// Never destroyed: strings may be made until the thread ends.
static Object* getStringPrototype() {
    static thread_local GCRoot<Object>* root = nullptr;  // a root: nothing else holds it
    if (!root) {
        VM::NoRealm shared;   // every realm of the thread uses them
        root = new GCRoot<Object>(new Object());
        Object* stringProto = root->get();
        
        // slice(start, end?)
        stringProto->set("slice", Value::object(
            new Function("slice", [](const FunctionCallInfo& info) -> Value {
                Value thisVal = info.thisValue();
                if (!thisVal.isString()) return Value::undefined();
                String* str = static_cast<String*>(thisVal.asObject());
                const std::string& s = str->value();
                
                int64_t len = static_cast<int64_t>(s.size());
                int64_t start = info.argumentCount() > 0 ? static_cast<int64_t>(info.argument(0).toNumber()) : 0;
                int64_t end = info.argumentCount() > 1 ? static_cast<int64_t>(info.argument(1).toNumber()) : len;
                
                if (start < 0) start = std::max(len + start, int64_t(0));
                if (end < 0) end = std::max(len + end, int64_t(0));
                if (start > len) start = len;
                if (end > len) end = len;
                if (start >= end) return Value::string(collectable(new String("")));
                
                return Value::string(collectable(new String(s.substr(static_cast<size_t>(start), static_cast<size_t>(end - start)))));
            }, 2)));
        
        // toUpperCase()
        stringProto->set("toUpperCase", Value::object(
            new Function("toUpperCase", [](const FunctionCallInfo& info) -> Value {
                Value thisVal = info.thisValue();
                if (!thisVal.isString()) return Value::undefined();
                String* str = static_cast<String*>(thisVal.asObject());
                std::string result = str->value();
                std::transform(result.begin(), result.end(), result.begin(), ::toupper);
                return Value::string(collectable(new String(result)));
            }, 0)));
        
        // toLowerCase()
        stringProto->set("toLowerCase", Value::object(
            new Function("toLowerCase", [](const FunctionCallInfo& info) -> Value {
                Value thisVal = info.thisValue();
                if (!thisVal.isString()) return Value::undefined();
                String* str = static_cast<String*>(thisVal.asObject());
                std::string result = str->value();
                std::transform(result.begin(), result.end(), result.begin(), ::tolower);
                return Value::string(collectable(new String(result)));
            }, 0)));
        
        // trim()
        stringProto->set("trim", Value::object(
            new Function("trim", [](const FunctionCallInfo& info) -> Value {
                Value thisVal = info.thisValue();
                if (!thisVal.isString()) return Value::undefined();
                String* str = static_cast<String*>(thisVal.asObject());
                const std::string& s = str->value();
                const std::string ws = " \t\n\r\f\v";
                size_t start = s.find_first_not_of(ws);
                if (start == std::string::npos) return Value::string(collectable(new String("")));
                size_t end = s.find_last_not_of(ws);
                return Value::string(collectable(new String(s.substr(start, end - start + 1))));
            }, 0)));
        
        // charAt(index)
        stringProto->set("charAt", Value::object(
            new Function("charAt", [](const FunctionCallInfo& info) -> Value {
                Value thisVal = info.thisValue();
                if (!thisVal.isString()) return Value::undefined();
                String* str = static_cast<String*>(thisVal.asObject());
                size_t idx = info.argumentCount() > 0 ? static_cast<size_t>(info.argument(0).toNumber()) : 0;
                if (idx >= str->value().size()) return Value::string(collectable(new String("")));
                return Value::string(collectable(new String(std::string(1, str->value()[idx]))));
            }, 1)));
        
        // indexOf(search, start?)
        stringProto->set("indexOf", Value::object(
            new Function("indexOf", [](const FunctionCallInfo& info) -> Value {
                Value thisVal = info.thisValue();
                if (!thisVal.isString() || info.argumentCount() < 1) return Value::number(-1);
                String* str = static_cast<String*>(thisVal.asObject());
                std::string search = info.argument(0).toString();
                size_t start = info.argumentCount() > 1 ? static_cast<size_t>(info.argument(1).toNumber()) : 0;
                size_t pos = str->value().find(search, start);
                return Value::number(pos == std::string::npos ? -1 : static_cast<double>(pos));
            }, 1)));
        
        // split(separator)
        stringProto->set("split", Value::object(
            new Function("split", [](const FunctionCallInfo& info) -> Value {
                Value thisVal = info.thisValue();
                if (!thisVal.isString()) return Value::object(new Array({}));
                String* str = static_cast<String*>(thisVal.asObject());
                const std::string& s = str->value();
                
                if (info.argumentCount() < 1) {
                    std::vector<Value> parts;
                    parts.push_back(Value::string(collectable(new String(s))));
                    return Value::object(new Array(std::move(parts)));
                }
                
                std::string sep = info.argument(0).toString();
                std::vector<Value> parts;
                
                if (sep.empty()) {
                    for (char c : s) {
                        parts.push_back(Value::string(collectable(new String(std::string(1, c)))));
                    }
                } else {
                    size_t pos = 0, found;
                    while ((found = s.find(sep, pos)) != std::string::npos) {
                        parts.push_back(Value::string(collectable(new String(s.substr(pos, found - pos)))));
                        pos = found + sep.size();
                    }
                    parts.push_back(Value::string(collectable(new String(s.substr(pos)))));
                }
                
                return Value::object(new Array(std::move(parts)));
            }, 1)));
    }
    return root->get();
}

// What a std::string or std::u16string allocated; 0 while its text fits inside it
template<typename Text>
static size_t heapBytes(const Text& text) {
    static const size_t inside = Text().capacity();
    return text.capacity() > inside ? (text.capacity() + 1) * sizeof(typename Text::value_type) : 0;
}

String::String(std::string value)
    : Object(ObjectType::String)
    , text_(std::move(value))
{
    setPrototype(getStringPrototype());
    gcAddOwned(heapBytes(text_.flat));
}


String::String(const String* left, const String* right)
    : Object(ObjectType::String)
    , rope_(true)
    , text_(left, right, left->byteLength() + right->byteLength())
{
    setPrototype(getStringPrototype());
    ascii_ = left->isAscii() && right->isAscii() ? 1 : 0;
    ropeEdges_ = static_cast<int8_t>((right->endsWithLeadSurrogate() ? 1 : 0) |
                                     (left->startsWithTrailSurrogate() ? 2 : 0));
}

size_t String::gcOwnedBytes() const {
    return (rope_ ? 0 : heapBytes(text_.flat)) +
           (utf16_ ? sizeof(std::u16string) + heapBytes(*utf16_) : 0);
}

String::~String() {
    if (!rope_) std::destroy_at(&text_.flat);
}

// Below this size a flat copy costs no more than a rope node
static constexpr size_t kMinRopeBytes = 256;

String* String::concatenate(const String* left, const String* right) {
    if (right->byteLength() == 0) return const_cast<String*>(left);
    if (left->byteLength() == 0) return const_cast<String*>(right);
    if (left->endsWithLeadSurrogate() && right->startsWithTrailSurrogate()) {
        return collectable(new String(Utf16::joinSurrogates(left->value(), right->value())));
    }
    if (left->byteLength() + right->byteLength() < kMinRopeBytes) {
        std::string text;
        text.reserve(left->byteLength() + right->byteLength());
        text += left->value();
        text += right->value();
        return collectable(new String(std::move(text)));
    }
    return collectable(new String(left, right));
}

bool String::endsWithLeadSurrogate() const {
    if (rope_) return (ropeEdges_ & 1) != 0;
    if (text_.flat.size() < 3) return false;
    const auto* x = reinterpret_cast<const unsigned char*>(text_.flat.data() + text_.flat.size() - 3);
    return x[0] == 0xED && (x[1] & 0xF0) == 0xA0;
}

bool String::startsWithTrailSurrogate() const {
    if (rope_) return (ropeEdges_ & 2) != 0;
    if (text_.flat.size() < 3) return false;
    const auto* y = reinterpret_cast<const unsigned char*>(text_.flat.data());
    return y[0] == 0xED && (y[1] & 0xF0) == 0xB0;
}

// Builds the text of a rope, leaves left to right, with an explicit stack:
// `s += x` in a loop makes ropes hundreds of thousands of nodes deep
void String::flatten() const {
    std::string text;
    text.reserve(text_.halves.bytes);
    std::vector<const String*> pending;
    pending.push_back(text_.halves.right);
    pending.push_back(text_.halves.left);
    while (!pending.empty()) {
        const String* node = pending.back();
        pending.pop_back();
        if (node->rope_) {
            pending.push_back(node->text_.halves.right);
            pending.push_back(node->text_.halves.left);
        } else {
            text += node->text_.flat;
        }
    }
    std::construct_at(&text_.flat, std::move(text));
    rope_ = false;
    gcAddOwned(heapBytes(text_.flat));
}

bool String::asciiText(const std::string& text) {
    return Utf16::isAscii(text);
}

const std::u16string& String::utf16() const {
    if (!utf16_) {
        utf16_ = std::make_unique<std::u16string>(Utf16::toUtf16(value()));
        gcAddOwned(sizeof(std::u16string) + heapBytes(*utf16_));
    }
    return *utf16_;
}

std::string String::substringUnits(size_t from, size_t to) const {
    const size_t size = length();
    if (to > size) to = size;
    if (from >= to) return std::string();
    if (isAscii()) return value().substr(from, to - from);
    // A long part near an end of the text is copied as bytes: finding where it
    // starts and stops costs less than converting it back from UTF-16. A part
    // that splits a surrogate pair has no byte range.
    const std::u16string& units = utf16();
    const auto splitsPair = [&](size_t at) {
        return at > 0 && at < size && Utf16::isTrailSurrogate(units[at]) && Utf16::isLeadSurrogate(units[at - 1]);
    };
    if (from + (size - to) < to - from && !splitsPair(from) && !splitsPair(to)) {
        const std::string& text = value();
        const size_t begin = Utf16::byteOffsetOfUnit(text, from);
        size_t end = text.size();
        for (size_t left = size - to; left > 0 && end > begin;) {
            // One character backwards: 4 bytes are two units, fewer are one
            size_t start = end - 1;
            while (start > begin && (static_cast<unsigned char>(text[start]) & 0xC0) == 0x80) --start;
            left -= std::min<size_t>(left, end - start == 4 ? 2 : 1);
            end = start;
        }
        return text.substr(begin, end - begin);
    }
    return Utf16::fromUtf16(units.data() + from, to - from);
}

Value String::charAt(size_t index) const {
    if (index >= length()) {
        return Value::string(collectable(new String("")));
    }
    if (isAscii()) return Value::string(collectable(new String(std::string(1, value()[index]))));
    std::string unit;
    Utf16::appendWtf8(unit, utf16()[index]);
    return Value::string(collectable(new String(std::move(unit))));
}

int String::charCodeAt(size_t index) const {
    if (index >= length()) {
        return -1; // NaN in JS
    }
    return codeUnitAt(index);
}

String* String::concat(const String* other) const {
    return concatenate(this, other);
}

String* String::substring(size_t start, size_t end) const {
    if (start > end) std::swap(start, end);
    auto* part = collectable(new String(substringUnits(start, end)));
    // Lexers cut a text down piece by piece (src = src.substring(n)) and read
    // each rest by index: it takes over its UTF-16 form instead of decoding it
    constexpr size_t kWorthKeeping = 128;
    if (!isAscii() && part->byteLength() > kWorthKeeping && !part->isAscii()) {
        const std::u16string& units = utf16();
        end = std::min(end, units.size());
        part->utf16_ = std::make_unique<std::u16string>(units, start, end - start);
        part->gcAddOwned(sizeof(std::u16string) + heapBytes(*part->utf16_));
    }
    return part;
}

String* String::toLowerCase() const {
    std::string result = value();
    std::transform(result.begin(), result.end(), result.begin(), ::tolower);
    return collectable(new String(result));
}

String* String::toUpperCase() const {
    std::string result = value();
    std::transform(result.begin(), result.end(), result.begin(), ::toupper);
    return collectable(new String(result));
}

String* String::trim() const {
    const std::string whitespace = " \t\n\r\f\v";
    size_t start = value().find_first_not_of(whitespace);
    if (start == std::string::npos) {
        return collectable(new String(""));
    }
    size_t end = value().find_last_not_of(whitespace);
    return collectable(new String(value().substr(start, end - start + 1)));
}

int String::indexOf(const std::string& search, size_t start) const {
    if (start >= value().size()) return -1;
    size_t pos = value().find(search, start);
    return pos == std::string::npos ? -1 : static_cast<int>(pos);
}

int String::lastIndexOf(const std::string& search) const {
    size_t pos = value().rfind(search);
    return pos == std::string::npos ? -1 : static_cast<int>(pos);
}

bool String::includes(const std::string& search, size_t start) const {
    return indexOf(search, start) != -1;
}

bool String::startsWith(const std::string& prefix, size_t start) const {
    if (start + prefix.size() > value().size()) return false;
    return value().compare(start, prefix.size(), prefix) == 0;
}

bool String::endsWith(const std::string& suffix) const {
    if (suffix.size() > value().size()) return false;
    return value().compare(value().size() - suffix.size(), suffix.size(), suffix) == 0;
}

// =============================================================================
// Array
// =============================================================================

// An array stores no prototype link but the number of the realm it was made
// in: the VM resolves it to that realm's Array.prototype (VM::prototypeOf), so
// Array.prototype.x = ... reaches every array of the realm.

Array::Array()
    : Object(ObjectType::Array)
    , realm_(VM::realmOfNewFunctions())
{
}

Array::Array(size_t length)
    : Object(ObjectType::Array)
    , realm_(VM::realmOfNewFunctions())
{
    elements_.resize(length, Value::undefined());
}

Array::Array(std::vector<Value> elements)
    : Object(ObjectType::Array)
    , realm_(VM::realmOfNewFunctions())
{
    // Assign to the base class elements_
    Object::elements_ = std::move(elements);
    for (const Value& v : Object::elements_) gcWrite(v);  // a by-value Array
}

void Array::HoleMarks::add(size_t from, size_t to) {
    const size_t last = (to - 1) / 64;
    if (words_.size() <= last) words_.resize(last + 1);
    for (size_t w = from / 64; w <= last; ++w) words_[w] |= maskFrom(w, from) & ~maskFrom(w, to);
}

size_t Array::HoleMarks::next(size_t i, size_t end) const {
    for (size_t w = i / 64; w < words_.size() && w * 64 < end; ++w) {
        if (const uint64_t marks = words_[w] & maskFrom(w, i) & ~maskFrom(w, end)) return w * 64 + std::countr_zero(marks);
    }
    return SIZE_MAX;
}

void Array::HoleMarks::truncate(size_t size) {
    if (size / 64 < words_.size()) {
        words_.resize(size / 64 + 1);
        words_.back() &= ~maskFrom(size / 64, size);
    }
    trim();
}

void Array::HoleMarks::insertSlots(size_t at, size_t count) {
    if (count == 0 || at / 64 >= words_.size()) return;
    const size_t skip = count / 64, bits = count % 64;
    words_.resize(words_.size() + skip + 1);
    for (size_t w = words_.size(); w-- > at / 64;) {
        uint64_t moved = 0;
        if (w >= skip) moved = words_[w - skip] << bits;
        if (bits && w > skip) moved |= words_[w - skip - 1] >> (64 - bits);
        const uint64_t mask = maskFrom(w, at + count);
        words_[w] = (words_[w] & ~maskFrom(w, at)) | (moved & mask);
    }
    trim();
}

void Array::HoleMarks::eraseSlots(size_t at, size_t count) {
    if (count == 0 || at / 64 >= words_.size()) return;
    const size_t skip = count / 64, bits = count % 64, first = at / 64;
    const uint64_t kept = words_[first] & ~maskFrom(first, at);
    size_t w = first;
    for (; w + skip + 1 < words_.size(); ++w) {
        words_[w] = words_[w + skip] >> bits | words_[w + skip + 1] << 1 << (63 - bits);
    }
    if (w + skip < words_.size()) {
        words_[w] = words_[w + skip] >> bits;
        ++w;
    }
    words_.resize(std::max(w, first + 1));
    if (w == first) words_[first] = 0;
    words_[first] = (words_[first] & maskFrom(first, at)) | kept;
    trim();
}

void Array::push(Value value) {
    if (sparseLength_ > elements_.size()) {
        if (sparseLength_ < 0xFFFFFFFFu) Object::set(static_cast<uint32_t>(sparseLength_), value);
        return;
    }
    elements_.push_back(value);
    if (holes_ && value.isUndefined()) fillHole(elements_.size() - 1);
    gcWrite(value);
}

Value Array::pop() {
    if (elements_.empty()) {
        return Value::undefined();
    }
    Value val = elements_.back();
    elements_.pop_back();
    return val;
}

void Array::unshift(Value value) {
    elements_.insert(elements_.begin(), value);
    if (holes_) holes_->insertSlots(0, 1);
    gcWrite(value);
}

Value Array::shift() {
    if (elements_.empty()) {
        return Value::undefined();
    }
    Value val = elements_.front();
    elements_.erase(elements_.begin());
    if (holes_) {
        holes_->eraseSlots(0, 1);
        if (holes_->empty()) holes_.reset();
    }
    return val;
}

Value Array::at(size_t index) const {
    if (index < elements_.size()) {
        if (hasKeyedIndices_ && elements_[index].isUndefined()) {
            if (const auto* own = properties_.find(std::to_string(index))) return own->value();
        }
        return elements_[index];
    }
    if (index < sparseLength_) {
        if (const auto* own = properties_.find(std::to_string(index))) return own->value();
    }
    return Value::undefined();
}

void Array::splice(size_t start, size_t deleteCount, const std::vector<Value>& items) {
    if (start > elements_.size()) start = elements_.size();
    if (start + deleteCount > elements_.size()) {
        deleteCount = elements_.size() - start;
    }
    
    elements_.erase(elements_.begin() + start, 
                    elements_.begin() + start + deleteCount);
    elements_.insert(elements_.begin() + start, items.begin(), items.end());
    if (holes_) {
        holes_->eraseSlots(start, deleteCount);
        holes_->insertSlots(start, items.size());
        if (holes_->empty()) holes_.reset();
    }
    for (const Value& v : items) gcWrite(v);
}

Array* Array::slice(size_t start, size_t end) const {
    if (start > elements_.size()) start = elements_.size();
    if (end > elements_.size()) end = elements_.size();
    if (start > end) return new Array();
    
    std::vector<Value> result(elements_.begin() + start, elements_.begin() + end);
    return new Array(std::move(result));
}

Array* Array::concat(const Array* other) const {
    std::vector<Value> result = elements_;
    result.insert(result.end(), other->elements_.begin(), other->elements_.end());
    return new Array(std::move(result));
}

int Array::indexOf(const Value& value, size_t start) const {
    for (size_t i = start; i < elements_.size(); i++) {
        if (elements_[i].strictEquals(value)) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

bool Array::includes(const Value& value, size_t start) const {
    return indexOf(value, start) != -1;
}

void Array::reverse() {
    if (holes_) {
        auto marks = std::make_unique<HoleMarks>();
        const size_t size = elements_.size();
        for (size_t i = nextHole(0, size); i < size; i = nextHole(i + 1, size)) marks->add(size - 1 - i, size - i);
        holes_ = std::move(marks);
    }
    std::reverse(elements_.begin(), elements_.end());
}

void Array::fill(Value value, size_t start, size_t end) {
    if (start >= elements_.size()) return;
    if (end > elements_.size()) end = elements_.size();
    
    for (size_t i = start; i < end; i++) {
        elements_[i] = value;
    }
    gcWrite(value);
}

void Array::set(size_t index, Value value) {
    if (index >= elements_.size()) {
        if (hasKeyedIndices_ || index - elements_.size() > kMaxDenseGap) {
            Object::set(std::to_string(index), value);
            return;
        }
        const size_t old = elements_.size();
        elements_.resize(index + 1, Value::undefined());
        if (index > old) markHoles(old, index);
    }
    elements_[index] = value;
    if (holes_ && value.isUndefined()) fillHole(index);
    gcWrite(value);
}

// ArraySetLength steps 15-19: a read-only length stays, and shortening stops
// at an element that cannot be deleted (length() then says how far it got)
void Array::setLength(size_t len) {
    // Up to here empty slots are stored, as the elements to come will be;
    // past it only the length is kept (new Array(4294967295))
    constexpr size_t kMaxDenseGrowth = size_t(1) << 25;
    const size_t old = length();
    if (lengthReadOnly_ || len == old) return;
    if (len < old && elementsSealed_) {
        size_t last = std::min(old, elements_.size());
        while (last > len && !hasElement(last - 1)) --last;
        len = std::max(len, last);
    }
    if (len < old && hasKeyedIndices_) {
        std::vector<std::pair<size_t, std::string>> beyond;
        properties_.forEach([&](const PropertyTable::Slot& slot) {
            std::string key(slot.name()->text());
            const size_t index = canonicalIndexOf(key);
            if (index != SIZE_MAX && index >= len) beyond.emplace_back(index, std::move(key));
        });
        std::sort(beyond.begin(), beyond.end());
        while (!beyond.empty()) {
            auto* slot = properties_.find(beyond.back().second);
            if (!hasAttribute(attributesOf(*slot), PropertyAttribute::Configurable)) {
                len = std::min(old, beyond.back().first + 1);
                break;
            }
            properties_.remove(*slot);
            beyond.pop_back();
        }
    }
    const size_t stored = elements_.size();
    if (len > stored && (old > stored || len - stored > kMaxDenseGrowth)) {
        sparseLength_ = len;
        hasKeyedIndices_ = true;
        return;
    }
    sparseLength_ = 0;
    elements_.resize(len, Value::undefined());
    if (holes_ && len < stored) holes_->truncate(len);
    if (len > stored) markHoles(stored, len);  // a.length = n adds empty slots
}

void Array::growSparse(size_t len) {
    if (lengthReadOnly_ || len <= length()) return;
    sparseLength_ = len;
    hasKeyedIndices_ = true;
}

void Array::setSparse(uint32_t index, Value value) {
    const std::string key = std::to_string(index);
    if (index <= elements_.size() || !extensible_ || lengthReadOnly_ || properties_.find(key)) {
        Object::set(index, value);
        return;
    }
    growSparse(size_t(index) + 1);
    hasKeyedIndices_ = true;
    properties_.add(key, kDefaultAttributes, value);
    gcWrite(value);
}

// =============================================================================
// Error (ES2022 with cause support)
// =============================================================================

Error::Error(const std::string& message, const std::string& name)
    : Object(ObjectType::Error)
    , message_(message)
    , name_(name)
    , cause_(Value::undefined())
{
    defineStandardProperties();
}

Error::Error(const std::string& message, const std::string& name, Value cause)
    : Object(ObjectType::Error)
    , message_(message)
    , name_(name)
    , cause_(cause)
{
    defineStandardProperties();

    // ES2022: Set cause property if provided
    if (!cause.isUndefined()) defineHidden("cause", cause);
}

// Error properties are writable and configurable but not enumerable, so they
// do not show up in for-in, Object.keys or JSON.stringify
void Error::defineHidden(const std::string& key, Value value) {
    PropertyDescriptor desc;
    desc.value = value;
    desc.attributes = PropertyAttribute::Writable | PropertyAttribute::Configurable;
    defineProperty(key, desc);
}

void Error::defineStandardProperties() {
    defineHidden("message", Value::string(collectable(new String(message_))));
    defineHidden("name", Value::string(collectable(new String(name_))));
}

Error* Error::typeError(const std::string& message) {
    return new Error(message, "TypeError");
}

Error* Error::rangeError(const std::string& message) {
    return new Error(message, "RangeError");
}

Error* Error::referenceError(const std::string& message) {
    return new Error(message, "ReferenceError");
}

Error* Error::syntaxError(const std::string& message) {
    return new Error(message, "SyntaxError");
}

Error* Error::uriError(const std::string& message) {
    return new Error(message, "URIError");
}

Error* Error::evalError(const std::string& message) {
    return new Error(message, "EvalError");
}

Error* Error::aggregateError(const std::string& message, const std::vector<Value>& errors) {
    Error* err = new Error(message, "AggregateError");
    err->set("errors", Value::object(new Array(errors)));
    return err;
}

Error* Error::withCause(const std::string& name, const std::string& message, Value cause) {
    return new Error(message, name, cause);
}

// =============================================================================
// StructuredClone (ES2021)
// =============================================================================

Value StructuredClone::clone(const Value& value) {
    std::unordered_map<Object*, Object*> seen;
    return cloneInternal(value, seen);
}

Value StructuredClone::clone(const Value& value, const std::vector<Object*>& transfer) {
    // Transfer semantics: move objects instead of cloning
    // For simplicity, we just clone - full transfer requires detaching ArrayBuffers etc.
    (void)transfer;
    return clone(value);
}

Value StructuredClone::cloneInternal(const Value& value, std::unordered_map<Object*, Object*>& seen) {
    // Primitives are cloned by value
    if (value.isUndefined() || value.isNull() || value.isBoolean() || 
        value.isNumber() || value.isString()) {
        // Strings need to be cloned as new String objects
        if (value.isString()) {
            return Value::string(new String(value.toString()));
        }
        return value;
    }
    
    if (!value.isObject()) {
        return value;
    }
    
    Object* obj = value.asObject();
    
    // Check for circular reference
    auto it = seen.find(obj);
    if (it != seen.end()) {
        return Value::object(it->second);
    }
    
    // Clone based on type
    switch (obj->objectType()) {
        case ObjectType::Array:
            return Value::object(cloneArray(static_cast<Array*>(obj), seen));
            
        case ObjectType::Date: {
            // Clone Date - preserve timestamp
            Object* dateClone = new Object(ObjectType::Date);
            dateClone->set("[[DateValue]]", obj->internalSlot("[[DateValue]]"));
            seen[obj] = dateClone;
            return Value::object(dateClone);
        }
        
        case ObjectType::RegExp: {
            // Clone RegExp
            Object* regexpClone = new Object(ObjectType::RegExp);
            regexpClone->set("source", obj->get("source"));
            regexpClone->set("flags", obj->get("flags"));
            seen[obj] = regexpClone;
            return Value::object(regexpClone);
        }
        
        case ObjectType::Error: {
            // Clone Error with cause
            Error* errSrc = static_cast<Error*>(obj);
            Error* errClone = new Error(errSrc->message(), errSrc->name(), errSrc->cause());
            seen[obj] = errClone;
            return Value::object(errClone);
        }
        
        case ObjectType::Map: {
            // Clone Map
            Object* mapClone = new Object(ObjectType::Map);
            seen[obj] = mapClone;
            return Value::object(mapClone);
        }
        
        case ObjectType::Set: {
            // Clone Set
            Object* setClone = new Object(ObjectType::Set);
            seen[obj] = setClone;
            return Value::object(setClone);
        }
        
        default:
            // Clone ordinary object
            return Value::object(cloneObject(obj, seen));
    }
}

Object* StructuredClone::cloneObject(Object* obj, std::unordered_map<Object*, Object*>& seen) {
    Object* clone = new Object();
    seen[obj] = clone;
    
    // Clone enumerable own properties
    std::vector<std::string> keys = obj->keys();
    for (const auto& key : keys) {
        Value propValue = obj->get(key);
        Value clonedValue = cloneInternal(propValue, seen);
        clone->set(key, clonedValue);
    }
    
    return clone;
}

Array* StructuredClone::cloneArray(Array* arr, std::unordered_map<Object*, Object*>& seen) {
    Array* clone = new Array();
    seen[arr] = clone;
    
    for (size_t i = 0; i < arr->length(); i++) {
        Value elem = arr->at(i);
        Value clonedElem = cloneInternal(elem, seen);
        clone->push(clonedElem);
    }
    
    return clone;
}

} // namespace Zepra::Runtime
