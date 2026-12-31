// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file worker_bindings.cpp
 * @brief Dedicated workers (HTML §10.2): Worker, the worker global scope and
 *        structured clone between realms
 *
 * Page side: Worker is a script class over three natives
 * (__zepraWorkerCreate/Post/Terminate). Worker side: a VM of its own whose
 * global object is the worker's `self`, set up from natives (postMessage,
 * close, importScripts, timers, console, fetch) and scripts (events, fetch's
 * classes, XMLHttpRequest, the page's TextEncoder/Blob/URL shims).
 *
 * The page's event loop drives everything: a page timer calls pump(), which
 * starts workers whose script arrived, runs their due timers, network
 * callbacks and posted tasks, delivers the page's messages to them, and
 * delivers their messages and errors to the page. See worker_bindings.hpp
 * for why the worker VMs run on the page's thread.
 */

#include "scripting/worker_bindings.hpp"
#include "scripting/clone_codec.hpp"
#include "scripting/main_thread_wake.hpp"
#include "scripting/console_format.hpp"
#include "scripting/message_ports.hpp"
#include "scripting/page_url.hpp"
#include "scripting/platform_apis_realm.hpp"
#include "scripting/websocket_bindings.hpp"
#include "scripting/request_body.hpp"
#include "scripting/web_api_scripts.hpp"
#include "scripting/webcrypto_bindings.hpp"

#include "builtins/boolean.hpp"
#include "builtins/data_view.hpp"
#include "builtins/date.hpp"
#include "builtins/map.hpp"
#include "builtins/number.hpp"
#include "builtins/regexp.hpp"
#include "builtins/set.hpp"
#include "builtins/typed_array.hpp"
#include "bytecode/bytecode_generator.hpp"
#include "frontend/ast.hpp"
#include "frontend/parser.hpp"
#include "frontend/regexp_syntax.hpp"
#include "frontend/source_code.hpp"
#include "heap/heap.hpp"
#include "runtime/async/promise.hpp"
#include "runtime/builtins_api/bigint_object.hpp"
#include "runtime/execution/Sandbox.h"
#include "runtime/execution/context.hpp"
#include "runtime/execution/global_object.hpp"
#include "runtime/execution/js_error.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"

#include <algorithm>
#include <thread>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <iostream>
#include <map>
#include <strings.h>
#include <mutex>
#include <random>
#include <unordered_map>

namespace Zepra::WebCore {

extern const char* const kPlatformShims;   // script_context.cpp

using namespace Zepra::Runtime;
namespace B = Zepra::Builtins;

namespace {

constexpr int kSyncFetchTimeoutMs = 20000;
constexpr auto kPumpBudget = std::chrono::milliseconds(8);

double nowMs() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

Value str(const std::string& text) { return Value::string(Zepra::Runtime::collectable(new String(text))); }

bool isFunction(const Value& value) { return value.isObject() && value.asObject()->isFunction(); }

void defineMethod(Object* target, const char* name, size_t arity, NativeFn fn) {
    PropertyDescriptor desc;
    desc.value = Value::object(createNativeFunction(name, std::move(fn), arity));
    desc.attributes = PropertyAttribute::Writable | PropertyAttribute::Configurable;
    target->defineProperty(name, desc);
}

/// `prototype` of the global constructor `name` in `vm`'s realm (Object.prototype when missing)
Object* realmPrototype(VM* vm, const char* name) {
    Value ctor = vm->getGlobal(name);
    if (ctor.isObject()) {
        Value proto = ctor.asObject()->get("prototype");
        if (proto.isObject()) return proto.asObject();
    }
    return vm->intrinsic(VM::Intrinsic::Object);
}

/// Throws a DOMException (the realm's own, else an Error with that name)
[[noreturn]] void throwDomException(VM* vm, const std::string& name, const std::string& message) {
    throw ThrownException(vm->newDomException(name, message));
}

// Each worker task runs under the same limits as a page task
class WorkerRunGuard {
public:
    explicit WorkerRunGuard(VM* vm) : vm_(vm), monitor_(limits()) {
        previous_ = vm_->resourceMonitor();
        vm_->setSandbox(&monitor_);
    }
    ~WorkerRunGuard() { vm_->setSandbox(previous_); }
    WorkerRunGuard(const WorkerRunGuard&) = delete;
    WorkerRunGuard& operator=(const WorkerRunGuard&) = delete;

private:
    static ExecutionLimits limits() {
        ExecutionLimits l;
        l.maxExecutionTime = std::chrono::seconds(10);
        l.maxMemoryGrowthBytes = size_t(1024) * 1024 * 1024;
        l.maxHeapBytes = SIZE_MAX;
        return l;
    }
    VM* vm_;
    ResourceMonitor monitor_;
    ResourceMonitor* previous_ = nullptr;
};

// ============================================================================
// Structured clone (HTML §2.7): StructuredSerialize in the sender's realm
// into a realm-free record, StructuredDeserialize in the receiver's
// ============================================================================

struct DataCloneFailure {
    std::string what;
};
constexpr const char* kTooLarge = "Data cloned is too large.";

class Serializer {
public:
    /// `transferred`: objects moved, not copied; the receiver puts its own in
    /// their place. With `limits`, a value over them fails before it is copied.
    Serializer(VM* vm, const std::vector<Object*>& transferred, const CloneLimits* limits) : vm_(vm), limits_(limits) {
        for (size_t i = 0; i < transferred.size(); ++i) transferred_.emplace(transferred[i], i);
    }

    Serialized run(const Value& value) {
        write(value, 0);
        return std::move(out_);
    }

private:
    /// Counts bytes the record will have encoded, before they are copied. Never
    /// too many: encodeClone() decides, this only spares the memory.
    void charge(uint64_t bytes) {
        if (!limits_) return;
        charged_ += bytes;
        if (charged_ > limits_->maxBytes) throw DataCloneFailure{kTooLarge};
    }
    void chargeBigInt(const BigInt& value) {
        if (!limits_) return;
        const uint64_t digits = static_cast<uint64_t>(value.bitLength()) * 30102 / 100000;   // log10(2)
        bigIntWork_ += digits * digits;
        if (bigIntWork_ > kMaxBigIntWork) throw DataCloneFailure{kTooLarge};
    }
    uint32_t add(SNode node) {
        if (limits_ && out_.nodes.size() >= limits_->maxNodes) throw DataCloneFailure{kTooLarge};
        charge(1);
        out_.nodes.push_back(std::move(node));
        return static_cast<uint32_t>(out_.nodes.size() - 1);
    }
    uint32_t reserve(SNode::Kind kind, Object* source) {
        SNode node;
        node.kind = kind;
        uint32_t index = add(std::move(node));
        memory_[source] = index;
        return index;
    }
    void addItem(uint32_t node, uint32_t item) {
        charge(4);
        out_.nodes[node].items.push_back(item);
    }
    void addProperties(uint32_t node, Object* source, const std::vector<std::string>& keys, int depth) {
        if (limits_) {
            props_ += keys.size();
            if (props_ > limits_->maxNodes) throw DataCloneFailure{kTooLarge};
        }
        for (const std::string& key : keys) {
            charge(8 + key.size());
            const uint32_t item = write(read(source, key), depth + 1);
            out_.nodes[node].props.emplace_back(key, item);
        }
    }
    Value read(Object* object, const std::string& key) { return vm_->getMember(Value::object(object), key); }

    /// A view must lie inside the bytes that are, or will be, in the record
    /// (HTML, StructuredSerializeInternal). It may not: the buffer was detached or made
    /// smaller, maybe by a getter that ran meanwhile.
    void checkInside(const B::ArrayBufferObject* buffer, size_t offset, size_t byteLength) const {
        size_t available = buffer->byteLength();
        if (auto seen = memory_.find(const_cast<B::ArrayBufferObject*>(buffer)); seen != memory_.end()) {
            const SNode& n = out_.nodes[seen->second];
            if (n.kind == SNode::Kind::ArrayBuffer) available = n.bytes->size();
        }
        if (offset > available || byteLength > available - offset) {
            throw DataCloneFailure{"An ArrayBuffer view that is out of bounds could not be cloned."};
        }
    }

    /// File.lastModified as a File can have it (`new File` takes any number)
    static uint64_t fileTime(double time) {
        if (!(time > 0) || std::isinf(time)) return 0;
        return time >= static_cast<double>(kMaxLastModified) ? kMaxLastModified : static_cast<uint64_t>(time);
    }

    std::string constructorName(Object* object) {
        Value ctor;
        try {
            ctor = read(object, "constructor");
        } catch (...) {
            return "";
        }
        if (!ctor.isObject()) return "";
        if (auto* fn = dynamic_cast<Function*>(ctor.asObject())) {
            if (!fn->name().empty()) return fn->name();
        }
        Value name;
        try {
            name = vm_->getMember(ctor, "name");
        } catch (...) {
            return "";
        }
        return name.isString() ? name.toString() : "";
    }

    /// Whether it is this realm's DOMException (which is written in script too)
    bool isDomException(Object* object) const {
        if (!vm_->domException()) return false;
        const Value proto = vm_->domException()->get("prototype");
        for (Object* p = object->prototype(); p && proto.isObject(); p = p->prototype()) if (p == proto.asObject()) return true;
        return false;
    }

    uint32_t write(const Value& value, int depth) {
        if (depth > static_cast<int>(kMaxCloneDepth)) throw JSError("RangeError", "Maximum call stack size exceeded");
        SNode node;
        if (value.isUndefined()) return add(node);
        if (value.isNull()) { node.kind = SNode::Kind::Null; return add(node); }
        if (value.isBoolean()) { node.kind = SNode::Kind::Boolean; node.boolean = value.asBoolean(); return add(node); }
        if (value.isNumber()) { node.kind = SNode::Kind::Number; node.number = value.asNumber(); return add(node); }
        if (value.isString()) {
            const std::string& text = value.asString()->value();
            charge(4 + text.size());
            node.kind = SNode::Kind::String;
            node.text = text;
            return add(std::move(node));
        }
        if (value.isSymbol()) throw DataCloneFailure{"Symbol() could not be cloned."};
        if (value.isBigInt()) {
            chargeBigInt(value.asBigInt()->value());
            node.kind = SNode::Kind::BigInt;
            node.text = value.toString();
            charge(4 + node.text.size());
            return add(std::move(node));
        }
        if (!value.isObject()) return add(node);

        Object* source = value.asObject();
        auto seen = memory_.find(source);
        if (seen != memory_.end()) return seen->second;

        if (auto moved = transferred_.find(source); moved != transferred_.end()) {
            const uint32_t i = reserve(SNode::Kind::Transferred, source);
            out_.nodes[i].length = moved->second;
            return i;
        }
        if (source->isFunction()) {
            throw DataCloneFailure{static_cast<Function*>(source)->name().empty()
                                       ? std::string("function () { [native code] } could not be cloned.")
                                       : "function " + static_cast<Function*>(source)->name() + "() could not be cloned."};
        }
        if (source->objectType() == ObjectType::Proxy) throw DataCloneFailure{"#<Object> could not be cloned."};
        if (isMessagePort(source)) throw DataCloneFailure{"A MessagePort could not be cloned because it was not transferred."};

        if (auto* box = dynamic_cast<B::NumberObject*>(source)) {
            uint32_t i = reserve(SNode::Kind::NumberBox, source);
            out_.nodes[i].number = box->valueOf();
            return i;
        }
        if (auto* box = dynamic_cast<B::BooleanObject*>(source)) {
            uint32_t i = reserve(SNode::Kind::BooleanBox, source);
            out_.nodes[i].boolean = box->valueOf();
            return i;
        }
        if (auto* box = dynamic_cast<String*>(source)) {
            charge(4 + box->value().size());
            uint32_t i = reserve(SNode::Kind::StringBox, source);
            out_.nodes[i].text = box->value();
            return i;
        }
        if (auto* date = dynamic_cast<B::DateObject*>(source)) {
            uint32_t i = reserve(SNode::Kind::Date, source);
            out_.nodes[i].number = date->getTime();
            return i;
        }
        if (auto* regexp = dynamic_cast<B::RegExpObject*>(source)) {
            uint32_t i = reserve(SNode::Kind::RegExp, source);
            out_.nodes[i].text = regexp->pattern();
            out_.nodes[i].text2 = regexp->flags();
            return i;
        }
        if (auto* buffer = dynamic_cast<B::ArrayBufferObject*>(source)) {
            charge(4 + uint64_t(buffer->byteLength()));
            uint32_t i = reserve(SNode::Kind::ArrayBuffer, source);
            out_.nodes[i].bytes = std::make_shared<std::vector<uint8_t>>(buffer->data(), buffer->data() + buffer->byteLength());
            return i;
        }
        if (auto* view = dynamic_cast<B::TypedArrayObject*>(source)) {
            checkInside(view->buffer(), view->byteOffset(), view->byteLength());
            uint32_t i = reserve(SNode::Kind::TypedArray, source);
            uint32_t buffer = write(Value::object(view->buffer()), depth + 1);
            SNode& n = out_.nodes[i];
            n.items.push_back(buffer);
            n.subtype = static_cast<uint8_t>(view->type());
            n.offset = view->byteOffset();
            n.length = view->length();
            return i;
        }
        if (auto* view = dynamic_cast<B::DataViewObject*>(source)) {
            checkInside(view->buffer(), view->byteOffset(), view->byteLength());
            uint32_t i = reserve(SNode::Kind::DataView, source);
            uint32_t buffer = write(Value::object(view->buffer()), depth + 1);
            SNode& n = out_.nodes[i];
            n.items.push_back(buffer);
            n.offset = view->byteOffset();
            n.length = view->byteLength();
            return i;
        }
        if (const bool dom = isDomException(source); dom || source->objectType() == ObjectType::Error) {
            uint32_t i = reserve(SNode::Kind::Error, source);
            out_.nodes[i].subtype = dom ? 1 : 0;
            Value name = read(source, "name"), message = read(source, "message"), stack = read(source, "stack");
            SNode& n = out_.nodes[i];
            n.text = name.isUndefined() ? "Error" : name.toString();
            n.text2 = message.isUndefined() ? "" : message.toString();
            if (stack.isString()) n.text3 = stack.toString();
            charge(uint64_t(n.text.size()) + n.text2.size() + n.text3.size());
            return i;
        }
        if (source->isArray()) {
            uint32_t i = reserve(SNode::Kind::Array, source);
            const size_t length = source->length();
            auto* dense = dynamic_cast<Array*>(source);
            // A sparse array (a[4e9] = 1) goes as its length and its keys. So
            // does one with elements kept by name: accessors, which look like
            // holes among the others.
            const bool sparse = dense && (length > dense->elements().size() || dense->hasKeyedIndices());
            if (sparse) out_.nodes[i].length = length;
            for (size_t k = 0; !sparse && k < length; ++k) {
                // A hole is not an own property, so it is not copied: the
                // clone has a hole there too. (A getter may have shortened the array)
                if (dense && (k >= dense->elements().size() || dense->isHole(k))) {
                    addItem(i, kHoleItem);
                    continue;
                }
                addItem(i, write(source->get(static_cast<uint32_t>(k)), depth + 1));
            }
            std::vector<std::string> keys = source->keys();
            // The elements were written as the items
            if (!sparse) {
                keys.erase(std::remove_if(keys.begin(), keys.end(), [](const std::string& key) {
                    return arrayIndexOf(key) != UINT32_MAX;
                }), keys.end());
            }
            addProperties(i, source, keys, depth);
            return i;
        }
        if (auto* map = dynamic_cast<B::MapObject*>(source)) {
            uint32_t i = reserve(SNode::Kind::Map, source);
            for (const auto& entry : map->entries()) {
                uint32_t k = write(entry.first, depth + 1);
                uint32_t v = write(entry.second, depth + 1);
                addItem(i, k);
                addItem(i, v);
            }
            return i;
        }
        if (auto* set = dynamic_cast<B::SetObject*>(source)) {
            uint32_t i = reserve(SNode::Kind::Set, source);
            for (const Value& element : set->values()) {
                addItem(i, write(element, depth + 1));
            }
            return i;
        }
        if (source->objectType() == ObjectType::Ordinary) {
            // Blob and File are script objects (script_context.cpp's shims)
            std::string blobBytes;
            if (readBlobBytes(source, blobBytes)) {
                std::string ctor = constructorName(source);
                if (ctor == "Blob" || ctor == "File") {
                    charge(4 + uint64_t(blobBytes.size()));
                    uint32_t i = reserve(SNode::Kind::Blob, source);
                    SNode& n = out_.nodes[i];
                    n.text = std::move(blobBytes);
                    n.text2 = source->get("type").isString() ? source->get("type").toString() : "";
                    n.isFile = ctor == "File";
                    if (n.isFile) {
                        n.text3 = source->get("name").toString();
                        n.offset = fileTime(source->get("lastModified").toNumber());
                    }
                    return i;
                }
            }
            uint32_t i = reserve(SNode::Kind::Object, source);
            addProperties(i, source, source->keys(), depth);
            return i;
        }
        throw DataCloneFailure{"#<" + (constructorName(source).empty() ? std::string("Object") : constructorName(source)) +
                               "> could not be cloned."};
    }

    VM* vm_;
    const CloneLimits* limits_;
    uint64_t charged_ = 0, bigIntWork_ = 0;
    size_t props_ = 0;
    Serialized out_;
    std::unordered_map<Object*, uint32_t> memory_;
    std::unordered_map<Object*, size_t> transferred_;
};

static_assert(kCloneElementTypes == B::kTypedArrayTypeCount);

/// Makes the value again. What comes as bytes was checked by decodeClone();
/// this trusts no record either, so that one mistake there is not enough: a
/// wrong one gives an undefined or an exception, never a wild read.
class Deserializer {
public:
    Deserializer(VM* vm, const Serialized& data, std::vector<Value> received = {})
        : vm_(vm), data_(data), received_(std::move(received)), built_(data.nodes.size()), done_(data.nodes.size(), 0) {}

    Value run() { return data_.nodes.empty() ? Value::undefined() : read(0, 0); }

private:
    Value remember(uint32_t index, Object* object) {
        built_[index] = Value::object(object);
        done_[index] = 1;
        return built_[index];
    }

    /// The buffer of a view with `n.length` elements of `size` bytes, or null when the view is not inside it
    B::ArrayBufferObject* bufferOf(const SNode& n, size_t size, size_t depth) {
        const Value value = n.items.empty() ? Value::undefined() : read(n.items[0], depth + 1);
        auto* buffer = value.isObject() ? dynamic_cast<B::ArrayBufferObject*>(value.asObject()) : nullptr;
        if (!buffer || n.offset % size != 0 || n.offset > buffer->byteLength()) return nullptr;
        return n.length <= (buffer->byteLength() - n.offset) / size ? buffer : nullptr;
    }

    Value read(uint32_t index, size_t depth) {
        if (index >= data_.nodes.size()) throw JSError("RangeError", "The message is not readable");
        if (done_[index]) return built_[index];
        if (depth > kMaxCloneDepth) throw JSError("RangeError", "Maximum call stack size exceeded");
        const SNode& n = data_.nodes[index];
        using K = SNode::Kind;
        switch (n.kind) {
        case K::Undefined: return Value::undefined();
        case K::Transferred: return n.length < received_.size() ? received_[static_cast<size_t>(n.length)] : Value::undefined();
        case K::Null: return Value::null();
        case K::Boolean: return Value::boolean(n.boolean);
        case K::Number: return Value::number(n.number);
        case K::String: return str(n.text);
        case K::BigInt: {
            // (not the global BigInt, which the page may have replaced)
            BigInt big;
            if (!BigInt::parse(n.text, big)) throw JSError("SyntaxError", "The message is not readable");
            return Value::bigint(collectable(new BigIntObject(std::move(big))));
        }
        case K::NumberBox: {
            auto* box = new B::NumberObject(n.number);
            box->setPrototype(realmPrototype(vm_, "Number"));
            return remember(index, box);
        }
        case K::BooleanBox: {
            auto* box = new B::BooleanObject(n.boolean);
            box->setPrototype(realmPrototype(vm_, "Boolean"));
            return remember(index, box);
        }
        case K::StringBox: {
            auto* box = new String(n.text);
            box->setPrototype(realmPrototype(vm_, "String"));
            return remember(index, box);
        }
        case K::Date: {
            auto* date = new B::DateObject(n.number);
            date->setPrototype(realmPrototype(vm_, "Date"));
            return remember(index, date);
        }
        case K::RegExp: {
            // The engine compiles only what the syntax check accepts
            const std::string invalid = Frontend::regExpSyntaxError(n.text, n.text2);
            if (!invalid.empty()) throw JSError("SyntaxError", invalid);
            auto* regexp = new B::RegExpObject(n.text, n.text2);
            regexp->setPrototype(realmPrototype(vm_, "RegExp"));
            return remember(index, regexp);
        }
        case K::ArrayBuffer: {
            auto* buffer = new B::ArrayBufferObject(n.bytes ? n.bytes->size() : 0);
            if (n.bytes && !n.bytes->empty()) std::memcpy(buffer->data(), n.bytes->data(), n.bytes->size());
            buffer->setPrototype(realmPrototype(vm_, "ArrayBuffer"));
            return remember(index, buffer);
        }
        case K::TypedArray: {
            if (n.subtype >= B::kTypedArrayTypeCount) return Value::undefined();
            const auto type = static_cast<B::TypedArrayType>(n.subtype);
            auto* buffer = bufferOf(n, B::bytesPerElement(type), depth);
            if (!buffer) return Value::undefined();
            auto* view = new B::TypedArrayObject(buffer, type, static_cast<size_t>(n.offset), static_cast<size_t>(n.length));
            view->setPrototype(realmPrototype(vm_, B::typedArrayName(type)));
            return remember(index, view);
        }
        case K::DataView: {
            auto* buffer = bufferOf(n, 1, depth);
            if (!buffer) return Value::undefined();
            auto* view = new B::DataViewObject(buffer, static_cast<size_t>(n.offset), static_cast<size_t>(n.length));
            view->setPrototype(realmPrototype(vm_, "DataView"));
            return remember(index, view);
        }
        case K::Error: {
            if (n.subtype && vm_->domException()) {
                const Value made = vm_->newDomException(n.text, n.text2);
                if (made.isObject()) {
                    if (!n.text3.empty()) made.asObject()->set("stack", str(n.text3));
                    return remember(index, made.asObject());
                }
            }
            static const char* standard[] = {"Error", "EvalError", "RangeError", "ReferenceError",
                                             "SyntaxError", "TypeError", "URIError"};
            bool known = false;
            for (const char* candidate : standard) known = known || n.text == candidate;
            Value error = vm_->newError(known ? n.text : "Error", n.text2);
            if (!error.isObject()) return error;
            Object* copy = error.asObject();
            if (!known) copy->set("name", str(n.text));
            if (!n.text3.empty()) {
                PropertyDescriptor desc;
                desc.value = str(n.text3);
                desc.attributes = PropertyAttribute::Writable | PropertyAttribute::Configurable;
                copy->defineProperty("stack", desc);
            }
            return remember(index, copy);
        }
        case K::Blob: {
            auto* blob = new Object();
            blob->setPrototype(realmPrototype(vm_, n.isFile ? "File" : "Blob"));
            remember(index, blob);
            setBlobBytes(vm_, blob, n.text, n.text2);
            if (n.isFile) {
                blob->set("name", str(n.text3));
                blob->set("lastModified", Value::number(static_cast<double>(n.offset)));
            }
            return built_[index];
        }
        case K::Array: {
            auto* array = new Array();
            remember(index, array);
            // A sparse one: its elements are among the props. Neither its length
            // nor their places take storage, whatever the numbers say.
            if (n.length) array->growSparse(static_cast<size_t>(std::min<uint64_t>(n.length, UINT32_MAX)));
            for (size_t k = 0; k < n.items.size(); ++k) {
                if (n.items[k] == kHoleItem) {
                    array->push(Value::undefined());
                    array->markHoles(k, k + 1);
                } else {
                    array->push(read(n.items[k], depth + 1));
                }
            }
            for (const auto& [key, item] : n.props) {
                const Value value = read(item, depth + 1);
                if (const uint32_t at = arrayIndexOf(key); at != UINT32_MAX) array->setSparse(at, value);
                else static_cast<Object*>(array)->set(key, value);
            }
            return built_[index];
        }
        case K::Map: {
            auto* map = new B::MapObject();
            map->setPrototype(realmPrototype(vm_, "Map"));
            remember(index, map);
            for (size_t i = 0; i + 1 < n.items.size(); i += 2) {
                const Value key = read(n.items[i], depth + 1);   // before the value: that is their order
                map->set(key, read(n.items[i + 1], depth + 1));
            }
            return built_[index];
        }
        case K::Set: {
            auto* set = new B::SetObject();
            set->setPrototype(realmPrototype(vm_, "Set"));
            remember(index, set);
            for (uint32_t item : n.items) set->add(read(item, depth + 1));
            return built_[index];
        }
        case K::Object: {
            auto* object = new Object();
            object->setPrototype(vm_->intrinsic(VM::Intrinsic::Object));
            remember(index, object);
            for (const auto& [key, item] : n.props) object->set(key, read(item, depth + 1));
            return built_[index];
        }
        }
        return Value::undefined();
    }

    CellHeap::Hold hold_;   // built_ is no root, and making an error runs script
    VM* vm_;
    const Serialized& data_;
    const std::vector<Value> received_;
    std::vector<Value> built_;
    std::vector<char> done_;
};

// ============================================================================
// URLs and sources
// ============================================================================

bool startsWith(const std::string& text, const char* prefix) {
    return text.compare(0, std::strlen(prefix), prefix) == 0;
}

std::string stripFragment(const std::string& url) {
    size_t hash = url.find('#');
    return hash == std::string::npos ? url : url.substr(0, hash);
}

int hexValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/// The body of a data: URL (base64 or percent-encoded); false when malformed
bool decodeDataUrl(const std::string& url, std::string& body, std::string& mediaType) {
    size_t comma = url.find(',');
    if (!startsWith(url, "data:") || comma == std::string::npos) return false;
    std::string meta = url.substr(5, comma - 5);
    std::string data = stripFragment(url.substr(comma + 1));
    bool base64 = false;
    if (meta.size() >= 7) {
        std::string tail = meta.substr(meta.size() - 7);
        std::transform(tail.begin(), tail.end(), tail.begin(), ::tolower);
        if (tail == ";base64") {
            base64 = true;
            meta.resize(meta.size() - 7);
        }
    }
    mediaType = meta.empty() ? "text/plain;charset=US-ASCII" : meta;
    std::string decoded;
    for (size_t i = 0; i < data.size(); ++i) {
        if (data[i] == '%' && i + 2 < data.size() && hexValue(data[i + 1]) >= 0 && hexValue(data[i + 2]) >= 0) {
            decoded += static_cast<char>(hexValue(data[i + 1]) * 16 + hexValue(data[i + 2]));
            i += 2;
        } else {
            decoded += data[i];
        }
    }
    if (!base64) {
        body = decoded;
        return true;
    }
    body.clear();
    uint32_t acc = 0;
    int bits = 0;
    for (char c : decoded) {
        int v;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '+' || c == '-') v = 62;
        else if (c == '/' || c == '_') v = 63;
        else if (c == '=' || std::isspace(static_cast<unsigned char>(c))) continue;
        else return false;
        acc = (acc << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            body += static_cast<char>((acc >> bits) & 0xFF);
        }
    }
    return true;
}

/// The bytes of the Blob a blob: URL names in `vm`'s registry (URL.createObjectURL)
bool readBlobUrl(VM* vm, const std::string& url, std::string& text, std::string& type) {
    if (!vm) return false;
    Value registry = vm->getGlobal("__zepraBlobRegistry");
    if (!registry.isObject()) return false;
    Value blob = registry.asObject()->get(stripFragment(url));
    if (!blob.isObject()) return false;
    if (!readBlobBytes(blob.asObject(), text)) return false;
    Value t = blob.asObject()->get("type");
    type = t.isString() ? t.toString() : "";
    return true;
}

/// Where a worker's relative URLs resolve: its own URL, or the page's for
/// blob: and data: workers (whose own URL cannot be a base)
std::string resolveAgainst(const std::string& base, const std::string& fallback, const std::string& reference) {
    if (startsWith(reference, "blob:") || startsWith(reference, "data:")) return reference;
    if (!startsWith(base, "blob:") && !startsWith(base, "data:")) {
        PageUrl url = PageUrl::resolve(base, reference);
        if (url.valid) return url.href();
    }
    PageUrl url = PageUrl::resolve(fallback, reference);
    return url.valid ? url.href() : "";
}

/// "file:line" of the top frame of an error's stack, when it has one
void stackTop(const std::string& stack, std::string& file, int& line, int& column) {
    size_t at = stack.find("    at ");
    while (at != std::string::npos) {
        size_t end = stack.find('\n', at);
        std::string frame = stack.substr(at, end == std::string::npos ? std::string::npos : end - at);
        size_t open = frame.rfind('(');
        std::string location = open == std::string::npos ? frame.substr(7) : frame.substr(open + 1);
        if (!location.empty() && location.back() == ')') location.pop_back();
        // file:line[:column], where the file has colons of its own (https://)
        size_t last = location.rfind(':');
        if (last != std::string::npos) {
            std::string tail = location.substr(last + 1);
            std::string head = location.substr(0, last);
            size_t prev = head.rfind(':');
            bool digits = !tail.empty() && std::all_of(tail.begin(), tail.end(), ::isdigit);
            if (digits && prev != std::string::npos) {
                std::string mid = head.substr(prev + 1);
                if (!mid.empty() && std::all_of(mid.begin(), mid.end(), ::isdigit)) {
                    file = head.substr(0, prev);
                    line = std::atoi(mid.c_str());
                    column = std::atoi(tail.c_str());
                    return;
                }
            }
            if (digits) {
                file = head;
                line = std::atoi(tail.c_str());
                return;
            }
        }
        at = end == std::string::npos ? std::string::npos : stack.find("    at ", end);
    }
}

// ============================================================================
// Scripts evaluated in each realm
// ============================================================================

const char* const kPageWorkerScript = R"JS(
(function () {
  // Kept from here on: a page may put its own class in their place (old
  // polyfills do), and what is made below still has to be the browser's
  var EventTarget = globalThis.EventTarget, Event = globalThis.Event;
  var classes = { Event: Event, MessageEvent: window.MessageEvent, ErrorEvent: window.ErrorEvent };
  var create = __zepraWorkerCreate, post = __zepraWorkerPost, kill = __zepraWorkerTerminate;
  var hidden = function (target, name, value) {
    Object.defineProperty(target, name, { value: value, writable: true, configurable: true });
  };
  var makeEvent = function (type, ctorName, props, cancelable) {
    var ev = null, C = typeof classes[ctorName] === 'function' ? classes[ctorName] : null;
    try { if (C) ev = new C(type, { cancelable: !!cancelable }); } catch (e) { ev = null; }
    if (!ev) { try { ev = new Event(type, { cancelable: !!cancelable }); } catch (e) { ev = null; } }
    if (!ev) {
      ev = { type: type, cancelable: !!cancelable, defaultPrevented: false, bubbles: false, timeStamp: Date.now(),
             preventDefault: function () { if (this.cancelable) this.defaultPrevented = true; },
             stopPropagation: function () {} };
    }
    for (var k in props) {
      try { Object.defineProperty(ev, k, { value: props[k], configurable: true, enumerable: true, writable: true }); }
      catch (e) { try { ev[k] = props[k]; } catch (e2) {} }
    }
    var stop = ev.stopImmediatePropagation;
    try {
      Object.defineProperty(ev, 'stopImmediatePropagation', { configurable: true, writable: true, value: function () {
        hidden(ev, '__stopped', true);
        if (typeof stop === 'function') { try { stop.call(ev); } catch (e) {} }
      } });
    } catch (e) {}
    return ev;
  };
  // Straight to the browser: the page may replace reportError, and the error
  // may be one it is not to read (VM::wasThrownMuted)
  var report = __zepraReportThrown;

  var Worker = function Worker(scriptURL, options) {
    if (!(this instanceof Worker)) throw new TypeError("Failed to construct 'Worker': Please use the 'new' operator, this DOM object constructor cannot be called as a function.");
    if (arguments.length < 1) throw new TypeError("Failed to construct 'Worker': 1 argument required, but only 0 present.");
    var opts = options === undefined || options === null ? {} : options;
    var type = opts.type === undefined ? 'classic' : String(opts.type);
    if (type !== 'classic' && type !== 'module') throw new TypeError("Failed to construct 'Worker': The provided value '" + type + "' is not a valid enum value of type WorkerType.");
    hidden(this, '__worker', { id: 0, listeners: {} });
    this.onmessage = null; this.onmessageerror = null; this.onerror = null;
    this.__worker.id = create(String(scriptURL), type, opts.name === undefined ? '' : String(opts.name), this);
  };
  if (typeof EventTarget === 'function' && EventTarget.prototype) Worker.prototype = Object.create(EventTarget.prototype);
  hidden(Worker.prototype, 'constructor', Worker);
  hidden(Worker.prototype, 'postMessage', function postMessage(message, transfer) {
    if (arguments.length < 1) throw new TypeError("Failed to execute 'postMessage' on 'Worker': 1 argument required, but only 0 present.");
    post(this.__worker.id, message, transfer);
  });
  hidden(Worker.prototype, 'terminate', function terminate() { kill(this.__worker.id); });
  hidden(Worker.prototype, 'addEventListener', function addEventListener(type, listener, options) {
    if (!listener) return;
    var once = !!(options && typeof options === 'object' && options.once);
    var all = this.__worker.listeners, list = all[type] || (all[type] = []);
    for (var i = 0; i < list.length; i++) if (list[i].fn === listener) return;
    list.push({ fn: listener, once: once });
  });
  hidden(Worker.prototype, 'removeEventListener', function removeEventListener(type, listener) {
    var list = this.__worker.listeners[type];
    if (!list) return;
    for (var i = 0; i < list.length; i++) if (list[i].fn === listener) { list.splice(i, 1); return; }
  });
  hidden(Worker.prototype, 'dispatchEvent', function dispatchEvent(ev) {
    var target = this;
    try { Object.defineProperty(ev, 'target', { value: target, configurable: true }); } catch (e) {}
    try { Object.defineProperty(ev, 'currentTarget', { value: target, configurable: true }); } catch (e) {}
    var handler = this['on' + ev.type];
    if (typeof handler === 'function') { try { handler.call(this, ev); } catch (e) { report(e); } }
    var list = (this.__worker.listeners[ev.type] || []).slice();
    for (var i = 0; i < list.length && !ev.__stopped; i++) {
      var entry = list[i];
      if (entry.once) this.removeEventListener(ev.type, entry.fn);
      try {
        if (typeof entry.fn === 'function') entry.fn.call(this, ev);
        else if (entry.fn && typeof entry.fn.handleEvent === 'function') entry.fn.handleEvent(ev);
      } catch (e) { report(e); }
    }
    return !ev.defaultPrevented;
  });
  hidden(Worker.prototype, '__deliver', function (kind, a, b, c, d) {
    if (kind === 'message' || kind === 'messageerror') {
      this.dispatchEvent(makeEvent(kind, 'MessageEvent', { data: kind === 'message' ? a : null, origin: '', lastEventId: '', source: null, ports: b || [] }, false));
      return false;
    }
    if (kind === 'error') {
      var ev = makeEvent('error', 'ErrorEvent', { message: a, filename: b, lineno: c, colno: d, error: null }, true);
      this.dispatchEvent(ev);
      return !!ev.defaultPrevented;
    }
    var failed = makeEvent('error', 'Event', {}, true);
    this.dispatchEvent(failed);
    return !!failed.defaultPrevented;
  });
  __zepraDefineGlobal('Worker', Worker);
})();
)JS";

// The worker's own scope: events, WorkerGlobalScope, location, navigator,
// performance, fetch's classes and XMLHttpRequest
const char* const kWorkerScopeScript = R"JS(
(function (self) {
  var hooks = __zepraWorker, info = hooks.info;
  var hidden = function (target, name, value) {
    Object.defineProperty(target, name, { value: value, writable: true, configurable: true });
  };
  var methods = function (C, map) { for (var k in map) hidden(C.prototype, k, map[k]); };
  // Straight to the browser: the page may replace reportError, and the error
  // may be one it is not to read (VM::wasThrownMuted)
  var report = __zepraReportThrown;

  // ---- events ----
  var Event = function Event(type, init) {
    if (arguments.length < 1) throw new TypeError("Failed to construct 'Event': 1 argument required, but only 0 present.");
    init = init || {};
    this.type = String(type); this.bubbles = !!init.bubbles; this.cancelable = !!init.cancelable;
    this.composed = !!init.composed; this.defaultPrevented = false; this.isTrusted = false;
    this.timeStamp = typeof performance !== 'undefined' ? performance.now() : 0;
    this.target = null; this.currentTarget = null; this.eventPhase = 0;
    hidden(this, '__stopped', false);
  };
  methods(Event, {
    preventDefault: function () { if (this.cancelable) this.defaultPrevented = true; },
    stopPropagation: function () {},
    stopImmediatePropagation: function () { this.__stopped = true; },
    composedPath: function () { return this.currentTarget ? [this.currentTarget] : []; }
  });
  Event.NONE = 0; Event.CAPTURING_PHASE = 1; Event.AT_TARGET = 2; Event.BUBBLING_PHASE = 3;
  var subEvent = function (name, fields) {
    var C = function (type, init) {
      Event.call(this, type, init);
      init = init || {};
      for (var k in fields) this[k] = init[k] !== undefined ? init[k] : fields[k];
    };
    Object.defineProperty(C, 'name', { value: name });
    C.prototype = Object.create(Event.prototype);
    hidden(C.prototype, 'constructor', C);
    return C;
  };
  var MessageEvent = subEvent('MessageEvent', { data: null, origin: '', lastEventId: '', source: null, ports: [] });
  var ErrorEvent = subEvent('ErrorEvent', { message: '', filename: '', lineno: 0, colno: 0, error: null });
  var CustomEvent = subEvent('CustomEvent', { detail: null });
  var ProgressEvent = subEvent('ProgressEvent', { lengthComputable: false, loaded: 0, total: 0 });
  var PromiseRejectionEvent = subEvent('PromiseRejectionEvent', { promise: null, reason: undefined });

  var listenersOf = function (target) {
    if (!Object.prototype.hasOwnProperty.call(target, '__listeners')) hidden(target, '__listeners', {});
    return target.__listeners;
  };
  var EventTarget = function EventTarget() {};
  methods(EventTarget, {
    addEventListener: function (type, listener, options) {
      if (!listener) return;
      var target = this === undefined || this === null ? self : this;
      var once = !!(options && typeof options === 'object' && options.once);
      var all = listenersOf(target), list = all[type] || (all[type] = []);
      for (var i = 0; i < list.length; i++) if (list[i].fn === listener) return;
      list.push({ fn: listener, once: once });
    },
    removeEventListener: function (type, listener) {
      var target = this === undefined || this === null ? self : this;
      var list = listenersOf(target)[type];
      if (!list) return;
      for (var i = 0; i < list.length; i++) if (list[i].fn === listener) { list.splice(i, 1); return; }
    },
    dispatchEvent: function (ev) { return fire(this === undefined || this === null ? self : this, ev, false); }
  });
  var fire = function (target, ev, skipHandler) {
    try { ev.target = target; ev.currentTarget = target; ev.eventPhase = 2; } catch (e) {}
    var handler = skipHandler ? null : target['on' + ev.type];
    if (typeof handler === 'function') { try { handler.call(target, ev); } catch (e) { report(e); } }
    var list = (listenersOf(target)[ev.type] || []).slice();
    for (var i = 0; i < list.length && !ev.__stopped; i++) {
      var entry = list[i];
      if (entry.once) EventTarget.prototype.removeEventListener.call(target, ev.type, entry.fn);
      try {
        if (typeof entry.fn === 'function') entry.fn.call(target, ev);
        else if (entry.fn && typeof entry.fn.handleEvent === 'function') entry.fn.handleEvent(ev);
      } catch (e) { report(e); }
    }
    try { ev.currentTarget = null; ev.eventPhase = 0; } catch (e) {}
    return !ev.defaultPrevented;
  };

  // ---- the global scope ----
  var illegal = function (name) {
    var C = function () { throw new TypeError('Illegal constructor'); };
    Object.defineProperty(C, 'name', { value: name });
    return C;
  };
  var WorkerGlobalScope = illegal('WorkerGlobalScope');
  WorkerGlobalScope.prototype = Object.create(EventTarget.prototype);
  hidden(WorkerGlobalScope.prototype, 'constructor', WorkerGlobalScope);
  var DedicatedWorkerGlobalScope = illegal('DedicatedWorkerGlobalScope');
  DedicatedWorkerGlobalScope.prototype = Object.create(WorkerGlobalScope.prototype);
  hidden(DedicatedWorkerGlobalScope.prototype, 'constructor', DedicatedWorkerGlobalScope);
  try { Object.defineProperty(DedicatedWorkerGlobalScope.prototype, Symbol.toStringTag, { value: 'DedicatedWorkerGlobalScope', configurable: true }); } catch (e) {}
  try { Object.setPrototypeOf(self, DedicatedWorkerGlobalScope.prototype); } catch (e) {}
  ['addEventListener', 'removeEventListener', 'dispatchEvent'].forEach(function (k) { hidden(self, k, EventTarget.prototype[k]); });

  var WorkerLocation = illegal('WorkerLocation');
  var location = Object.create(WorkerLocation.prototype);
  ['href', 'origin', 'protocol', 'host', 'hostname', 'port', 'pathname', 'search', 'hash'].forEach(function (k) {
    Object.defineProperty(location, k, { value: info.location[k], enumerable: true });
  });
  hidden(WorkerLocation.prototype, 'toString', function () { return this.href; });
  var WorkerNavigator = illegal('WorkerNavigator');
  var navigator = Object.create(WorkerNavigator.prototype);
  for (var nk in info.navigator) Object.defineProperty(navigator, nk, { value: info.navigator[nk], enumerable: true });

  var now = hooks.now;
  var performance = {
    timeOrigin: info.timeOrigin, now: function () { return now(); },
    mark: function (name) { return { name: name, entryType: 'mark', startTime: now(), duration: 0 }; },
    measure: function (name) { return { name: name, entryType: 'measure', startTime: now(), duration: 0 }; },
    clearMarks: function () {}, clearMeasures: function () {}, clearResourceTimings: function () {},
    getEntries: function () { return []; }, getEntriesByName: function () { return []; }, getEntriesByType: function () { return []; },
    toJSON: function () { return { timeOrigin: info.timeOrigin }; }
  };

  // ---- fetch: Headers, Request, Response ----
  var Headers = function Headers(init) {
    hidden(this, '__list', []);
    if (!init) return;
    var self_ = this;
    if (init instanceof Headers) init.forEach(function (v, k) { self_.append(k, v); });
    else if (Array.isArray(init)) init.forEach(function (pair) { self_.append(pair[0], pair[1]); });
    else if (typeof init === 'object') Object.keys(init).forEach(function (k) { self_.append(k, init[k]); });
  };
  methods(Headers, {
    append: function (k, v) { this.__list.push([String(k).toLowerCase(), String(v)]); },
    set: function (k, v) { this.delete(k); this.append(k, v); },
    get: function (k) {
      k = String(k).toLowerCase();
      var found = this.__list.filter(function (e) { return e[0] === k; }).map(function (e) { return e[1]; });
      return found.length ? found.join(', ') : null;
    },
    has: function (k) { return this.get(k) !== null; },
    delete: function (k) { k = String(k).toLowerCase(); hidden(this, '__list', this.__list.filter(function (e) { return e[0] !== k; })); },
    // Each name once, with its values joined
    forEach: function (fn, thisArg) {
      var sorted = this.__list.slice().sort(function (a, b) { return a[0] < b[0] ? -1 : a[0] > b[0] ? 1 : 0; });
      for (var i = 0; i < sorted.length; i++) if (!i || sorted[i][0] !== sorted[i - 1][0]) fn.call(thisArg, this.get(sorted[i][0]), sorted[i][0], this);
    },
    entries: function () { var out = []; this.forEach(function (v, k) { if (!out.length || out[out.length - 1][0] !== k) out.push([k, v]); }); return out[Symbol.iterator](); },
    keys: function () { var out = []; this.forEach(function (v, k) { if (out[out.length - 1] !== k) out.push(k); }); return out[Symbol.iterator](); },
    values: function () { var out = []; for (var it = this.entries(), s = it.next(); !s.done; s = it.next()) out.push(s.value[1]); return out[Symbol.iterator](); }
  });
  Headers.prototype[Symbol.iterator] = Headers.prototype.entries;

  var Request = function Request(input, init) {
    init = init || {};
    var from = input instanceof Request ? input : null;
    this.url = from ? from.url : hooks.resolve(String(input));
    this.method = String(init.method || (from && from.method) || 'GET').toUpperCase();
    this.headers = new Headers(init.headers || (from && from.headers));
    hidden(this, '__body', init.body !== undefined ? init.body : from ? from.__body : null);
    this.signal = init.signal || (from && from.signal) || null;
    this.credentials = init.credentials || 'same-origin'; this.mode = init.mode || 'cors';
    this.cache = init.cache || 'default'; this.redirect = init.redirect || 'follow';
    this.referrer = 'about:client'; this.integrity = init.integrity || ''; this.keepalive = !!init.keepalive;
  };

  var consume = function (res, what) {
    if (res.bodyUsed) return Promise.reject(new TypeError("Failed to execute '" + what + "' on 'Response': body stream already read"));
    res.bodyUsed = true;
    return null;
  };
  var bytesOf = function (body) {
    if (body instanceof ArrayBuffer) return new Uint8Array(body.slice(0));
    if (body && body.buffer instanceof ArrayBuffer) return new Uint8Array(body.buffer.slice(body.byteOffset, body.byteOffset + body.byteLength));
    return null;
  };
  var Response = function Response(body, init) {
    init = init || {};
    var status = init.status === undefined ? 200 : Number(init.status);
    if (status < 200 || status > 599) throw new RangeError("Failed to construct 'Response': The status provided (" + status + ") is outside the range [200, 599].");
    this.status = status; this.statusText = init.statusText === undefined ? '' : String(init.statusText);
    this.ok = status >= 200 && status < 300;
    this.headers = init.headers instanceof Headers ? init.headers : new Headers(init.headers);
    this.type = 'default'; this.url = ''; this.redirected = false; this.bodyUsed = false;
    var bytes = bytesOf(body);
    if (bytes) hidden(this, '__bytes', bytes);
    else if (body && typeof Blob === 'function' && body instanceof Blob) {
      hidden(this, '__bytes', body.__blobBytes);
      if (body.type && !this.headers.has('content-type')) this.headers.set('content-type', body.type);
    } else {
      hidden(this, '__text', body === undefined || body === null ? '' : String(body));
      if (typeof body === 'string' && !this.headers.has('content-type')) this.headers.set('content-type', 'text/plain;charset=UTF-8');
    }
  };
  var makeResponse = function (r) {
    var res = Object.create(Response.prototype);
    res.status = r.status; res.statusText = r.statusText; res.ok = r.status >= 200 && r.status < 300;
    res.headers = new Headers(r.headers); res.type = 'basic'; res.url = r.url;
    res.redirected = !!r.redirected; res.bodyUsed = false;
    hidden(res, '__native', r);
    return res;
  };
  methods(Response, {
    text: function () {
      var used = consume(this, 'text'); if (used) return used;
      if (this.__native) return Promise.resolve(this.__native.text());
      if (this.__bytes) return Promise.resolve(new TextDecoder().decode(this.__bytes));
      return Promise.resolve(this.__text);
    },
    arrayBuffer: function () {
      var used = consume(this, 'arrayBuffer'); if (used) return used;
      if (this.__native) return Promise.resolve(this.__native.buffer());
      if (this.__bytes) return Promise.resolve(new Uint8Array(this.__bytes).buffer);
      return Promise.resolve(new TextEncoder().encode(this.__text).buffer);
    },
    bytes: function () { return this.arrayBuffer().then(function (b) { return new Uint8Array(b); }); },
    json: function () { return this.text().then(function (t) { return JSON.parse(t); }); },
    blob: function () {
      var type = this.headers.get('content-type') || '';
      if (this.__text !== undefined && !this.__native) { var t = this.__text; return (consume(this, 'blob') || Promise.resolve(new Blob([t], { type: type }))); }
      return this.arrayBuffer().then(function (b) { return new Blob([b], { type: type }); });
    },
    clone: function () {
      if (this.bodyUsed) throw new TypeError("Failed to execute 'clone' on 'Response': Response body is already used");
      var copy = Object.create(Response.prototype);
      for (var k in this) copy[k] = this[k];
      copy.headers = new Headers(this.headers);
      ['__native', '__bytes', '__text'].forEach(function (k) { if (this[k] !== undefined) hidden(copy, k, this[k]); }, this);
      return copy;
    }
  });
  Object.defineProperty(Response.prototype, 'body', { configurable: true, get: function () {
    return __zepraResponseBody(this);
  } });
  Response.error = function () { var r = makeResponse({ status: 0, statusText: '', headers: [], url: '', text: function () { return ''; }, buffer: function () { return new ArrayBuffer(0); } }); r.type = 'error'; return r; };
  Response.json = function (data, init) { init = init || {}; var h = new Headers(init.headers); if (!h.has('content-type')) h.set('content-type', 'application/json'); return new Response(JSON.stringify(data), { status: init.status, statusText: init.statusText, headers: h }); };
  Response.redirect = function (url, status) { return new Response(null, { status: status || 302, headers: { location: String(url) } }); };

  var headerPairs = function (headers) { var out = []; headers.forEach(function (v, k) { out.push([k, v]); }); return out; };
  var abortError = function (signal) { return signal && signal.reason !== undefined ? signal.reason : new DOMException('The user aborted a request.', 'AbortError'); };
  var fetch = function fetch(input, init) {
    var req;
    try { req = new Request(input, init); } catch (e) { return Promise.reject(e); }
    return new Promise(function (resolve, reject) {
      var signal = req.signal, done = false;
      if (signal && signal.aborted) { reject(abortError(signal)); return; }
      if (signal && signal.addEventListener) signal.addEventListener('abort', function () { if (!done) { done = true; reject(abortError(signal)); } });
      hooks.fetch(req.method, req.url, headerPairs(req.headers), req.__body, function (r) {
        if (done) return;
        done = true;
        if (r.error) reject(new TypeError('Failed to fetch'));
        else resolve(makeResponse(r));
      });
    });
  };

  // ---- XMLHttpRequest (asynchronous and synchronous) ----
  var XMLHttpRequest = function XMLHttpRequest() {
    this.readyState = 0; this.status = 0; this.statusText = ''; this.response = null; this.responseText = '';
    this.responseType = ''; this.responseURL = ''; this.responseXML = null; this.timeout = 0; this.withCredentials = false;
    this.onreadystatechange = null; this.onloadstart = null; this.onprogress = null; this.onload = null;
    this.onerror = null; this.onabort = null; this.ontimeout = null; this.onloadend = null;
    this.upload = new EventTarget();
    hidden(this, '__req', null); hidden(this, '__resHeaders', []); hidden(this, '__gen', 0);
  };
  XMLHttpRequest.prototype = Object.create(EventTarget.prototype);
  hidden(XMLHttpRequest.prototype, 'constructor', XMLHttpRequest);
  ['UNSENT', 'OPENED', 'HEADERS_RECEIVED', 'LOADING', 'DONE'].forEach(function (k, i) { XMLHttpRequest[k] = i; XMLHttpRequest.prototype[k] = i; });
  var xhrFire = function (xhr, type, progress) {
    var ev = progress ? new ProgressEvent(type, progress) : new Event(type);
    fire(xhr, ev, false);
  };
  var xhrSettle = function (xhr, r) {
    if (r.error) {
      xhr.readyState = 4; xhr.status = 0; xhr.statusText = '';
      xhrFire(xhr, 'readystatechange'); xhrFire(xhr, 'error', { loaded: 0, total: 0 }); xhrFire(xhr, 'loadend', { loaded: 0, total: 0 });
      return false;
    }
    xhr.status = r.status; xhr.statusText = r.statusText; xhr.responseURL = r.url;
    hidden(xhr, '__resHeaders', r.headers);
    xhr.readyState = 2; xhrFire(xhr, 'readystatechange');
    xhr.readyState = 3; xhrFire(xhr, 'readystatechange');
    var type = xhr.responseType;
    if (type === 'arraybuffer') xhr.response = r.buffer();
    else if (type === 'blob') xhr.response = new Blob([r.buffer()], { type: xhr.getResponseHeader('content-type') || '' });
    else if (type === 'json') { try { xhr.response = JSON.parse(r.text()); } catch (e) { xhr.response = null; } }
    else { xhr.responseText = r.text(); xhr.response = xhr.responseText; }
    xhr.readyState = 4;
    var size = r.size;
    xhrFire(xhr, 'readystatechange');
    xhrFire(xhr, 'progress', { lengthComputable: true, loaded: size, total: size });
    xhrFire(xhr, 'load', { lengthComputable: true, loaded: size, total: size });
    xhrFire(xhr, 'loadend', { lengthComputable: true, loaded: size, total: size });
    return true;
  };
  methods(XMLHttpRequest, {
    open: function (method, url, async) {
      hidden(this, '__req', { method: String(method).toUpperCase(), url: hooks.resolve(String(url)), async: async !== false, headers: [] });
      hidden(this, '__gen', this.__gen + 1);
      this.readyState = 1; this.status = 0; this.response = null; this.responseText = '';
      xhrFire(this, 'readystatechange');
    },
    setRequestHeader: function (k, v) {
      if (!this.__req || this.readyState !== 1) throw new DOMException("Failed to execute 'setRequestHeader' on 'XMLHttpRequest': The object's state must be OPENED.", 'InvalidStateError');
      this.__req.headers.push([String(k), String(v)]);
    },
    send: function (body) {
      var xhr = this, req = this.__req, gen = this.__gen;
      if (!req || this.readyState !== 1) throw new DOMException("Failed to execute 'send' on 'XMLHttpRequest': The object's state must be OPENED.", 'InvalidStateError');
      var payload = req.method === 'GET' || req.method === 'HEAD' ? null : body;
      if (!req.async) {
        var r = hooks.fetchSync(req.method, req.url, req.headers, payload);
        if (!xhrSettle(xhr, r)) throw new DOMException("Failed to execute 'send' on 'XMLHttpRequest': Failed to load '" + req.url + "'.", 'NetworkError');
        return;
      }
      xhrFire(xhr, 'loadstart', { loaded: 0, total: 0 });
      hooks.fetch(req.method, req.url, req.headers, payload, function (r) {
        if (xhr.__gen !== gen || xhr.readyState === 0) return;
        xhrSettle(xhr, r);
      });
    },
    abort: function () {
      hidden(this, '__gen', this.__gen + 1);
      if (this.readyState === 1 || this.readyState === 2 || this.readyState === 3) {
        this.readyState = 4; xhrFire(this, 'readystatechange'); xhrFire(this, 'abort'); xhrFire(this, 'loadend');
      }
      this.readyState = 0; this.status = 0;
    },
    getResponseHeader: function (name) {
      name = String(name).toLowerCase();
      var found = this.__resHeaders.filter(function (e) { return String(e[0]).toLowerCase() === name; }).map(function (e) { return e[1]; });
      return found.length ? found.join(', ') : null;
    },
    getAllResponseHeaders: function () {
      var byName = new Map();
      this.__resHeaders.forEach(function (e) {
        var n = String(e[0]).toLowerCase();
        byName.set(n, byName.has(n) ? byName.get(n) + ', ' + e[1] : String(e[1]));
      });
      return Array.from(byName.keys()).sort().map(function (n) { return n + ': ' + byName.get(n) + '\r\n'; }).join('');
    },
    overrideMimeType: function () {}
  });

  // ---- hooks the host calls ----
  hooks.dispatch = function (kind, data, ports) {
    fire(self, new MessageEvent(kind, { data: kind === 'message' ? data : null, ports: ports }), false);
  };
  hooks.onerror = function (message, filename, lineno, colno, error) {
    var handled = false;
    if (typeof self.onerror === 'function') {
      try { handled = self.onerror(message, filename, lineno, colno, error) === true; } catch (e) {}
    }
    var ev = new ErrorEvent('error', { message: message, filename: filename, lineno: lineno, colno: colno, error: error, cancelable: true });
    fire(self, ev, true);
    return handled || ev.defaultPrevented;
  };

  var globals = {
    Event: Event, EventTarget: EventTarget, MessageEvent: MessageEvent, ErrorEvent: ErrorEvent, CustomEvent: CustomEvent,
    ProgressEvent: ProgressEvent, PromiseRejectionEvent: PromiseRejectionEvent,
    WorkerGlobalScope: WorkerGlobalScope, DedicatedWorkerGlobalScope: DedicatedWorkerGlobalScope,
    WorkerLocation: WorkerLocation, WorkerNavigator: WorkerNavigator, location: location, navigator: navigator,
    performance: performance, Headers: Headers, Request: Request, Response: Response, fetch: fetch,
    XMLHttpRequest: XMLHttpRequest
  };
  for (var g in globals) __zepraDefineGlobal(g, globals[g]);
  self.name = info.name; self.origin = info.location.origin;
  self.isSecureContext = info.location.protocol === 'https:' || info.location.hostname === 'localhost' || info.location.protocol === 'blob:';
  self.onmessage = null; self.onmessageerror = null; self.onerror = null;
  self.onunhandledrejection = null; self.onrejectionhandled = null; self.onlanguagechange = null;
  self.onoffline = null; self.ononline = null;
})(self);
)JS";

