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
#include "builtins/array.hpp"
#include <algorithm>

namespace Zepra::Runtime {

// Global shape counter for inline cache validation
uint32_t Object::nextShapeId_ = 1;

// =============================================================================
// Object
// =============================================================================

Object::Object(ObjectType type)
    : objectType_(type)
    , shapeId_(nextShapeId_++)
{
}

// The element slot a canonical array-index key ("0", "17"; not "01" or
// "-1") names, or SIZE_MAX when the key is not one
static size_t canonicalIndexOf(const std::string& key) {
    if (key.empty() || key.size() > 10 || key[0] < '0' || key[0] > '9') return SIZE_MAX;
    if (key.size() > 1 && key[0] == '0') return SIZE_MAX;
    uint64_t index = 0;
    for (char c : key) {
        if (c < '0' || c > '9') return SIZE_MAX;
        index = index * 10 + static_cast<uint64_t>(c - '0');
    }
    return index < 0xFFFFFFFFull ? static_cast<size_t>(index) : SIZE_MAX;
}

Value Object::get(const std::string& key) const {
    // Check own properties
    auto it = properties_.find(key);
    if (it != properties_.end()) {
        return it->second;
    }

    // An index key written as a string ("0" from Object.keys, JSON, assign)
    // names the dense element storage
    if (!elements_.empty()) {
        size_t index = canonicalIndexOf(key);
        if (index < elements_.size() && !elements_[index].isUndefined()) return elements_[index];
    }

    // Check prototype chain
    if (prototype_) {
        return prototype_->get(key);
    }
    
    return Value::undefined();
}

Value Object::get(uint32_t index) const {
    if (index < elements_.size()) {
        if (!elements_[index].isUndefined()) return elements_[index];
        // A hole may still be an index property kept by key (an accessor)
        if (hasKeyedIndices_) {
            auto it = properties_.find(std::to_string(index));
            if (it != properties_.end()) return it->second;
        }
    } else {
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
    // Check if property is writable
    auto descIt = descriptors_.find(key);
    if (descIt != descriptors_.end()) {
        if (!descIt->second.isWritable()) {
            return false;
        }
    }
    
    // Shape transition on new property (not on update)
    bool isNew = properties_.find(key) == properties_.end();
    // A non-extensible object takes no new properties (private fields are
    // still added: they are not properties)
    if (isNew && !extensible_ && descIt == descriptors_.end() && key.compare(0, 10, "@@private:") != 0) {
        return false;
    }
    properties_[key] = value;
    gcWrite(value);
    if (isNew && !hasKeyedIndices_ && canonicalIndexOf(key) != SIZE_MAX) hasKeyedIndices_ = true;
    if (isNew) {
        // Assign slot index for IC offset access
        uint32_t slot = static_cast<uint32_t>(propertySlots_.size());
        propertySlots_.push_back(key);
        slotIndex_[key] = slot;
        shapeId_ = nextShapeId_++;
    }
    return true;
}

// Indices far beyond the current end (sparse arrays such as a[4e9], and the
// well-known symbol IDs 0xFFFF00xx) go to keyed storage: growing the dense
// array to them would allocate up to 32 GB. get/has/delete by index already
// fall back to the keyed form.
static constexpr size_t kMaxDenseGap = size_t(1) << 16;

bool Object::set(uint32_t index, Value value) {
    if (!extensible_ && (index >= elements_.size() || elements_[index].isUndefined())) return false;
    if (index >= elements_.size()) {
        if (index - elements_.size() > kMaxDenseGap) {
            return set(std::to_string(index), value);
        }
        size_t oldSize = elements_.size();
        elements_.resize(index + 1, Value::undefined());
        if (hasKeyedIndices_) adoptKeyedIndices(oldSize);
    }
    elements_[index] = value;
    gcWrite(value);
    return true;
}

// Index keys stored by name (set beyond kMaxDenseGap, or as strings) that the
// dense storage now covers move into it: reads by index look there first, so
// webpack's module table (ids such as 92310 and 138480 added out of order)
// lost entries once a smaller id grew the array past them
void Object::adoptKeyedIndices(size_t from) {
    bool remaining = false;
    for (auto it = properties_.begin(); it != properties_.end();) {
        size_t index = canonicalIndexOf(it->first);
        if (index == SIZE_MAX) { ++it; continue; }
        if (index < from || index >= elements_.size() || descriptors_.count(it->first) ||
            it->second.isUndefined()) {
            remaining = true;
            ++it;
            continue;
        }
        elements_[index] = it->second;
        slotIndex_.erase(it->first);
        it = properties_.erase(it);
        shapeId_ = nextShapeId_++;
    }
    hasKeyedIndices_ = remaining;
}

bool Object::has(const std::string& key) const {
    if (properties_.find(key) != properties_.end()) {
        return true;
    }
    if (!elements_.empty()) {
        size_t index = canonicalIndexOf(key);
        if (index < elements_.size() && !elements_[index].isUndefined()) return true;
    }
    if (prototype_) {
        return prototype_->has(key);
    }
    return false;
}

bool Object::has(uint32_t index) const {
    if (index < elements_.size() && !elements_[index].isUndefined()) {
        return true;
    }
    if (has(std::to_string(index))) return true;
    // Elements of the prototype chain count too (`0 in Object.create([1])`)
    for (const Object* p = prototype_; p && p->objectType() != ObjectType::Proxy; p = p->prototype_) {
        if (index < p->elements_.size() && !p->elements_[index].isUndefined()) return true;
    }
    return false;
}

bool Object::hasOwnProperty(const std::string& key) const {
    if (properties_.find(key) != properties_.end()) return true;

    // A canonical array index ("0", "17"; not "01") names an element
    if (!key.empty() && key.size() <= 10 && (key.size() == 1 || key[0] != '0')) {
        uint64_t index = 0;
        for (char c : key) {
            if (c < '0' || c > '9') return false;
            index = index * 10 + static_cast<uint64_t>(c - '0');
        }
        return index < elements_.size() && !elements_[static_cast<size_t>(index)].isUndefined();
    }
    return false;
}

bool Object::deleteProperty(const std::string& key) {
    auto descIt = descriptors_.find(key);
    if (descIt != descriptors_.end()) {
        if (!descIt->second.isConfigurable()) {
            return false;
        }
        descriptors_.erase(descIt);
    }
    
    if (properties_.erase(key) > 0) {
        slotIndex_.erase(key);
        shapeId_ = nextShapeId_++;  // Shape transition on delete
        // The deleted key's slot stays behind; once stale slots outnumber
        // live ones, rebuild the list so delete/re-add churn cannot grow it
        if (propertySlots_.size() > 2 * properties_.size() + 8) {
            std::vector<std::string> live = orderedNamedKeys();
            propertySlots_ = std::move(live);
            slotIndex_.clear();
            for (uint32_t i = 0; i < propertySlots_.size(); i++) {
                slotIndex_[propertySlots_[i]] = i;
            }
        }
    }
    return true;
}

// Named keys in insertion order. A key that was deleted and added again
// counts at its newer slot.
std::vector<std::string> Object::orderedNamedKeys() const {
    std::vector<std::string> keys;
    keys.reserve(properties_.size());
    for (uint32_t i = 0; i < propertySlots_.size(); i++) {
        const std::string& key = propertySlots_[i];
        auto slot = slotIndex_.find(key);
        if (slot != slotIndex_.end() && slot->second == i && properties_.count(key)) {
            keys.push_back(key);
        }
    }
    return keys;
}

bool Object::deleteProperty(uint32_t index) {
    if (index < elements_.size()) {
        elements_[index] = Value::undefined();
        return true;
    }
    return deleteProperty(std::to_string(index));
}

bool Object::defineProperty(const std::string& key, const PropertyDescriptor& desc) {
    if (!extensible_ && properties_.find(key) == properties_.end()) {
        return false;
    }
    
    if (properties_.find(key) == properties_.end()) {
        uint32_t slot = static_cast<uint32_t>(propertySlots_.size());
        propertySlots_.push_back(key);
        slotIndex_[key] = slot;
        shapeId_ = nextShapeId_++;
    }
    descriptors_[key] = desc;
    properties_[key] = desc.value;
    gcWrite(desc.value);
    gcWrite(desc.getter);
    gcWrite(desc.setter);
    return true;
}

bool Object::lookupProperty(const std::string& key, Value& value,
                            const PropertyDescriptor*& accessor) const {
    const size_t index = canonicalIndexOf(key);
    for (const Object* o = this; o; o = o->prototype_) {
        if (!o->descriptors_.empty()) {
            auto desc = o->descriptors_.find(key);
            if (desc != o->descriptors_.end() && desc->second.isAccessorDescriptor()) {
                accessor = &desc->second;
                return true;
            }
        }
        auto prop = o->properties_.find(key);
        if (prop != o->properties_.end()) {
            value = prop->second;
            accessor = nullptr;
            return true;
        }
        if (index < o->elements_.size() && !o->elements_[index].isUndefined()) {
            value = o->elements_[index];
            accessor = nullptr;
            return true;
        }
    }
    return false;
}

std::optional<PropertyDescriptor> Object::getOwnPropertyDescriptor(const std::string& key) const {
    auto it = descriptors_.find(key);
    if (it != descriptors_.end()) {
        PropertyDescriptor desc = it->second;
        // A data property's value lives in properties_ (assignment updates
        // only that); the descriptor keeps the attributes
        if (!desc.isAccessorDescriptor()) {
            auto current = properties_.find(key);
            if (current != properties_.end()) desc.value = current->second;
        }
        return desc;
    }
    
    auto propIt = properties_.find(key);
    if (propIt != properties_.end()) {
        PropertyDescriptor desc;
        desc.value = propIt->second;
        desc.attributes = PropertyAttribute::Default;
        return desc;
    }
    
    return std::nullopt;
}

// Symbol-keyed and class-private (#name) properties share the string key
// space under reserved "@@" prefixes; they are never property names
static bool isInternalPropertyKey(const std::string& key) {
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

std::vector<uint32_t> Object::ownSymbolKeys() const {
    std::vector<uint32_t> symbols;
    if (objectType_ == ObjectType::Proxy) return symbols;
    static const std::string prefix = "@@symbol:";
    for (const std::string& key : orderedNamedKeys()) {
        if (key.compare(0, prefix.size(), prefix) != 0) continue;
        char* end = nullptr;
        unsigned long id = std::strtoul(key.c_str() + prefix.size(), &end, 10);
        if (end && *end == '\0') symbols.push_back(static_cast<uint32_t>(id));
    }
    return symbols;
}

void Object::makeOwnPropertiesNonEnumerable() {
    for (const std::string& key : orderedNamedKeys()) {
        if (isInternalPropertyKey(key)) continue;
        auto it = descriptors_.find(key);
        if (it != descriptors_.end()) {
            it->second.attributes = it->second.attributes & ~PropertyAttribute::Enumerable;
            continue;
        }
        auto value = properties_.find(key);
        if (value == properties_.end()) continue;
        PropertyDescriptor desc;
        desc.value = value->second;
        desc.attributes = PropertyAttribute::Writable | PropertyAttribute::Configurable;
        descriptors_[key] = desc;
    }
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
    for (size_t i = 0; i < elements_.size(); i++) {
        if (!elements_[i].isUndefined()) {
            result.push_back(std::to_string(i));
        }
    }

    // Named properties, in insertion order; symbol and private keys are not string keys
    for (auto& key : orderedNamedKeys()) {
        if (isInternalPropertyKey(key)) continue;
        if (enumerableOnly) {
            auto descIt = descriptors_.find(key);
            if (descIt != descriptors_.end() && !descIt->second.isEnumerable()) continue;
        }
        result.push_back(std::move(key));
    }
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
    tracer.mapValues(properties_);
    for (const auto& [_, desc] : descriptors_) {
        tracer.value(desc.value);
        tracer.value(desc.getter);
        tracer.value(desc.setter);
    }
    tracer.values(elements_);
    tracer.mapValues(internalSlots_);
}

void Object::markGC() {
    if (gcMarked_) return;
    gcMarked_ = true;
    
    // Mark prototype
    if (prototype_) {
        prototype_->markGC();
    }
    
    // Mark properties
    for (const auto& [_, value] : properties_) {
        if (value.isObject()) {
            value.asObject()->markGC();
        }
    }
    
    // Mark elements
    for (const auto& value : elements_) {
        if (value.isObject()) {
            value.asObject()->markGC();
        }
    }
}

Value Object::internalSlot(const std::string& name) const {
    auto it = internalSlots_.find(name);
    if (it != internalSlots_.end()) {
        return it->second;
    }
    return Value::undefined();
}

void Object::setInternalSlot(const std::string& name, Value value) {
    internalSlots_[name] = value;
    gcWrite(value);
}

int32_t Object::findPropertySlot(const std::string& key) const {
    auto it = slotIndex_.find(key);
    if (it != slotIndex_.end()) {
        return static_cast<int32_t>(it->second);
    }
    return -1;
}

Value Object::getPropertyBySlot(uint32_t slot) const {
    if (slot < propertySlots_.size()) {
        const std::string& key = propertySlots_[slot];
        auto it = properties_.find(key);
        if (it != properties_.end()) {
            return it->second;
        }
    }
    return Value::undefined();
}

void Object::setPropertyBySlot(uint32_t slot, Value value) {
    if (slot < propertySlots_.size()) {
        const std::string& key = propertySlots_[slot];
        properties_[key] = value;
        gcWrite(value);
    }
}

// =============================================================================
// String
// =============================================================================

// Shared String prototype that gets attached to all String instances
static Object* getStringPrototype() {
    static GCRoot<Object> stringProto;  // a root: only this static holds it
    if (!stringProto) {
        stringProto = new Object();
        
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
    return stringProto;
}

String::String(std::string value)
    : Object(ObjectType::String)
    , value_(std::move(value))
{
    setPrototype(getStringPrototype());
}


String::String(const String* left, const String* right)
    : Object(ObjectType::String)
    , left_(left)
    , right_(right)
    , ropeBytes_(left->byteLength() + right->byteLength())
{
    setPrototype(getStringPrototype());
    ascii_ = left->isAscii() && right->isAscii() ? 1 : 0;
    ropeEdges_ = static_cast<int8_t>((right->endsWithLeadSurrogate() ? 1 : 0) |
                                     (left->startsWithTrailSurrogate() ? 2 : 0));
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
    if (left_) return (ropeEdges_ & 1) != 0;
    if (value_.size() < 3) return false;
    const auto* x = reinterpret_cast<const unsigned char*>(value_.data() + value_.size() - 3);
    return x[0] == 0xED && (x[1] & 0xF0) == 0xA0;
}

bool String::startsWithTrailSurrogate() const {
    if (left_) return (ropeEdges_ & 2) != 0;
    if (value_.size() < 3) return false;
    const auto* y = reinterpret_cast<const unsigned char*>(value_.data());
    return y[0] == 0xED && (y[1] & 0xF0) == 0xB0;
}

// Builds the text of a rope, leaves left to right, with an explicit stack:
// `s += x` in a loop makes ropes hundreds of thousands of nodes deep
void String::flatten() const {
    std::string text;
    text.reserve(ropeBytes_);
    std::vector<const String*> pending;
    pending.push_back(right_);
    pending.push_back(left_);
    while (!pending.empty()) {
        const String* node = pending.back();
        pending.pop_back();
        if (node->left_) {
            pending.push_back(node->right_);
            pending.push_back(node->left_);
        } else {
            text += node->value_;
        }
    }
    value_ = std::move(text);
    left_ = nullptr;
    right_ = nullptr;
}

bool String::asciiText(const std::string& text) {
    return Utf16::isAscii(text);
}

const std::u16string& String::utf16() const {
    if (!utf16_) utf16_ = std::make_unique<std::u16string>(Utf16::toUtf16(value()));
    return *utf16_;
}

std::string String::substringUnits(size_t from, size_t to) const {
    const size_t size = length();
    if (to > size) to = size;
    if (from >= to) return std::string();
    if (isAscii()) return value().substr(from, to - from);
    return Utf16::fromUtf16(utf16().data() + from, to - from);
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
    return collectable(new String(substringUnits(start, end)));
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

// An array stores no prototype link: the VM resolves it to the running VM's
// Array.prototype (VM::prototypeOf), so each VM has its own and
// Array.prototype.x = ... reaches every array of that VM.

Array::Array()
    : Object(ObjectType::Array)
{
}

Array::Array(size_t length)
    : Object(ObjectType::Array)
{
    elements_.resize(length, Value::undefined());
}

Array::Array(std::vector<Value> elements)
    : Object(ObjectType::Array)
{
    // Assign to the base class elements_
    Object::elements_ = std::move(elements);
    for (const Value& v : Object::elements_) gcWrite(v);  // a by-value Array
}

void Array::push(Value value) {
    elements_.push_back(value);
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
    gcWrite(value);
}

Value Array::shift() {
    if (elements_.empty()) {
        return Value::undefined();
    }
    Value val = elements_.front();
    elements_.erase(elements_.begin());
    return val;
}

Value Array::at(size_t index) const {
    if (index < elements_.size()) {
        return elements_[index];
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
        if (index - elements_.size() > kMaxDenseGap) {
            Object::set(std::to_string(index), value);
            return;
        }
        elements_.resize(index + 1, Value::undefined());
    }
    elements_[index] = value;
    gcWrite(value);
}

void Array::setLength(size_t len) {
    const size_t old = elements_.size();
    elements_.resize(len, Value::undefined());
    if (holes_.size() > len) holes_.resize(len);
    if (len > old) markHoles(old, len);  // a.length = n adds empty slots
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
// WeakReference (ES2021)
// =============================================================================

WeakReference::WeakReference(Object* target)
    : Object(ObjectType::WeakRef)
    , target_(target)
{
}

Value WeakReference::deref() const {
    if (target_ != nullptr) {
        return Value::object(target_);
    }
    return Value::undefined();
}

// =============================================================================
// FinalizationRegistry (ES2021)
// =============================================================================

FinalizationRegistry::FinalizationRegistry(CleanupCallback callback)
    : Object(ObjectType::FinalizationRegistry)
    , callback_(callback)
{
}

void FinalizationRegistry::registerTarget(Object* target, Value heldValue, Value unregisterToken) {
    Registration reg;
    reg.target = target;
    reg.heldValue = heldValue;
    reg.unregisterToken = unregisterToken;
    reg.collected = false;
    registrations_.push_back(reg);
    gcWrite(reg.heldValue);
    gcWrite(target);  // weak: for the minor weak step
    gcWrite(reg.unregisterToken);
}

bool FinalizationRegistry::unregister(Value token) {
    if (token.isUndefined()) {
        return false;
    }
    
    bool found = false;
    auto it = registrations_.begin();
    while (it != registrations_.end()) {
        if (it->unregisterToken.strictEquals(token)) {
            it = registrations_.erase(it);
            found = true;
        } else {
            ++it;
        }
    }
    return found;
}

void FinalizationRegistry::cleanupSome() {
    for (auto& reg : registrations_) {
        if (reg.collected && callback_) {
            callback_(reg.heldValue);
        }
    }
    
    // Remove collected registrations
    registrations_.erase(
        std::remove_if(registrations_.begin(), registrations_.end(),
            [](const Registration& r) { return r.collected; }),
        registrations_.end());
}

void FinalizationRegistry::sweepWeak(const WeakSweep& weak) {
    for (auto& reg : registrations_) {
        if (reg.target && !weak.isLive(reg.target)) {
            reg.collected = true;
            reg.target = nullptr;
        }
        if (reg.unregisterToken.isObject() && !weak.isLive(reg.unregisterToken)) {
            reg.unregisterToken = Value::undefined();
        }
    }
}

void FinalizationRegistry::notifyCollected(Object* target) {
    for (auto& reg : registrations_) {
        if (reg.target == target) {
            reg.collected = true;
            reg.target = nullptr;
        }
    }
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