/// The page's platform shims that make sense in a worker (DOMException,
/// AbortController, TextEncoder/TextDecoder, Blob/File/FormData, scheduling
/// helpers, missing ECMAScript built-ins), cut out of kPlatformShims by
/// their section markers so both realms share one definition
const std::string& workerPlatformShims() {
    static const std::string text = [] {
        const std::string all = kPlatformShims;
        auto slice = [&](const char* from, const char* to) -> std::string {
            size_t a = all.find(from);
            if (a == std::string::npos) return "";
            size_t b = all.find(to, a);
            return b == std::string::npos ? std::string() : all.substr(a, b - a);
        };
        std::string body = slice("  // ---- DOMException ----", "  // ---- Range / Selection ----") +
                           slice("  // ---- ECMAScript built-ins the engine lacks", "  // ---- Constructable style sheets");
        if (body.empty()) return std::string();
        return std::string(
                   "(function () {\n"
                   "  var def = __zepraDefineGlobal;\n"
                   "  var window = self;\n"
                   "  var has = function (name) { return typeof self[name] !== 'undefined'; };\n"
                   "  var proto = function (C, methods) { for (var k in methods) Object.defineProperty(C.prototype, k, { value: methods[k], writable: true, configurable: true }); };\n"
                   "  var accessor = function (target, name, get, set) {\n"
                   "    if (!target || Object.getOwnPropertyDescriptor(target, name)) return;\n"
                   "    Object.defineProperty(target, name, { get: get, set: set, configurable: true, enumerable: true });\n"
                   "  };\n") +
               body + "})();\n";
    }();
    return text;
}

struct ScriptFetchSlot {
    std::mutex mutex;
    std::condition_variable ready;
    bool done = false;
    ScriptFetchResult result;
};

struct NetworkInbox {
    std::mutex mutex;
    std::vector<std::pair<int, FetchResponse>> responses;
};

/// A message or an error on its way from a worker to the page
struct ToPage {
    enum class Kind { Message, MessageError, Error } kind = Kind::Message;
    PortMessage data;
    std::string message, filename;
    int line = 0, column = 0;
};

struct WorkerTimer {
    int id;
    double due;
    int delay;
    bool repeating;
};

}  // namespace

// ============================================================================
// The host: one per page
// ============================================================================

struct WorkerInstance {
    int id = 0;
    std::string url;        // the script's URL (location.href)
    std::string name;
    bool module = false;
    enum class State { Fetching, Running, Closed } state = State::Fetching;
    bool terminated = false;   // terminate(), or gone
    bool closing = false;      // self.close()
    bool loadFailed = false;
    std::string loadError;
    std::string source;        // known up front for blob: and data: URLs
    bool haveSource = false;
    std::shared_ptr<ScriptFetchSlot> scriptFetch;

    std::unique_ptr<VM> vm;
    std::unique_ptr<Context> context;
    Object* scope = nullptr;    // self
    Object* hooks = nullptr;    // __zepraWorker: callbacks, timers, the script hooks
    double timeOrigin = 0;

    std::deque<PortMessage> inbox;  // from the page
    std::deque<ToPage> outbox;      // to the page
    std::vector<WorkerTimer> timers;
    int nextTimer = 1;
    std::deque<std::function<void()>> tasks;   // its ports' messages
    std::shared_ptr<NetworkInbox> network = std::make_shared<NetworkInbox>();
    int nextFetch = 1;
    std::unordered_map<std::string, Object*> modules;   // namespaces, by URL
    std::unordered_map<std::string, Value> moduleErrors;

    int consoleDepth = 0;
    std::unordered_map<std::string, double> consoleTimers;
    std::unordered_map<std::string, int> consoleCounts;

    // MessagePorts (message_ports.cpp); like the realms below declared after the VM, so it goes first
    std::shared_ptr<MessagingRealm> messaging;
    // BroadcastChannel, Web Locks, ... (platform_apis_realm.cpp)
    std::shared_ptr<PlatformRealm> platform;
    // WebSocket (websocket_bindings.cpp); also goes before the VM, and gives its connections up
    std::shared_ptr<WebSocketRealm> webSockets;
};

class WorkerHost : public std::enable_shared_from_this<WorkerHost> {
public:
    WorkerHost(ScriptContext& page, WorkerHostHooks hooks) : page_(page), hooks_(std::move(hooks)) {}
    ~WorkerHost() { workers_.clear(); }

    void install();

private:
    // Page side
    Value create(const std::vector<Value>& args);
    void ensurePump();
    void pump();
    void flushToPage(WorkerInstance& w);
    void sweep();

    // Worker side
    void start(WorkerInstance& w, const std::string& source);
    void setupRealm(WorkerInstance& w);
    void installNatives(WorkerInstance& w);
    void installMessaging(WorkerInstance& w);
    Object* workerInfo(WorkerInstance& w);
    void evaluateInternal(WorkerInstance& w, const std::string& code, const char* name);
    ExecutionResult compileAndRun(WorkerInstance& w, const std::string& code, const std::string& name, std::string& syntaxError,
                                  bool mutedErrors = false);
    void runTask(WorkerInstance& w, const std::function<void()>& task);
    /// `muted`: thrown by another site's script (VM::wasThrownMuted), so only the console says what it was
    void reportError(WorkerInstance& w, const Value& thrown, const std::string& text, bool muted = false);
    void finishTask(WorkerInstance& w);
    void runTimers(WorkerInstance& w, std::chrono::steady_clock::time_point deadline);
    void runPostedTasks(WorkerInstance& w, std::chrono::steady_clock::time_point deadline);
    void deliverNetwork(WorkerInstance& w);
    void deliverInbox(WorkerInstance& w, std::chrono::steady_clock::time_point deadline);
    Value makeResponseObject(WorkerInstance& w, FetchResponse response);
    FetchResponse immediateResponse(WorkerInstance& w, const std::string& url, bool& handled);
    ScriptFetchResult fetchSync(WorkerInstance& w, const std::string& url, const std::function<ScriptFetcher()>& from);
    void console(WorkerInstance& w, const std::string& level, const std::vector<Value>& args, size_t skip = 0);
    Value importScripts(WorkerInstance& w, const std::vector<Value>& args);
    Value loadModule(WorkerInstance& w, const std::string& url, const std::string& source);
    Value importModule(WorkerInstance& w, const std::string& specifier, const std::string& referrer);
    std::string resolve(WorkerInstance& w, const std::string& reference) {
        return resolveAgainst(w.url, page_.baseUrl(), reference);
    }

    ScriptContext& page_;
    WorkerHostHooks hooks_;
    VM* pageVm_ = nullptr;
    Object* pageStore_ = nullptr;    // window[' workers']: the Worker objects, by id
    std::map<int, std::unique_ptr<WorkerInstance>> workers_;
    int nextId_ = 1;
    int pumpTimer_ = 0;
    bool pumping_ = false;
};

void WorkerHost::install() {
    pageVm_ = page_.vm();
    if (!pageVm_) return;
    pageStore_ = new Object();
    pageVm_->setGlobal(" workers", Value::object(pageStore_));

    std::weak_ptr<WorkerHost> weak = weak_from_this();
    pageVm_->setGlobal("__zepraWorkerCreate", Value::object(createNativeFunction("__zepraWorkerCreate",
        [weak](Context*, const std::vector<Value>& args) -> Value {
            auto host = weak.lock();
            if (!host) throw JSError("Error", "Failed to construct 'Worker': the page is gone");
            return host->create(args);
        }, 4)));
    pageVm_->setGlobal("__zepraWorkerPost", Value::object(createNativeFunction("__zepraWorkerPost",
        [weak](Context*, const std::vector<Value>& args) -> Value {
            auto host = weak.lock();
            if (!host || args.empty()) return Value::undefined();
            auto it = host->workers_.find(static_cast<int>(args[0].toNumber()));
            MessagingRealm* messaging = MessagingRealm::of(host->pageVm_);
            if (!messaging) return Value::undefined();
            PortMessage data = messaging->send(args.size() > 1 ? args[1] : Value::undefined(),
                                               args.size() > 2 ? args[2] : Value::undefined(),
                                               "Failed to execute 'postMessage' on 'Worker': ");
            if (it == host->workers_.end() || it->second->terminated || it->second->closing) return Value::undefined();
            it->second->inbox.push_back(std::move(data));
            host->ensurePump();
            return Value::undefined();
        }, 3)));
    pageVm_->setGlobal("__zepraWorkerTerminate", Value::object(createNativeFunction("__zepraWorkerTerminate",
        [weak](Context*, const std::vector<Value>& args) -> Value {
            auto host = weak.lock();
            if (!host || args.empty()) return Value::undefined();
            auto it = host->workers_.find(static_cast<int>(args[0].toNumber()));
            if (it != host->workers_.end()) {
                WorkerInstance& w = *it->second;
                w.terminated = true;
                w.inbox.clear();
                w.outbox.clear();
                w.timers.clear();
                w.tasks.clear();
                if (w.messaging) w.messaging->leave();
            }
            return Value::undefined();
        }, 1)));
    ScriptResult result = page_.evaluate(kPageWorkerScript, "<zepra-workers>");
    if (!result.success) std::cerr << "[Workers] page bindings failed to install: " << result.error << std::endl;
}

Value WorkerHost::create(const std::vector<Value>& args) {
    const std::string specifier = args.size() > 0 ? args[0].toString() : "undefined";
    const std::string type = args.size() > 1 ? args[1].toString() : "classic";
    const std::string name = args.size() > 2 ? args[2].toString() : "";
    Value wrapper = args.size() > 3 ? args[3] : Value::undefined();

    std::string url;
    if (startsWith(specifier, "blob:") || startsWith(specifier, "data:")) {
        url = specifier;
    } else {
        PageUrl resolved = PageUrl::resolve(page_.baseUrl(), specifier);
        if (!resolved.valid) {
            throwDomException(pageVm_, "SyntaxError", "Failed to construct 'Worker': The URL '" + specifier + "' is invalid.");
        }
        url = resolved.href();
        // Worker scripts are same-origin (HTML "fetch a classic worker script")
        PageUrl pageUrl = PageUrl::parse(page_.originUrl());
        std::string pageOrigin = pageUrl.valid ? pageUrl.origin() : "null";
        const bool sandboxed = page_.opaqueOrigin();   // no origin is its own
        if (sandboxed) pageOrigin = "null";
        if ((sandboxed || pageOrigin != "null") && resolved.protocol != "file:" && resolved.origin() != pageOrigin) {
            throwDomException(pageVm_, "SecurityError", "Failed to construct 'Worker': Script at '" + url +
                                                        "' cannot be accessed from origin '" + pageOrigin + "'.");
        }
    }

    auto w = std::make_unique<WorkerInstance>();
    w->id = nextId_++;
    w->url = url;
    w->name = name;
    w->module = type == "module";
    if (startsWith(url, "blob:")) {
        std::string blobType;
        if (readBlobUrl(pageVm_, url, w->source, blobType)) w->haveSource = true;
        else { w->loadFailed = true; w->loadError = "the blob URL is not registered (revoked?)"; }
    } else if (startsWith(url, "data:")) {
        std::string mediaType;
        if (decodeDataUrl(url, w->source, mediaType)) w->haveSource = true;
        else { w->loadFailed = true; w->loadError = "malformed data: URL"; }
    } else if (ScriptFetcher fetcher = hooks_.workerScriptFetcher ? hooks_.workerScriptFetcher() : ScriptFetcher()) {
        auto slot = std::make_shared<ScriptFetchSlot>();
        w->scriptFetch = slot;
        fetcher(url, [slot](ScriptFetchResult result) {
            std::lock_guard<std::mutex> lock(slot->mutex);
            slot->result = std::move(result);
            slot->done = true;
            slot->ready.notify_all();
        });
    } else {
        w->loadFailed = true;
        w->loadError = "no script fetcher";
    }
    if (wrapper.isObject()) pageStore_->set("w" + std::to_string(w->id), wrapper);
    const int id = w->id;
    workers_[id] = std::move(w);
    ensurePump();
    return Value::number(id);
}

void WorkerHost::ensurePump() {
    if (pumpTimer_) return;
    std::weak_ptr<WorkerHost> weak = weak_from_this();
    pumpTimer_ = page_.setInterval([weak] {
        if (auto host = weak.lock()) host->pump();
    }, 1);
}

void WorkerHost::pump() {
    if (pumping_) return;
    pumping_ = true;
    const auto deadline = std::chrono::steady_clock::now() + kPumpBudget;
    for (auto& entry : workers_) {
        WorkerInstance& w = *entry.second;
        if (w.terminated) continue;
        if (w.state == WorkerInstance::State::Fetching) {
            if (w.loadFailed) {
                w.state = WorkerInstance::State::Closed;
            } else if (w.haveSource) {
                start(w, w.source);
                w.source.clear();
            } else if (w.scriptFetch) {
                std::unique_lock<std::mutex> lock(w.scriptFetch->mutex);
                if (w.scriptFetch->done) {
                    ScriptFetchResult result = std::move(w.scriptFetch->result);
                    lock.unlock();
                    w.scriptFetch.reset();
                    if (result.ok) {
                        start(w, result.body);
                    } else {
                        w.loadFailed = true;
                        w.loadError = result.error;
                        w.state = WorkerInstance::State::Closed;
                    }
                }
            }
            if (w.loadFailed) {
                Value wrapper = pageStore_->get("w" + std::to_string(w.id));
                bool handled = false;
                if (wrapper.isObject()) {
                    hooks_.runPageTask([&] {
                        Value deliver = pageVm_->getMember(wrapper, "__deliver");
                        if (isFunction(deliver)) {
                            handled = callValue(pageVm_, deliver, wrapper, {str("loaderror")}).isTruthy();
                        }
                    }, "worker error");
                }
                if (!handled && hooks_.console) {
                    ConsoleMessage m;
                    m.level = "error";
                    m.text = "Failed to load worker script at '" + w.url + "' (" + w.loadError + ")";
                    hooks_.console(std::move(m));
                }
                w.terminated = true;
                continue;
            }
        }
        if (w.state == WorkerInstance::State::Running && !w.terminated) {
            deliverNetwork(w);
            if (!w.closing && !w.terminated) runTimers(w, deadline);
            if (!w.closing && !w.terminated) runPostedTasks(w, deadline);
            if (!w.closing && !w.terminated) deliverInbox(w, deadline);
        }
        if (!w.terminated) flushToPage(w);
    }
    sweep();
    if (workers_.empty() && pumpTimer_) {
        page_.clearInterval(pumpTimer_);
        pumpTimer_ = 0;
    }
    pumping_ = false;
}

void WorkerHost::flushToPage(WorkerInstance& w) {
    while (!w.outbox.empty() && !w.terminated) {
        ToPage item = std::move(w.outbox.front());
        w.outbox.pop_front();
        Value wrapper = pageStore_->get("w" + std::to_string(w.id));
        if (!wrapper.isObject()) continue;
        bool handled = false;
        hooks_.runPageTask([&] {
            Value deliver = pageVm_->getMember(wrapper, "__deliver");
            if (!isFunction(deliver)) return;
            if (item.kind == ToPage::Kind::Error) {
                handled = callValue(pageVm_, deliver, wrapper,
                                    {str("error"), str(item.message), str(item.filename),
                                     Value::number(item.line), Value::number(item.column)}).isTruthy();
                return;
            }
            std::vector<Value> args{str("messageerror")};
            {
                CellHeap::Hold hold;
                MessagingRealm* messaging = MessagingRealm::of(pageVm_);
                MessagingRealm::Received made;
                Value thrown;
                if (messaging && item.kind == ToPage::Kind::Message &&
                    catchAsValue(pageVm_, [&] { made = messaging->receive(item.data); }, thrown)) {
                    args = {str("message"), made.data, made.ports};
                }
            }
            callValue(pageVm_, deliver, wrapper, args);
        }, item.kind == ToPage::Kind::Error ? "worker error" : "worker message");
        if (item.kind == ToPage::Kind::Error && !handled && hooks_.console) {
            ConsoleMessage m;
            m.level = "error";
            m.text = item.message;
            m.sourceUrl = item.filename;
            m.sourceLine = item.line > 0 ? static_cast<uint32_t>(item.line) : 0;
            if (!item.filename.empty()) m.source = item.filename + (item.line > 0 ? ":" + std::to_string(item.line) : "");
            hooks_.console(std::move(m));
        }
    }
}

void WorkerHost::sweep() {
    for (auto it = workers_.begin(); it != workers_.end();) {
        WorkerInstance& w = *it->second;
        bool gone = w.terminated || (w.state == WorkerInstance::State::Closed && w.outbox.empty());
        if (!gone) {
            ++it;
            continue;
        }
        pageStore_->deleteProperty("w" + std::to_string(w.id));
        it = workers_.erase(it);
    }
}

// ---------------------------------------------------------------------------
// Worker realm
// ---------------------------------------------------------------------------

void WorkerHost::start(WorkerInstance& w, const std::string& source) {
    setupRealm(w);
    w.state = WorkerInstance::State::Running;
    if (!w.vm) {
        w.state = WorkerInstance::State::Closed;
        return;
    }
    if (w.module) {
        runTask(w, [&] { loadModule(w, w.url, source); });
    } else {
        runTask(w, [&] {
            std::string syntaxError;
            ExecutionResult result = compileAndRun(w, source, w.url, syntaxError);
            if (!syntaxError.empty()) {
                reportError(w, Value::undefined(), "Uncaught SyntaxError: " + syntaxError);
            } else if (result.status == ExecutionResult::Status::Exception) {
                reportError(w, result.value, "", result.muted);
            } else if (result.status == ExecutionResult::Status::Error) {
                reportError(w, Value::undefined(), "Uncaught " + result.error);
            }
        });
    }
}

void WorkerHost::setupRealm(WorkerInstance& w) {
    try {
        w.vm = std::make_unique<VM>(nullptr);
        VM::HostScope realm(*w.vm);
        w.context = std::make_unique<Context>(w.vm.get());
        auto* globals = new GlobalObject(w.context.get());
        globals->initialize();
        globals->installInto(*w.vm, {"console", "setTimeout", "setInterval", "clearTimeout", "clearInterval",
                                     "WebAssembly"});
    } catch (const std::exception& e) {
        std::cerr << "[Workers] VM init failed: " << e.what() << std::endl;
        w.context.reset();
        w.vm.reset();
        return;
    }
    VM* vm = w.vm.get();
    VM::HostScope realm(*vm);
    w.timeOrigin = nowMs();
    w.scope = new Object();
    w.scope->setPrototype(vm->intrinsic(VM::Intrinsic::Object));
    vm->setGlobalObject(w.scope);
    vm->setGlobal("self", Value::object(w.scope));
    vm->setGlobal("globalThis", Value::object(w.scope));
    WorkerInstance* worker = &w;
    vm->setErrorReporter([this, worker](const std::string& message, const Value&) {
        if (!hooks_.console) return;
        ConsoleMessage m;
        m.level = "error";
        m.text = message;
        m.sourceUrl = worker->url;
        hooks_.console(std::move(m));
    });

    installNatives(w);
    const std::string& shims = workerPlatformShims();
    if (!shims.empty()) evaluateInternal(w, shims, "<zepra-worker-platform-shims>");
    if (const Value made = vm->getGlobal("DOMException"); made.isObject()) vm->setDomException(made.asObject());
    evaluateInternal(w, kWorkerScopeScript, "<zepra-worker-scope>");
    installMessaging(w);
    evaluateInternal(w, webApiScripts(), "<zepra-worker-web-api-scripts>");
    // Its tasks are dropped once the worker is ending
    w.platform = installWorkerPlatformApis(vm, page_, [this, worker](const std::function<void()>& task) {
        if (worker->terminated || worker->closing || worker->state != WorkerInstance::State::Running) return;
        runTask(*worker, task);
    });
    evaluateInternal(w, platformApisScript(), "<zepra-worker-platform-apis>");
    // crypto.subtle, SubtleCrypto and CryptoKey (webcrypto_bindings.cpp)
    installWorkerWebCrypto(vm, page_);
    evaluateInternal(w, webCryptoScript(), "<zepra-worker-webcrypto>");
    // Relative WebSocket URLs are resolved against the worker's script
    w.webSockets = installWorkerWebSockets(vm, page_, [this, worker] { return resolve(*worker, ""); },
                                           [this, worker](const std::function<void()>& task) {
        if (worker->terminated || worker->closing || worker->state != WorkerInstance::State::Running) return;
        runTask(*worker, task);
    });
    evaluateInternal(w, webSocketScript(), "<zepra-worker-websocket>");
}

// MessageChannel and MessagePort, and the worker's end of what crosses to it
void WorkerHost::installMessaging(WorkerInstance& w) {
    WorkerInstance* worker = &w;
    w.messaging = std::make_shared<MessagingRealm>(w.vm.get(), MessagingRealm::Host{
        [worker](std::function<void()> task) {
            if (worker->terminated || worker->closing) return;
            worker->tasks.push_back(std::move(task));
            wakeMainThread();   // the page's pump runs it
        },
        [](Object* event) { event->set("isTrusted", Value::boolean(true)); }});
    CellHeap::Hold hold;
    std::string syntaxError;
    WorkerRunGuard guard(w.vm.get());
    ExecutionResult made = compileAndRun(w, messagePortScript(), "<zepra-worker-message-ports>", syntaxError);
    if (!syntaxError.empty() || made.status != ExecutionResult::Status::Success) {
        std::cerr << "[Workers] MessagePort failed to install: " << (syntaxError.empty() ? made.error : syntaxError) << std::endl;
        return;
    }
    w.messaging->install(made.value);
}

Object* WorkerHost::workerInfo(WorkerInstance& w) {
    auto plain = [&w] {
        auto* object = new Object();
        object->setPrototype(w.vm->intrinsic(VM::Intrinsic::Object));
        return object;
    };
    Object* info = plain();
    info->set("name", str(w.name));
    info->set("timeOrigin", Value::number(std::chrono::duration<double, std::milli>(
        std::chrono::system_clock::now().time_since_epoch()).count()));

    // location: the worker's URL (a blob:/data: URL keeps its own text)
    Object* location = plain();
    PageUrl url = PageUrl::parse(w.url);
    PageUrl page = PageUrl::parse(page_.initiatorUrl());
    const bool opaque = startsWith(w.url, "blob:") || startsWith(w.url, "data:") || !url.valid;
    location->set("href", str(w.url));
    location->set("origin", str(startsWith(w.url, "blob:") && page.valid ? page.origin()
                                : opaque ? std::string("null") : url.origin()));
    location->set("protocol", str(opaque ? w.url.substr(0, w.url.find(':') + 1) : url.protocol));
    location->set("host", str(opaque ? "" : url.host()));
    location->set("hostname", str(opaque ? "" : url.hostname));
    location->set("port", str(opaque ? "" : url.port));
    location->set("pathname", str(opaque ? w.url.substr(w.url.find(':') + 1) : url.pathname));
    location->set("search", str(opaque ? "" : url.search()));
    location->set("hash", str(opaque ? "" : url.hash()));
    info->set("location", Value::object(location));

    // navigator: the page's values, read once
    Object* navigator = plain();
    Value pageNavigator = pageVm_->getGlobal("navigator");
    const char* names[] = {"userAgent", "appName", "appVersion", "appCodeName", "platform", "product",
                           "vendor", "language", "hardwareConcurrency", "onLine", "deviceMemory"};
    for (const char* name : names) {
        Value value;
        if (pageNavigator.isObject()) {
            Value thrown;
            catchAsValue(pageVm_, [&] { value = pageVm_->getMember(pageNavigator, name); }, thrown);
        }
        if (value.isString()) navigator->set(name, str(value.toString()));
        else if (value.isNumber() || value.isBoolean()) navigator->set(name, value);
    }
    if (!navigator->get("hardwareConcurrency").isNumber()) navigator->set("hardwareConcurrency", Value::number(std::max(1u, std::thread::hardware_concurrency())));
    if (!navigator->get("onLine").isBoolean()) navigator->set("onLine", Value::boolean(true));
    auto* languages = new Array();
    Value pageLanguages;
    if (pageNavigator.isObject()) {
        Value thrown;
        catchAsValue(pageVm_, [&] { pageLanguages = pageVm_->getMember(pageNavigator, "languages"); }, thrown);
    }
    if (pageLanguages.isObject() && pageLanguages.asObject()->isArray()) {
        for (size_t i = 0; i < pageLanguages.asObject()->length(); ++i) {
            languages->push(str(pageLanguages.asObject()->get(static_cast<uint32_t>(i)).toString()));
        }
    } else if (navigator->get("language").isString()) {
        languages->push(navigator->get("language"));
    }
    navigator->set("languages", Value::object(languages));
    info->set("navigator", Value::object(navigator));
    return info;
}

void WorkerHost::installNatives(WorkerInstance& w) {
    VM* vm = w.vm.get();
    WorkerInstance* worker = &w;
    auto global = [vm](const char* name, size_t arity, NativeFn fn) {
        vm->setGlobal(name, Value::object(createNativeFunction(name, std::move(fn), arity)));
    };

    w.hooks = new Object();
    w.hooks->setPrototype(vm->intrinsic(VM::Intrinsic::Object));
    vm->setGlobal("__zepraWorker", Value::object(w.hooks));
    w.hooks->set("info", Value::object(workerInfo(w)));

    global("__zepraDefineGlobal", 2, [vm](Context*, const std::vector<Value>& args) -> Value {
        if (args.size() >= 2) vm->setGlobal(args[0].toString(), args[1]);
        return Value::undefined();
    });

    // As if the value had been thrown and nobody caught it. The browser's own
    // scripts have a name for it that no page script replaces
    global("reportError", 1, [this, worker, vm](Context*, const std::vector<Value>& args) -> Value {
        if (args.empty()) throw JSError("TypeError", "Failed to execute 'reportError' on 'WorkerGlobalScope': 1 argument required, but only 0 present.");
        reportError(*worker, args[0], "", vm->wasThrownMuted(args[0]) || vm->runsMutedScript());
        return Value::undefined();
    });
    global("__zepraReportThrown", 1, [this, worker, vm](Context*, const std::vector<Value>& args) -> Value {
        const Value thrown = args.empty() ? Value::undefined() : args[0];
        reportError(*worker, thrown, "", vm->wasThrownMuted(thrown));
        return Value::undefined();
    });

    global("postMessage", 2, [worker](Context*, const std::vector<Value>& args) -> Value {
        if (args.empty()) {
            throw JSError("TypeError", "Failed to execute 'postMessage' on 'DedicatedWorkerGlobalScope': 1 argument required, but only 0 present.");
        }
        PortMessage data = worker->messaging->send(args[0], args.size() > 1 ? args[1] : Value::undefined(),
                                                   "Failed to execute 'postMessage' on 'DedicatedWorkerGlobalScope': ");
        if (worker->terminated) return Value::undefined();
        ToPage item;
        item.data = std::move(data);
        worker->outbox.push_back(std::move(item));
        return Value::undefined();
    });

    global("close", 0, [worker](Context*, const std::vector<Value>&) -> Value {
        worker->closing = true;
        return Value::undefined();
    });

    global("importScripts", 1, [this, worker](Context*, const std::vector<Value>& args) -> Value {
        return importScripts(*worker, args);
    });

    // Timers: the callback (and its arguments) live in hooks["t<id>"]
    auto schedule = [worker](const std::vector<Value>& args, bool repeating) -> Value {
        if (args.empty()) return Value::number(0);
        const int id = worker->nextTimer++;
        int delay = args.size() > 1 ? static_cast<int>(args[1].toNumber()) : 0;
        if (!(delay >= 0)) delay = 0;
        auto* entry = new Array();
        entry->push(args[0]);
        for (size_t i = 2; i < args.size(); ++i) entry->push(args[i]);
        worker->hooks->set("t" + std::to_string(id), Value::object(entry));
        worker->timers.push_back({id, nowMs() + delay, delay, repeating});
        return Value::number(id);
    };
    auto clear = [worker](Context*, const std::vector<Value>& args) -> Value {
        if (args.empty()) return Value::undefined();
        const int id = static_cast<int>(args[0].toNumber());
        auto& timers = worker->timers;
        timers.erase(std::remove_if(timers.begin(), timers.end(), [id](const WorkerTimer& t) { return t.id == id; }),
                     timers.end());
        worker->hooks->deleteProperty("t" + std::to_string(id));
        return Value::undefined();
    };
    global("setTimeout", 2, [schedule](Context*, const std::vector<Value>& args) { return schedule(args, false); });
    global("setInterval", 2, [schedule](Context*, const std::vector<Value>& args) { return schedule(args, true); });
    global("clearTimeout", 1, clear);
    global("clearInterval", 1, clear);

    // console
    auto* consoleObj = new Object();
    consoleObj->setPrototype(vm->intrinsic(VM::Intrinsic::Object));
    for (const char* level : {"log", "info", "warn", "error", "debug", "trace", "dir", "dirxml", "table"}) {
        std::string lvl = level;
        std::string emitted = (lvl == "dir" || lvl == "dirxml" || lvl == "table") ? "log" : lvl;
        defineMethod(consoleObj, level, 0, [this, worker, emitted](Context*, const std::vector<Value>& args) -> Value {
            console(*worker, emitted, args);
            return Value::undefined();
        });
    }
    defineMethod(consoleObj, "assert", 0, [this, worker](Context*, const std::vector<Value>& args) -> Value {
        if (!args.empty() && args[0].isTruthy()) return Value::undefined();
        std::vector<Value> rest(args.size() > 1 ? args.begin() + 1 : args.end(), args.end());
        if (rest.empty() || !rest[0].isString()) rest.insert(rest.begin(), str("Assertion failed"));
        else rest[0] = str("Assertion failed: " + rest[0].toString());
        console(*worker, "error", rest);
        return Value::undefined();
    });
    for (const char* group : {"group", "groupCollapsed"}) {
        defineMethod(consoleObj, group, 0, [this, worker](Context*, const std::vector<Value>& args) -> Value {
            console(*worker, "group", args.empty() ? std::vector<Value>{str("console.group")} : args);
            worker->consoleDepth++;
            return Value::undefined();
        });
    }
    defineMethod(consoleObj, "groupEnd", 0, [worker](Context*, const std::vector<Value>&) -> Value {
        if (worker->consoleDepth > 0) worker->consoleDepth--;
        return Value::undefined();
    });
    auto label = [](const std::vector<Value>& args) { return args.empty() || args[0].isUndefined() ? std::string("default") : args[0].toString(); };
    defineMethod(consoleObj, "count", 0, [this, worker, label](Context*, const std::vector<Value>& args) -> Value {
        std::string l = label(args);
        console(*worker, "log", {str(l + ": " + std::to_string(++worker->consoleCounts[l]))});
        return Value::undefined();
    });
    defineMethod(consoleObj, "countReset", 0, [worker, label](Context*, const std::vector<Value>& args) -> Value {
        worker->consoleCounts[label(args)] = 0;
        return Value::undefined();
    });
    defineMethod(consoleObj, "time", 0, [worker, label](Context*, const std::vector<Value>& args) -> Value {
        worker->consoleTimers[label(args)] = nowMs();
        return Value::undefined();
    });
    for (const char* name : {"timeEnd", "timeLog"}) {
        bool end = std::string(name) == "timeEnd";
        defineMethod(consoleObj, name, 0, [this, worker, label, end](Context*, const std::vector<Value>& args) -> Value {
            std::string l = label(args);
            auto it = worker->consoleTimers.find(l);
            if (it == worker->consoleTimers.end()) return Value::undefined();
            char text[64];
            std::snprintf(text, sizeof(text), "%.3f ms", nowMs() - it->second);
            console(*worker, "log", {str(l + ": " + text)});
            if (end) worker->consoleTimers.erase(it);
            return Value::undefined();
        });
    }
    defineMethod(consoleObj, "clear", 0, [](Context*, const std::vector<Value>&) -> Value { return Value::undefined(); });
    vm->setGlobal("console", Value::object(consoleObj));

    // crypto.getRandomValues / randomUUID
    auto* cryptoObj = new Object();
    cryptoObj->setPrototype(vm->intrinsic(VM::Intrinsic::Object));
    defineMethod(cryptoObj, "getRandomValues", 1, [](Context*, const std::vector<Value>& args) -> Value {
        auto* view = args.empty() || !args[0].isObject() ? nullptr : dynamic_cast<B::TypedArrayObject*>(args[0].asObject());
        if (!view) {
            throw JSError("TypeError", "Failed to execute 'getRandomValues' on 'Crypto': parameter 1 is not of type 'ArrayBufferView'.");
        }
        if (view->byteLength() > 65536) {
            throw JSError("RangeError", "Failed to execute 'getRandomValues' on 'Crypto': The ArrayBufferView's byte length exceeds 65536.");
        }
        static thread_local std::random_device device;
        uint8_t* data = view->data();
        for (size_t i = 0; i < view->byteLength(); ++i) data[i] = static_cast<uint8_t>(device() & 0xFF);
        return args[0];
    });
    defineMethod(cryptoObj, "randomUUID", 0, [](Context*, const std::vector<Value>&) -> Value {
        static thread_local std::random_device device;
        unsigned char b[16];
        for (auto& byte : b) byte = static_cast<unsigned char>(device() & 0xFF);
        b[6] = static_cast<unsigned char>((b[6] & 0x0F) | 0x40);
        b[8] = static_cast<unsigned char>((b[8] & 0x3F) | 0x80);
        char text[37];
        std::snprintf(text, sizeof(text), "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                      b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
        return str(text);
    });
    vm->setGlobal("crypto", Value::object(cryptoObj));

    // Hooks the worker's scripts use
    defineMethod(w.hooks, "now", 0, [worker](Context*, const std::vector<Value>&) -> Value {
        return Value::number(nowMs() - worker->timeOrigin);
    });
    defineMethod(w.hooks, "resolve", 1, [this, worker](Context*, const std::vector<Value>& args) -> Value {
        std::string reference = args.empty() ? std::string() : args[0].toString();
        std::string url = resolve(*worker, reference);
        if (url.empty()) throw JSError("TypeError", "Failed to parse URL from " + reference);
        return str(url);
    });
    // fetch(method, url, headers, body, callback): the response comes back
    // as a task (deliverNetwork)
    auto request = [](WorkerInstance& w, const std::vector<Value>& args) {
        FetchRequest req;
        req.method = args.size() > 0 ? args[0].toString() : "GET";
        req.url = args.size() > 1 ? args[1].toString() : "";
        if (args.size() > 2 && args[2].isObject() && args[2].asObject()->isArray()) {
            Object* list = args[2].asObject();
            for (size_t i = 0; i < list->length(); ++i) {
                Value pair = list->get(static_cast<uint32_t>(i));
                if (!pair.isObject()) continue;
                req.headers.emplace_back(pair.asObject()->get(static_cast<uint32_t>(0)).toString(),
                                         pair.asObject()->get(static_cast<uint32_t>(1)).toString());
            }
        }
        if (args.size() > 3) {
            std::string contentType;
            extractBody(w.vm.get(), args[3], req.body, contentType);
            const bool named = std::any_of(req.headers.begin(), req.headers.end(), [](const auto& header) {
                return header.first.size() == 12 && strcasecmp(header.first.c_str(), "content-type") == 0;
            });
            if (!named && !contentType.empty()) req.headers.emplace_back("content-type", contentType);
        }
        return req;
    };
    defineMethod(w.hooks, "fetch", 5, [this, worker, request](Context*, const std::vector<Value>& args) -> Value {
        FetchRequest req = request(*worker, args);
        const int id = worker->nextFetch++;
        worker->hooks->set("f" + std::to_string(id), args.size() > 4 ? args[4] : Value::undefined());
        bool handled = false;
        FetchResponse immediate = immediateResponse(*worker, req.url, handled);
        if (handled) {
            std::lock_guard<std::mutex> lock(worker->network->mutex);
            worker->network->responses.emplace_back(id, std::move(immediate));
            return Value::undefined();
        }
        FetchHandler handler = hooks_.fetchHandler ? hooks_.fetchHandler() : FetchHandler();
        if (!handler) {
            FetchResponse failed;
            failed.error = "no fetch handler";
            std::lock_guard<std::mutex> lock(worker->network->mutex);
            worker->network->responses.emplace_back(id, std::move(failed));
            return Value::undefined();
        }
        std::shared_ptr<NetworkInbox> inbox = worker->network;
        handler(req, [inbox, id](FetchResponse response) {
            {
                std::lock_guard<std::mutex> lock(inbox->mutex);
                inbox->responses.emplace_back(id, std::move(response));
            }
            wakeMainThread();
        });
        return Value::undefined();
    });
    // fetchSync(method, url, headers, body): synchronous XMLHttpRequest
    defineMethod(w.hooks, "fetchSync", 4, [this, worker, request](Context*, const std::vector<Value>& args) -> Value {
        FetchRequest req = request(*worker, args);
        bool handled = false;
        FetchResponse response = immediateResponse(*worker, req.url, handled);
        if (!handled) {
            FetchHandler handler = hooks_.fetchHandler ? hooks_.fetchHandler() : FetchHandler();
            if (!handler) {
                response.error = "no fetch handler";
            } else {
                struct Slot { std::mutex m; std::condition_variable cv; bool done = false; FetchResponse r; };
                auto slot = std::make_shared<Slot>();
                handler(req, [slot](FetchResponse r) {
                    std::lock_guard<std::mutex> lock(slot->m);
                    slot->r = std::move(r);
                    slot->done = true;
                    slot->cv.notify_all();
                });
                std::unique_lock<std::mutex> lock(slot->m);
                if (slot->cv.wait_for(lock, std::chrono::milliseconds(kSyncFetchTimeoutMs), [&] { return slot->done; })) {
                    response = std::move(slot->r);
                } else {
                    response.error = "timed out";
                }
            }
        }
        return makeResponseObject(*worker, std::move(response));
    });

    // import(): resolved synchronously (the module is fetched on the spot)
    global(" import()", 1, [this, worker](Context*, const std::vector<Value>& args) -> Value {
        std::string referrer = worker->url;
        if (args.size() > 1 && args[1].isObject()) {
            Value url = args[1].asObject()->get("url");
            if (url.isString()) referrer = url.toString();
        }
        Value ns, thrown;
        bool ok = catchAsValue(worker->vm.get(), [&] {
            ns = importModule(*worker, args.empty() ? std::string("undefined") : args[0].toString(), referrer);
        }, thrown);
        return Value::object(ok ? Promise::resolved(ns) : Promise::rejected(thrown));
    });
}

void WorkerHost::evaluateInternal(WorkerInstance& w, const std::string& code, const char* name) {
    std::string syntaxError;
    WorkerRunGuard guard(w.vm.get());
    ExecutionResult result = compileAndRun(w, code, name, syntaxError);
    if (!syntaxError.empty() || result.status != ExecutionResult::Status::Success) {
        std::cerr << "[Workers] " << name << " failed: " << (syntaxError.empty() ? result.error : syntaxError) << std::endl;
    }
}

ExecutionResult WorkerHost::compileAndRun(WorkerInstance& w, const std::string& code, const std::string& name,
                                          std::string& syntaxError, bool mutedErrors) {
    ExecutionResult result;
    auto sourceCode = Frontend::SourceCode::fromString(code, name);
    Frontend::Parser parser(sourceCode.get());
    auto ast = parser.parseProgram();
    if (parser.hasErrors()) {
        syntaxError = parser.errors().front();
        return result;
    }
    Bytecode::BytecodeGenerator generator;
    generator.setSource(name, 1, mutedErrors);
    auto chunk = generator.compile(ast.get());
    if (generator.hasErrors() || !chunk) {
        syntaxError = generator.errors().empty() ? std::string("Bytecode generation failed") : generator.errors().front();
        return result;
    }
    result = w.vm->execute(chunk.get());
    w.vm->retainChunk(std::move(chunk));
    return result;
}

void WorkerHost::runTask(WorkerInstance& w, const std::function<void()>& task) {
    if (!w.vm) return;
    VM* vm = w.vm.get();
    {
        VM::HostScope realm(*vm);
        WorkerRunGuard guard(vm);
        try {
            task();
        } catch (const ThrownException& e) {
            reportError(w, e.value(), "", e.muted());
        } catch (const JSError& e) {
            reportError(w, Value::undefined(), "Uncaught " + e.type() + ": " + e.what());
        } catch (const std::exception& e) {
            reportError(w, Value::undefined(), std::string("Uncaught ") + e.what());
            if (vm->isTerminationRequested()) vm->discardJobs();
        }
        try {
            vm->runMicrotasks();
        } catch (const std::exception& e) {
            reportError(w, Value::undefined(), std::string("Uncaught ") + e.what());
        }
    }
    finishTask(w);
}

void WorkerHost::finishTask(WorkerInstance& w) {
    if (!w.closing || w.state == WorkerInstance::State::Closed) return;
    // close(): the worker's queued work is dropped; what it posted still arrives
    w.state = WorkerInstance::State::Closed;
    w.timers.clear();
    w.tasks.clear();
    w.inbox.clear();
    if (w.messaging) w.messaging->leave();
}

void WorkerHost::reportError(WorkerInstance& w, const Value& thrown, const std::string& text, bool muted) {
    std::string message = text;
    std::string filename = w.url;
    int line = 0, column = 0;
    if (message.empty()) {
        if (thrown.isObject() && !thrown.isBigInt()) {
            const Value name = Zepra::Runtime::dataPropertyOf(thrown, "name"), msg = Zepra::Runtime::dataPropertyOf(thrown, "message"),
                        stack = Zepra::Runtime::dataPropertyOf(thrown, "stack");
            message = "Uncaught " + (name.isUndefined() ? std::string("Error") : name.toString()) +
                      (msg.isUndefined() || msg.toString().empty() ? std::string() : ": " + msg.toString());
            if (stack.isString()) stackTop(stack.toString(), filename, line, column);
        } else {
            message = "Uncaught " + thrown.toString();
        }
    }
    Value error = thrown.isUndefined() ? Value::null() : thrown;
    if (muted) {
        // As the page's own handlers get it (ScriptContext::pageHandlesError)
        if (hooks_.console) {
            ConsoleMessage m;
            m.level = "error";
            m.text = message;
            m.sourceUrl = filename;
            m.sourceLine = static_cast<uint32_t>(line);
            hooks_.console(std::move(m));
        }
        message = "Script error.";
        filename.clear();
        line = column = 0;
        error = Value::null();
    }
    // The worker's own onerror and error listeners first (HTML "report an exception")
    bool handled = false;
    Value onerror = w.hooks ? w.hooks->get("onerror") : Value::undefined();
    if (isFunction(onerror) && w.vm) {
        Value ignored;
        catchAsValue(w.vm.get(), [&] {
            handled = callValue(w.vm.get(), onerror, Value::undefined(),
                                {str(message), str(filename), Value::number(line), Value::number(column), error}).isTruthy();
        }, ignored);
    }
    if (handled || w.terminated) return;
    ToPage item;
    item.kind = ToPage::Kind::Error;
    item.message = message;
    item.filename = filename;
    item.line = line;
    item.column = column;
    w.outbox.push_back(std::move(item));
}

void WorkerHost::runTimers(WorkerInstance& w, std::chrono::steady_clock::time_point deadline) {
    if (w.timers.empty()) return;
    const double now = nowMs();
    std::vector<int> due;
    for (const auto& t : w.timers) {
        if (now >= t.due) due.push_back(t.id);
    }
    std::sort(due.begin(), due.end(), [&w](int a, int b) {
        auto find = [&w](int id) {
            return std::find_if(w.timers.begin(), w.timers.end(), [id](const WorkerTimer& t) { return t.id == id; });
        };
        auto ia = find(a), ib = find(b);
        return ia->due != ib->due ? ia->due < ib->due : a < b;
    });
    for (int id : due) {
        if (w.closing || w.terminated) return;
        auto it = std::find_if(w.timers.begin(), w.timers.end(), [id](const WorkerTimer& t) { return t.id == id; });
        if (it == w.timers.end()) continue;   // cleared by an earlier callback
        const std::string key = "t" + std::to_string(id);
        Value entry = w.hooks->get(key);
        if (it->repeating) {
            it->due = now + std::max(it->delay, 1);
        } else {
            w.timers.erase(it);
            w.hooks->deleteProperty(key);
        }
        if (!entry.isObject()) continue;
        Object* list = entry.asObject();
        Value callback = list->get(static_cast<uint32_t>(0));
        std::vector<Value> args;
        for (size_t i = 1; i < list->length(); ++i) args.push_back(list->get(static_cast<uint32_t>(i)));
        runTask(w, [&] {
            if (isFunction(callback)) {
                callValue(w.vm.get(), callback, Value::object(w.scope), args);
            } else if (callback.isString()) {
                std::string syntaxError;
                ExecutionResult result = compileAndRun(w, callback.toString(), w.url, syntaxError);
                if (!syntaxError.empty()) throw JSError("SyntaxError", syntaxError);
                if (result.status == ExecutionResult::Status::Exception) throw ThrownException(result.value, result.muted);
            }
        });
        if (std::chrono::steady_clock::now() > deadline) break;   // the rest stays due
    }
}

void WorkerHost::runPostedTasks(WorkerInstance& w, std::chrono::steady_clock::time_point deadline) {
    size_t count = w.tasks.size();   // tasks posted meanwhile wait for the next pump
    while (count-- > 0 && !w.tasks.empty() && !w.closing && !w.terminated) {
        const std::function<void()> task = std::move(w.tasks.front());
        w.tasks.pop_front();
        runTask(w, task);
        if (std::chrono::steady_clock::now() > deadline) break;
    }
}

void WorkerHost::deliverNetwork(WorkerInstance& w) {
    std::vector<std::pair<int, FetchResponse>> arrived;
    {
        std::lock_guard<std::mutex> lock(w.network->mutex);
        arrived.swap(w.network->responses);
    }
    for (auto& [id, response] : arrived) {
        if (w.closing || w.terminated) return;
        const std::string key = "f" + std::to_string(id);
        Value callback = w.hooks->get(key);
        w.hooks->deleteProperty(key);
        if (!isFunction(callback)) continue;
        runTask(w, [&] {
            Value result = makeResponseObject(w, std::move(response));
            callValue(w.vm.get(), callback, Value::undefined(), {result});
        });
    }
}

void WorkerHost::deliverInbox(WorkerInstance& w, std::chrono::steady_clock::time_point deadline) {
    while (!w.inbox.empty() && !w.closing && !w.terminated) {
        const PortMessage data = std::move(w.inbox.front());
        w.inbox.pop_front();
        runTask(w, [&] {
            Value dispatch = w.hooks->get("dispatch");
            if (!isFunction(dispatch)) return;
            std::vector<Value> args;
            {
                CellHeap::Hold hold;
                MessagingRealm::Received made;
                Value thrown;
                const bool ok = catchAsValue(w.vm.get(), [&] { made = w.messaging->receive(data); }, thrown);
                args = {str(ok ? "message" : "messageerror"), made.data, ok ? made.ports : Value::object(new Array())};
            }
            callValue(w.vm.get(), dispatch, Value::undefined(), args);
        });
        if (std::chrono::steady_clock::now() > deadline) break;
    }
}

Value WorkerHost::makeResponseObject(WorkerInstance& w, FetchResponse response) {
    VM* vm = w.vm.get();
    auto* res = new Object();
    res->setPrototype(vm->intrinsic(VM::Intrinsic::Object));
    if (!response.error.empty()) {
        res->set("error", str(response.error));
        return Value::object(res);
    }
    auto body = std::make_shared<std::string>(std::move(response.body));
    res->set("status", Value::number(response.status));
    res->set("statusText", str(response.statusText));
    res->set("url", str(response.url));
    res->set("size", Value::number(static_cast<double>(body->size())));
    auto* headers = new Array();
    for (const auto& [name, value] : response.headers) {
        auto* pair = new Array();
        pair->push(str(name));
        pair->push(str(value));
        headers->push(Value::object(pair));
    }
    res->set("headers", Value::object(headers));
    defineMethod(res, "text", 0, [body](Context*, const std::vector<Value>&) -> Value { return str(*body); });
    defineMethod(res, "buffer", 0, [body, vm](Context*, const std::vector<Value>&) -> Value {
        auto* buffer = new B::ArrayBufferObject(body->size());
        if (!body->empty()) std::memcpy(buffer->data(), body->data(), body->size());
        buffer->setPrototype(realmPrototype(vm, "ArrayBuffer"));
        return Value::object(buffer);
    });
    return Value::object(res);
}

// data: URLs and blob: URLs answer at once, without the network
FetchResponse WorkerHost::immediateResponse(WorkerInstance& w, const std::string& url, bool& handled) {
    FetchResponse response;
    handled = false;
    std::string body, type;
    if (startsWith(url, "data:")) {
        handled = true;
        if (!decodeDataUrl(url, body, type)) {
            response.error = "malformed data: URL";
            return response;
        }
    } else if (startsWith(url, "blob:")) {
        handled = true;
        if (!readBlobUrl(w.vm.get(), url, body, type) && !readBlobUrl(pageVm_, url, body, type)) {
            response.error = "blob URL not found";
            return response;
        }
    } else {
        return response;
    }
    response.status = 200;
    response.statusText = "OK";
    response.url = url;
    response.body = std::move(body);
    response.headers.emplace_back("content-type", type);
    return response;
}

ScriptFetchResult WorkerHost::fetchSync(WorkerInstance& w, const std::string& url,
                                        const std::function<ScriptFetcher()>& from) {
    ScriptFetchResult result;
    std::string type;
    if (startsWith(url, "blob:")) {
        result.ok = readBlobUrl(w.vm.get(), url, result.body, type) || readBlobUrl(pageVm_, url, result.body, type);
        if (!result.ok) result.error = "blob URL not found";
        return result;
    }
    if (startsWith(url, "data:")) {
        result.ok = decodeDataUrl(url, result.body, type);
        if (!result.ok) result.error = "malformed data: URL";
        return result;
    }
    ScriptFetcher fetcher = from ? from() : ScriptFetcher();
    if (!fetcher) {
        result.error = "no script fetcher";
        return result;
    }
    auto slot = std::make_shared<ScriptFetchSlot>();
    fetcher(url, [slot](ScriptFetchResult r) {
        std::lock_guard<std::mutex> lock(slot->mutex);
        slot->result = std::move(r);
        slot->done = true;
        slot->ready.notify_all();
    });
    std::unique_lock<std::mutex> lock(slot->mutex);
    if (!slot->ready.wait_for(lock, std::chrono::milliseconds(kSyncFetchTimeoutMs), [&] { return slot->done; })) {
        result.error = "timed out";
        return result;
    }
    return std::move(slot->result);
}

void WorkerHost::console(WorkerInstance& w, const std::string& level, const std::vector<Value>& args, size_t skip) {
    if (!hooks_.console) return;
    std::vector<Value> shown(args.begin() + std::min(skip, args.size()), args.end());
    ConsoleMessage m;
    m.level = level;
    m.values = formatArguments(shown);
    m.text = previewText(m.values);
    m.depth = w.consoleDepth;
    auto stack = w.vm->callStack(1);
    if (!stack.empty() && !stack[0].file.empty()) {
        m.sourceUrl = stack[0].file;
        m.sourceLine = stack[0].line;
        m.source = stack[0].file + (stack[0].line ? ":" + std::to_string(stack[0].line) : "");
    } else {
        m.sourceUrl = w.url;
    }
    hooks_.console(std::move(m));
}

Value WorkerHost::importScripts(WorkerInstance& w, const std::vector<Value>& args) {
    VM* vm = w.vm.get();
    if (w.module) throw JSError("TypeError", "Failed to execute 'importScripts' on 'WorkerGlobalScope': Module scripts don't support importScripts().");
    // Every URL is resolved before any is fetched, then they run in order
    std::vector<std::string> urls;
    for (const Value& arg : args) {
        std::string reference = arg.toString();
        std::string url = resolve(w, reference);
        if (url.empty()) {
            throwDomException(vm, "SyntaxError", "Failed to execute 'importScripts' on 'WorkerGlobalScope': The URL '" +
                                                     reference + "' is invalid.");
        }
        urls.push_back(url);
    }
    for (const std::string& url : urls) {
        ScriptFetchResult fetched = fetchSync(w, url, hooks_.scriptFetcher);
        if (!fetched.ok) {
            throwDomException(vm, "NetworkError", "Failed to execute 'importScripts' on 'WorkerGlobalScope': The script at '" +
                                                      url + "' failed to load.");
        }
        std::string syntaxError;
        ExecutionResult result = compileAndRun(w, fetched.body, url, syntaxError, fetched.mutedErrors);
        if (fetched.mutedErrors && (!syntaxError.empty() || result.status != ExecutionResult::Status::Success)) {
            // What went wrong in another site's script is not the worker's to
            // read (HTML "run a classic script", rethrow errors): the console has it
            if (vm->isTerminationRequested()) throw std::runtime_error(result.error);
            console(w, "error", {str(syntaxError.empty() ? result.error : "Uncaught SyntaxError: " + syntaxError)}, 0);
            throwDomException(vm, "NetworkError", "Failed to execute 'importScripts' on 'WorkerGlobalScope': The script at '" +
                                                      url + "' failed.");
        }
        if (!syntaxError.empty()) throw JSError("SyntaxError", syntaxError + " (in " + url + ")");
        if (result.status == ExecutionResult::Status::Exception) throw ThrownException(result.value, result.muted);
        if (result.status == ExecutionResult::Status::Error) throw JSError("Error", result.error);
    }
    return Value::undefined();
}

Value WorkerHost::importModule(WorkerInstance& w, const std::string& specifier, const std::string& referrer) {
    bool relative = startsWith(specifier, "/") || startsWith(specifier, "./") || startsWith(specifier, "../");
    PageUrl parsed = PageUrl::parse(specifier);
    if (!relative && !parsed.valid && !startsWith(specifier, "blob:") && !startsWith(specifier, "data:")) {
        throw JSError("TypeError", "Failed to resolve module specifier \"" + specifier +
                                   "\". Relative references must start with either \"/\", \"./\", or \"../\".");
    }
    std::string url = stripFragment(resolveAgainst(referrer, page_.baseUrl(), specifier));
    if (url.empty()) throw JSError("TypeError", "Failed to resolve module specifier \"" + specifier + "\"");
    auto loaded = w.modules.find(url);
    if (loaded != w.modules.end()) {
        auto error = w.moduleErrors.find(url);
        if (error != w.moduleErrors.end()) throw ThrownException(error->second);
        return Value::object(loaded->second);
    }
    ScriptFetchResult fetched = fetchSync(w, url, hooks_.moduleFetcher);
    if (!fetched.ok) throw JSError("TypeError", "Failed to fetch dynamically imported module: " + url);
    return loadModule(w, url, fetched.body);
}

// The same scheme as the page's modules (script_modules.cpp): the chunk
// evaluates to a module function, called with import, export and import.meta
Value WorkerHost::loadModule(WorkerInstance& w, const std::string& url, const std::string& source) {
    VM* vm = w.vm.get();
    auto* ns = new Object();
    ns->setPrototype(nullptr);
    w.modules[url] = ns;
    w.hooks->set("module " + url, Value::object(ns));
    auto fail = [&](const Value& error) {
        w.moduleErrors[url] = error;
        w.hooks->set("module error " + url, error);
        throw ThrownException(error);
    };
    auto sourceCode = Frontend::SourceCode::fromString(source, url);
    Frontend::Parser parser(sourceCode.get(), Frontend::Parser::Goal::Module);
    auto ast = parser.parseProgram();
    if (parser.hasErrors()) fail(vm->newError("SyntaxError", parser.errors().front() + " (in module " + url + ")"));
    Bytecode::BytecodeGenerator generator;
    generator.setSource(url, 1);
    auto chunk = generator.compileModule(ast.get());
    if (generator.hasErrors() || !chunk) {
        fail(vm->newError("SyntaxError", (generator.errors().empty() ? std::string("module compilation failed")
                                                                     : generator.errors().front()) + " (in module " + url + ")"));
    }
    ExecutionResult compiled = vm->execute(chunk.get());
    vm->retainChunk(std::move(chunk));
    if (compiled.status != ExecutionResult::Status::Success || !compiled.value.isObject()) {
        fail(vm->newError("Error", "module instantiation failed: " + compiled.error));
    }
    WorkerInstance* worker = &w;
    auto* importFn = createNativeFunction("import", [this, worker, url](Context*, const std::vector<Value>& args) -> Value {
        return importModule(*worker, args.empty() ? std::string() : args[0].toString(), url);
    }, 1);
    auto* exportFn = createNativeFunction("export", [ns](Context*, const std::vector<Value>& args) -> Value {
        if (args.size() < 2) return Value::undefined();
        std::string name = args[0].toString();
        if (name == "*") {
            if (!args[1].isObject()) return Value::undefined();
            Object* other = args[1].asObject();
            for (const std::string& key : other->getOwnPropertyNames()) {
                if (key == "default" || ns->hasOwnProperty(key)) continue;
                auto from = other->getOwnPropertyDescriptor(key);
                if (!from) continue;
                PropertyDescriptor desc;
                desc.getter = from->getter;
                desc.value = from->getter.isUndefined() ? from->value : Value::undefined();
                desc.attributes = PropertyAttribute::Enumerable;
                ns->defineProperty(key, desc);
            }
            return Value::undefined();
        }
        PropertyDescriptor desc;
        desc.getter = args[1];
        desc.attributes = PropertyAttribute::Enumerable;
        ns->defineProperty(name, desc);
        return Value::undefined();
    }, 2);
    auto* meta = new Object();
    meta->setPrototype(nullptr);
    meta->set("url", str(url));
    meta->set("resolve", Value::object(createNativeFunction("resolve",
        [this, worker, url](Context*, const std::vector<Value>& args) -> Value {
            return str(resolveAgainst(url, page_.baseUrl(), args.empty() ? std::string() : args[0].toString()));
        }, 1)));
    Value thrown;
    bool ok = catchAsValue(vm, [&] {
        callValue(vm, compiled.value, Value::undefined(),
                  {Value::object(importFn), Value::object(exportFn), Value::object(meta)});
    }, thrown);
    if (!ok) fail(thrown);
    return Value::object(ns);
}

// Structured clone for the other bindings (platform_apis_realm.hpp)
ClonedRecord serializeForRealms(VM* vm, const Value& value, const std::string& what,
                                const std::vector<Object*>& transferred, const CloneLimits* limits) {
    try {
        return std::make_shared<const Serialized>(Serializer(vm, transferred, limits).run(value));
    } catch (const DataCloneFailure& failure) {
        throwDomException(vm, "DataCloneError", what + failure.what);
    }
}

Value deserializeInRealm(VM* vm, const ClonedRecord& record, const std::vector<Value>& received) {
    if (!record) return Value::undefined();
    return Deserializer(vm, *record, received).run();
}

ClonedMessage encodeForBrowser(VM* vm, const Serialized& record, const std::string& what, const CloneLimits& limits) {
    EncodedClone made = encodeClone(record, limits);
    if (made.outcome != EncodedClone::Outcome::Ok) {
        throwDomException(vm, "DataCloneError", what + (made.outcome == EncodedClone::Outcome::TooLarge
                                                            ? kTooLarge
                                                            : "The value could not be cloned."));
    }
    return std::make_shared<const std::string>(std::move(made.bytes));
}

Value deserializeBytes(VM* vm, const ClonedMessage& bytes, const CloneLimits& limits) {
    Serialized record;
    if (!bytes || !decodeClone(*bytes, record, limits)) {
        throwDomException(vm, "DataCloneError", "The object could not be deserialized.");
    }
    return Deserializer(vm, record).run();
}

std::shared_ptr<WorkerHost> installWorkers(ScriptContext& page, WorkerHostHooks hooks) {
    auto host = std::make_shared<WorkerHost>(page, std::move(hooks));
    host->install();
    return host;
}

bool readInMemoryUrl(VM* vm, const std::string& url, std::string& body, std::string& mediaType) {
    if (startsWith(url, "blob:")) return readBlobUrl(vm, url, body, mediaType);
    return decodeDataUrl(url, body, mediaType);
}

} // namespace Zepra::WebCore
