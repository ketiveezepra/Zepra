// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file webcrypto_bindings.cpp
 * @brief crypto.subtle: the natives and the script over them (see
 *        webcrypto_bindings.hpp)
 */

#include "scripting/webcrypto_bindings.hpp"
#include "scripting/main_thread_wake.hpp"
#include "scripting/platform_apis_hub.hpp"
#include "scripting/webcrypto_algorithms.hpp"

#include "builtins/data_view.hpp"
#include "builtins/typed_array.hpp"
#include "runtime/execution/js_error.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <exception>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace Zepra::WebCore {

using namespace Zepra::Runtime;
namespace B = Zepra::Builtins;
namespace WC = Zepra::WebCore::WebCrypto;

namespace {

/// The natives reach the script as this global, which the script removes
const char* const kNativesName = "__zepraWebCrypto";
/// Slow operations of one realm that may be waiting or running at a time
constexpr size_t kMaxPendingJobs = 256;
/// Threads that run the slow operations of every realm
constexpr size_t kWorkThreads = 2;

// ----------------------------------------------------------------------------
// Script values
// ----------------------------------------------------------------------------

/// A CryptoKey: the script object that owns a key
class KeyObject final : public Object {
public:
    WC::KeyPtr key;
};

Value str(const std::string& text) { return Value::string(new String(text)); }

Object* plainObject(VM* vm) {
    auto* object = new Object();
    object->setPrototype(vm->intrinsic(VM::Intrinsic::Object));
    return object;
}

/// `prototype` of the global constructor `name` in `vm`'s realm; null when missing
Object* realmPrototype(VM* vm, const char* name) {
    Value ctor = vm->getGlobal(name);
    if (!ctor.isObject()) return nullptr;
    Value proto = ctor.asObject()->get("prototype");
    return proto.isObject() ? proto.asObject() : nullptr;
}

B::ArrayBufferObject* newBuffer(VM* vm, WC::Bytes bytes) {
    auto* buffer = new B::ArrayBufferObject(std::move(bytes));
    if (Object* proto = realmPrototype(vm, "ArrayBuffer")) buffer->setPrototype(proto);
    return buffer;
}

void defineMethod(Object* target, const char* name, size_t arity, NativeFn fn) {
    PropertyDescriptor desc;
    desc.value = Value::object(createNativeFunction(name, std::move(fn), arity));
    desc.attributes = PropertyAttribute::Writable | PropertyAttribute::Configurable;
    target->defineProperty(name, desc);
}

[[noreturn]] void typeError(const std::string& message) { throw WC::CryptoError{"TypeError", message}; }

/// The bytes of a BufferSource as they are now; false for any other value.
/// A view whose buffer is detached or was shrunk below it has no bytes.
bool bytesOf(const Value& value, WC::Bytes& out) {
    out.clear();
    if (!value.isObject()) return false;
    Object* object = value.asObject();
    if (auto* buffer = dynamic_cast<B::ArrayBufferObject*>(object)) {
        if (buffer->byteLength()) out.assign(buffer->data(), buffer->data() + buffer->byteLength());
        return true;
    }
    const B::ArrayBufferObject* buffer = nullptr;
    size_t offset = 0, length = 0;
    if (auto* view = dynamic_cast<B::TypedArrayObject*>(object)) {
        buffer = view->buffer();
        offset = view->byteOffset();
        length = view->byteLength();
    } else if (auto* dataView = dynamic_cast<B::DataViewObject*>(object)) {
        buffer = dataView->buffer();
        offset = dataView->byteOffset();
        length = dataView->byteLength();
    } else {
        return false;
    }
    if (buffer && length && offset <= buffer->byteLength() && length <= buffer->byteLength() - offset) {
        out.assign(buffer->data() + offset, buffer->data() + offset + length);
    }
    return true;
}

/// An own member of an object the script filled in. What the page put on
/// Object.prototype is not a member of a request or a normalized algorithm.
Value member(Object* object, const char* name) {
    const std::string key(name);
    return object->hasOwnProperty(key) ? object->get(key) : Value::undefined();
}

/// A member the script wrote as a number: empty when it is absent
std::optional<uint32_t> numberMember(Object* object, const char* name) {
    Value value = member(object, name);
    if (!value.isNumber()) return std::nullopt;
    const double number = value.toNumber();
    if (!(number >= 0)) return 0u;
    if (number >= 4294967295.0) return 4294967295u;
    return static_cast<uint32_t>(number);
}

/// A BufferSource member; left empty when the member is absent
void bytesMember(Object* object, const char* name, WC::Bytes& out) {
    Value value = member(object, name);
    if (value.isUndefined()) return;
    if (!bytesOf(value, out)) typeError(std::string("The '") + name + "' member is not a BufferSource");
}

WC::KeyPtr keyOf(const Value& value, const char* what) {
    auto* object = value.isObject() ? dynamic_cast<KeyObject*>(value.asObject()) : nullptr;
    if (!object || !object->key) typeError(std::string(what) + " is not a CryptoKey");
    return object->key;
}

/// A normalized algorithm as the script hands it over: a plain object whose
/// `name` is a registered name and whose other members are converted already
WC::Params paramsOf(const Value& value, const char* what) {
    if (!value.isObject()) typeError(std::string(what) + " is missing");
    Object* object = value.asObject();
    WC::Params params;
    Value name = member(object, "name");
    params.algorithm = name.isString() ? WC::algorithmByName(name.toString()) : WC::Algorithm::None;
    if (params.algorithm == WC::Algorithm::None) {
        throw WC::CryptoError{"NotSupportedError", "Unrecognized algorithm name"};
    }
    Value hash = member(object, "hash");
    if (hash.isString()) {
        params.hash = WC::hashOf(WC::algorithmByName(hash.toString()));
        if (params.hash == WC::Hash::None) throw WC::CryptoError{"NotSupportedError", "Unrecognized hash algorithm"};
    }
    Value curve = member(object, "namedCurve");
    if (curve.isString()) {
        params.curve = WC::curveByName(curve.toString());
        if (params.curve == WC::Curve::None) throw WC::CryptoError{"NotSupportedError", "Unrecognized named curve"};
    }
    params.length = numberMember(object, "length");
    params.tagLength = numberMember(object, "tagLength");
    params.iterations = numberMember(object, "iterations").value_or(0);
    params.saltLength = numberMember(object, "saltLength").value_or(0);
    params.modulusLength = numberMember(object, "modulusLength").value_or(0);
    bytesMember(object, "iv", params.iv);
    if (params.algorithm == WC::Algorithm::AesCtr) bytesMember(object, "counter", params.iv);
    bytesMember(object, "additionalData", params.additionalData);
    bytesMember(object, "salt", params.salt);
    bytesMember(object, "info", params.info);
    bytesMember(object, "label", params.label);
    bytesMember(object, "publicExponent", params.publicExponent);
    Value other = member(object, "public");
    if (!other.isUndefined()) params.publicKey = keyOf(other, "The 'public' member");
    return params;
}

uint32_t usagesOf(const Value& value) {
    if (!value.isObject()) typeError("The key usages are not a sequence");
    Object* list = value.asObject();
    uint32_t usages = 0;
    const size_t count = list->length();
    for (size_t i = 0; i < count; ++i) {
        const std::string name = list->get(static_cast<uint32_t>(i)).toString();
        const uint32_t bit = WC::usageByName(name);
        if (!bit) typeError("'" + name + "' is not a key usage");
        usages |= bit;
    }
    return usages;
}

/// A JsonWebKey as the script hands it over: its string members as strings,
/// key_ops as an array of strings, ext as a boolean
WC::Jwk jwkOf(const Value& value) {
    if (!value.isObject()) typeError("The key data is not a JsonWebKey");
    Object* object = value.asObject();
    WC::Jwk jwk;
    for (const std::string& name : WC::jwkStringMembers()) {
        Value text = member(object, name.c_str());
        if (text.isString()) jwk.set(name, text.toString());
    }
    Value ops = member(object, "key_ops");
    if (ops.isObject()) {
        std::vector<std::string> names;
        const size_t count = ops.asObject()->length();
        for (size_t i = 0; i < count; ++i) names.push_back(ops.asObject()->get(static_cast<uint32_t>(i)).toString());
        jwk.keyOps = std::move(names);
    }
    Value ext = member(object, "ext");
    if (ext.isBoolean()) jwk.ext = ext.asBoolean();
    jwk.hasOth = !member(object, "oth").isUndefined();
    return jwk;
}

// ----------------------------------------------------------------------------
// One call of a SubtleCrypto method, without script values
// ----------------------------------------------------------------------------

enum class Operation {
    Digest, GenerateKey, ImportKey, ExportKey, Sign, Verify, Encrypt, Decrypt,
    DeriveBits, DeriveKey, WrapKey, UnwrapKey,
};

struct OperationName {
    const char* name;
    Operation operation;
};

constexpr OperationName kOperations[] = {
    {"digest", Operation::Digest},         {"generateKey", Operation::GenerateKey},
    {"importKey", Operation::ImportKey},   {"exportKey", Operation::ExportKey},
    {"sign", Operation::Sign},             {"verify", Operation::Verify},
    {"encrypt", Operation::Encrypt},       {"decrypt", Operation::Decrypt},
    {"deriveBits", Operation::DeriveBits}, {"deriveKey", Operation::DeriveKey},
    {"wrapKey", Operation::WrapKey},       {"unwrapKey", Operation::UnwrapKey},
};

/// What a method was called with: copies, so that it can be run on any thread
struct Request {
    Operation operation = Operation::Digest;
    WC::Params algorithm;
    WC::Params second;        // deriveKey: the derived key's type; unwrapKey: the unwrapped key's algorithm
    WC::KeyPtr key;           // the key the operation works with
    WC::KeyPtr subject;       // wrapKey: the key to wrap
    WC::Bytes data;
    WC::Bytes signature;
    WC::KeyFormat format = WC::KeyFormat::Raw;
    WC::Jwk jwk;
    bool extractable = false;
    uint32_t usages = 0;
    std::optional<uint32_t> length;   // deriveBits

    ~Request() {
        // Input that may be a key (importKey, a password for PBKDF2)
        volatile uint8_t* p = data.data();
        for (size_t i = 0; i < data.size(); ++i) p[i] = 0;
    }
};

/// What an operation ends with
struct Outcome {
    enum class Kind { Error, Bytes, Flag, Key, Pair, Jwk } kind = Kind::Error;
    WC::CryptoError error;
    WC::Bytes bytes;
    bool flag = false;
    WC::KeyPtr key;
    WC::GeneratedKey pair;
    WC::Jwk jwk;
};

Outcome failure(std::string name, std::string message) {
    Outcome out;
    out.error = WC::CryptoError{std::move(name), std::move(message)};
    return out;
}

Outcome bytesOutcome(WC::Bytes bytes) {
    Outcome out;
    out.kind = Outcome::Kind::Bytes;
    out.bytes = std::move(bytes);
    return out;
}

Outcome keyOutcome(WC::KeyPtr key) {
    Outcome out;
    out.kind = Outcome::Kind::Key;
    out.key = std::move(key);
    return out;
}

/// Reads the request of `operation` from the object the script filled in.
/// Runs on the realm's thread; the bytes of every buffer are copied here.
Request requestOf(Operation operation, Object* from) {
    Request r;
    r.operation = operation;
    auto algorithm = [&] { r.algorithm = paramsOf(member(from, "algorithm"), "The algorithm"); };
    auto key = [&] { r.key = keyOf(member(from, "key"), "The key"); };
    auto data = [&](WC::Bytes& out, const char* name) {
        if (!bytesOf(member(from, name), out)) typeError("The data is not a BufferSource");
    };
    auto format = [&] {
        Value text = member(from, "format");
        std::optional<WC::KeyFormat> known = text.isString() ? WC::formatByName(text.toString()) : std::nullopt;
        if (!known) typeError("The key format is not one of raw, spki, pkcs8 and jwk");
        r.format = *known;
    };
    auto keyOptions = [&] {
        r.extractable = member(from, "extractable").toBoolean();
        r.usages = usagesOf(member(from, "usages"));
    };

    switch (operation) {
        case Operation::Digest:
            algorithm();
            data(r.data, "data");
            break;
        case Operation::GenerateKey:
            algorithm();
            keyOptions();
            break;
        case Operation::ImportKey:
            format();
            if (r.format == WC::KeyFormat::Jwk) r.jwk = jwkOf(member(from, "jwk"));
            else data(r.data, "data");
            algorithm();
            keyOptions();
            break;
        case Operation::ExportKey:
            format();
            key();
            break;
        case Operation::Sign:
        case Operation::Encrypt:
        case Operation::Decrypt:
            algorithm();
            key();
            data(r.data, "data");
            break;
        case Operation::Verify:
            algorithm();
            key();
            data(r.signature, "signature");
            data(r.data, "data");
            break;
        case Operation::DeriveBits:
            algorithm();
            key();
            r.length = numberMember(from, "length");
            break;
        case Operation::DeriveKey:
            algorithm();
            key();
            r.second = paramsOf(member(from, "second"), "The derived key's algorithm");
            keyOptions();
            break;
        case Operation::WrapKey:
            format();
            r.subject = keyOf(member(from, "subject"), "The key to wrap");
            key();
            algorithm();
            break;
        case Operation::UnwrapKey:
            format();
            data(r.data, "data");
            key();
            algorithm();
            r.second = paramsOf(member(from, "second"), "The unwrapped key's algorithm");
            keyOptions();
            break;
    }
    return r;
}

/// Runs the operation; any thread
Outcome perform(const Request& r) {
    try {
        switch (r.operation) {
            case Operation::Digest: {
                const WC::Hash hash = WC::hashOf(r.algorithm.algorithm);
                if (hash == WC::Hash::None) {
                    return failure("NotSupportedError",
                                   std::string(WC::algorithmName(r.algorithm.algorithm)) + " is not a digest");
                }
                return bytesOutcome(WC::digest(hash, r.data));
            }
            case Operation::GenerateKey: {
                WC::GeneratedKey made = WC::generateKey(r.algorithm, r.extractable, r.usages);
                if (made.key) return keyOutcome(made.key);
                Outcome out;
                out.kind = Outcome::Kind::Pair;
                out.pair = std::move(made);
                return out;
            }
            case Operation::ImportKey:
                return keyOutcome(WC::importKey(r.format, r.data, r.jwk, r.algorithm, r.extractable, r.usages));
            case Operation::ExportKey: {
                WC::ExportedKey exported = WC::exportKey(r.format, *r.key);
                if (!exported.isJwk) return bytesOutcome(std::move(exported.bytes));
                Outcome out;
                out.kind = Outcome::Kind::Jwk;
                out.jwk = std::move(exported.jwk);
                return out;
            }
            case Operation::Sign:
                return bytesOutcome(WC::sign(r.algorithm, *r.key, r.data));
            case Operation::Verify: {
                Outcome out;
                out.kind = Outcome::Kind::Flag;
                out.flag = WC::verify(r.algorithm, *r.key, r.signature, r.data);
                return out;
            }
            case Operation::Encrypt:
                return bytesOutcome(WC::encrypt(r.algorithm, *r.key, r.data));
            case Operation::Decrypt:
                return bytesOutcome(WC::decrypt(r.algorithm, *r.key, r.data));
            case Operation::DeriveBits:
                return bytesOutcome(WC::deriveBits(r.algorithm, *r.key, r.length));
            case Operation::DeriveKey:
                return keyOutcome(WC::deriveKey(r.algorithm, *r.key, r.second, r.extractable, r.usages));
            case Operation::WrapKey:
                return bytesOutcome(WC::wrapKey(r.format, *r.subject, r.algorithm, *r.key));
            case Operation::UnwrapKey:
                return keyOutcome(WC::unwrapKey(r.format, r.data, r.algorithm, *r.key, r.second, r.extractable,
                                                r.usages));
        }
    } catch (const WC::CryptoError& error) {
        return failure(error.name, error.message);
    } catch (const std::bad_alloc&) {
        return failure("OperationError", "Out of memory");
    } catch (const std::exception&) {
        // Nothing may leave a work thread as an exception
        return failure("OperationError", "The operation failed");
    }
    return failure("OperationError", "The operation failed");
}

/// Whether the operation may take long enough to hold up the realm's thread
bool isSlow(const Request& r) {
    const WC::Algorithm algorithm = r.algorithm.algorithm;
    if (r.operation == Operation::GenerateKey) {
        return algorithm == WC::Algorithm::RsassaPkcs1 || algorithm == WC::Algorithm::RsaPss ||
               algorithm == WC::Algorithm::RsaOaep;
    }
    if (r.operation == Operation::DeriveBits || r.operation == Operation::DeriveKey) {
        return algorithm == WC::Algorithm::Pbkdf2;
    }
    return false;
}

// ----------------------------------------------------------------------------
// The threads of the slow operations
// ----------------------------------------------------------------------------

/// A slow operation on its way: the realm's thread waits for `done`, then
/// reads `outcome`; the work thread writes `outcome`, then sets `done`
struct Job {
    std::atomic<bool> done{false};
    std::atomic<bool> abandoned{false};   // the realm is gone: not worth starting
    Outcome outcome;
};

class WorkThreads {
public:
    static WorkThreads& instance() {
        static WorkThreads threads;
        return threads;
    }

    void post(std::function<void()> work) {
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            state_->queue.push_back(std::move(work));
            if (state_->queue.size() > state_->idle && state_->threads < kWorkThreads) {
                ++state_->threads;
                std::thread([state = state_] { run(*state); }).detach();
            }
        }
        state_->wake.notify_one();
    }

private:
    struct State {
        std::mutex mutex;
        std::condition_variable wake;
        std::condition_variable quiet;
        std::deque<std::function<void()>> queue;
        size_t threads = 0;
        size_t idle = 0;
        size_t busy = 0;
        bool stopping = false;
    };

    // OpenSSL starts first, so that it is shut down after this object
    WorkThreads() : state_((WC::initialize(), std::make_shared<State>())) {}

    // The program ends: what waits is dropped, and what runs gets a moment to
    // finish before OpenSSL shuts down
    ~WorkThreads() {
        std::unique_lock<std::mutex> lock(state_->mutex);
        state_->stopping = true;
        state_->queue.clear();
        state_->wake.notify_all();
        state_->quiet.wait_for(lock, std::chrono::seconds(2), [this] { return state_->busy == 0; });
    }

    static void run(State& state) {
        std::unique_lock<std::mutex> lock(state.mutex);
        for (;;) {
            ++state.idle;
            state.wake.wait(lock, [&] { return state.stopping || !state.queue.empty(); });
            --state.idle;
            if (state.stopping) break;
            std::function<void()> work = std::move(state.queue.front());
            state.queue.pop_front();
            ++state.busy;
            lock.unlock();
            work();
            work = nullptr;
            lock.lock();
            --state.busy;
            if (state.busy == 0) state.quiet.notify_all();
        }
        --state.threads;
    }

    std::shared_ptr<State> state_;
};

// ----------------------------------------------------------------------------
// One realm's natives
// ----------------------------------------------------------------------------

/// What the natives of one realm share; used on the realm's thread only
struct Realm {
    VM* vm = nullptr;
    std::function<bool()> secure;
    std::unordered_map<uint64_t, std::shared_ptr<Job>> jobs;
    uint64_t nextJob = 1;

    ~Realm() {
        for (auto& job : jobs) job.second->abandoned.store(true);
    }
};

Object* keyObject(VM* vm, const WC::KeyPtr& key, Object* keyPrototype) {
    auto* object = new KeyObject();
    object->key = key;
    object->setPrototype(keyPrototype ? keyPrototype : vm->intrinsic(VM::Intrinsic::Object));
    return object;
}

Object* jwkObject(VM* vm, const WC::Jwk& jwk) {
    Object* object = plainObject(vm);
    for (const auto& entry : jwk.members) object->set(entry.first, str(entry.second));
    if (jwk.keyOps) {
        auto* ops = new Array();
        for (const std::string& op : *jwk.keyOps) ops->push(str(op));
        object->set("key_ops", Value::object(ops));
    }
    if (jwk.ext) object->set("ext", Value::boolean(*jwk.ext));
    return object;
}

/// The outcome as the script reads it: { value } or { error, message }
Value resultOf(VM* vm, Outcome& outcome, Object* keyPrototype) {
    Object* result = plainObject(vm);
    switch (outcome.kind) {
        case Outcome::Kind::Error:
            result->set("error", str(outcome.error.name));
            result->set("message", str(outcome.error.message));
            break;
        case Outcome::Kind::Bytes:
            result->set("value", Value::object(newBuffer(vm, std::move(outcome.bytes))));
            break;
        case Outcome::Kind::Flag:
            result->set("value", Value::boolean(outcome.flag));
            break;
        case Outcome::Kind::Key:
            result->set("value", Value::object(keyObject(vm, outcome.key, keyPrototype)));
            break;
        case Outcome::Kind::Pair: {
            Object* pair = plainObject(vm);
            pair->set("publicKey", Value::object(keyObject(vm, outcome.pair.publicKey, keyPrototype)));
            pair->set("privateKey", Value::object(keyObject(vm, outcome.pair.privateKey, keyPrototype)));
            result->set("value", Value::object(pair));
            break;
        }
        case Outcome::Kind::Jwk:
            result->set("value", Value::object(jwkObject(vm, outcome.jwk)));
            break;
    }
    return Value::object(result);
}

/// CryptoKey.algorithm: the KeyAlgorithm dictionary of the key's algorithm
Object* keyAlgorithmObject(VM* vm, const WC::Key& key) {
    Object* algorithm = plainObject(vm);
    algorithm->set("name", str(WC::algorithmName(key.algorithm)));
    auto hash = [&] {
        Object* object = plainObject(vm);
        object->set("name", str(WC::hashName(key.hash)));
        algorithm->set("hash", Value::object(object));
    };
    switch (key.algorithm) {
        case WC::Algorithm::Hmac:
            hash();
            algorithm->set("length", Value::number(key.length));
            break;
        case WC::Algorithm::AesGcm:
        case WC::Algorithm::AesCbc:
        case WC::Algorithm::AesCtr:
        case WC::Algorithm::AesKw:
            algorithm->set("length", Value::number(key.length));
            break;
        case WC::Algorithm::Ecdsa:
        case WC::Algorithm::Ecdh:
            algorithm->set("namedCurve", str(WC::curveName(key.curve)));
            break;
        case WC::Algorithm::RsassaPkcs1:
        case WC::Algorithm::RsaPss:
        case WC::Algorithm::RsaOaep: {
            algorithm->set("modulusLength", Value::number(key.length));
            const size_t size = key.publicExponent.size();
            auto* exponent = new B::TypedArrayObject(newBuffer(vm, key.publicExponent), B::TypedArrayType::Uint8, 0, size);
            if (Object* proto = realmPrototype(vm, "Uint8Array")) exponent->setPrototype(proto);
            algorithm->set("publicExponent", Value::object(exponent));
            hash();
            break;
        }
        default:
            break;
    }
    return algorithm;
}

void installNatives(VM* vm, std::function<bool()> secure) {
    auto realm = std::make_shared<Realm>();
    realm->vm = vm;
    realm->secure = std::move(secure);

    Object* natives = plainObject(vm);

    defineMethod(natives, "secure", 0, [realm](Context*, const std::vector<Value>&) -> Value {
        return Value::boolean(realm->secure && realm->secure());
    });

    // The canonical spelling of an algorithm's name (names compare without case); undefined when unknown
    defineMethod(natives, "algorithmName", 1, [](Context*, const std::vector<Value>& args) -> Value {
        if (args.empty() || !args[0].isString()) return Value::undefined();
        const WC::Algorithm algorithm = WC::algorithmByName(args[0].toString());
        return algorithm == WC::Algorithm::None ? Value::undefined() : str(WC::algorithmName(algorithm));
    });

    defineMethod(natives, "isBuffer", 1, [](Context*, const std::vector<Value>& args) -> Value {
        WC::Bytes ignored;
        return Value::boolean(!args.empty() && bytesOf(args[0], ignored));
    });

    // keyInfo(key): { type, extractable, algorithm, usages } of a CryptoKey; null for anything else
    defineMethod(natives, "keyInfo", 1, [realm](Context*, const std::vector<Value>& args) -> Value {
        auto* object = !args.empty() && args[0].isObject() ? dynamic_cast<KeyObject*>(args[0].asObject()) : nullptr;
        if (!object || !object->key) return Value::null();
        const WC::Key& key = *object->key;
        VM* vm = realm->vm;
        Object* info = plainObject(vm);
        info->set("type", str(key.type == WC::KeyType::Secret ? "secret" : key.type == WC::KeyType::Public ? "public" : "private"));
        info->set("extractable", Value::boolean(key.extractable));
        info->set("algorithm", Value::object(keyAlgorithmObject(vm, key)));
        auto* usages = new Array();
        for (const std::string& usage : WC::usageNames(key.usages)) usages->push(str(usage));
        info->set("usages", Value::object(usages));
        return Value::object(info);
    });

    // run(operation, request, CryptoKey.prototype): { value }, { error, message }, or
    // { job } for an operation that went to a work thread (take(job) has its result)
    defineMethod(natives, "run", 3, [realm](Context*, const std::vector<Value>& args) -> Value {
        VM* vm = realm->vm;
        Object* keyPrototype = args.size() > 2 && args[2].isObject() ? args[2].asObject() : nullptr;
        auto request = std::make_shared<Request>();
        try {
            const std::string name = !args.empty() ? args[0].toString() : std::string();
            const OperationName* known = nullptr;
            for (const OperationName& entry : kOperations) {
                if (name == entry.name) known = &entry;
            }
            if (!known || args.size() < 2 || !args[1].isObject()) typeError("Not a SubtleCrypto operation");
            *request = requestOf(known->operation, args[1].asObject());
        } catch (const WC::CryptoError& error) {
            Outcome outcome = failure(error.name, error.message);
            return resultOf(vm, outcome, keyPrototype);
        } catch (const std::bad_alloc&) {
            // The copy of an input buffer did not fit
            Outcome outcome = failure("OperationError", "Out of memory");
            return resultOf(vm, outcome, keyPrototype);
        }

        if (!isSlow(*request)) {
            Outcome outcome = perform(*request);
            return resultOf(vm, outcome, keyPrototype);
        }
        if (realm->jobs.size() >= kMaxPendingJobs) {
            Outcome outcome = failure("OperationError", "Too many operations are in progress");
            return resultOf(vm, outcome, keyPrototype);
        }
        auto job = std::make_shared<Job>();
        const uint64_t id = realm->nextJob++;
        realm->jobs[id] = job;
        WorkThreads::instance().post([job, request] {
            if (!job->abandoned.load()) job->outcome = perform(*request);
            job->done.store(true);
            wakeMainThread();
        });
        Object* result = plainObject(vm);
        result->set("job", Value::number(static_cast<double>(id)));
        return Value::object(result);
    });

    // take(job, CryptoKey.prototype): the result of a finished job, once; undefined while it runs
    defineMethod(natives, "take", 2, [realm](Context*, const std::vector<Value>& args) -> Value {
        VM* vm = realm->vm;
        Object* keyPrototype = args.size() > 1 && args[1].isObject() ? args[1].asObject() : nullptr;
        const double number = !args.empty() && args[0].isNumber() ? args[0].toNumber() : 0;
        auto found = number >= 1 && number < 9007199254740992.0 ? realm->jobs.find(static_cast<uint64_t>(number))
                                                                 : realm->jobs.end();
        if (found == realm->jobs.end()) {
            Outcome outcome = failure("OperationError", "The operation is not in progress");
            return resultOf(vm, outcome, keyPrototype);
        }
        if (!found->second->done.load()) return Value::undefined();
        std::shared_ptr<Job> job = found->second;
        realm->jobs.erase(found);
        return resultOf(vm, job->outcome, keyPrototype);
    });

    vm->setGlobal(kNativesName, Value::object(natives));
}

}  // namespace

void installWebCrypto(ScriptContext& page) {
    VM* vm = page.vm();
    if (!vm) return;
    ScriptContext* owner = &page;
    installNatives(vm, [owner] { return isSecureContextUrl(owner->originUrl()); });
    ScriptResult result = page.evaluate(webCryptoScript(), "<zepra-webcrypto>");
    if (!result.success) std::cerr << "[WebCrypto] page bindings failed to install: " << result.error << std::endl;
    // The script holds the natives now; page script has no name for them
    vm->setGlobal(kNativesName, Value::undefined());
}

void installWorkerWebCrypto(Zepra::Runtime::VM* vm, const ScriptContext& page) {
    if (!vm) return;
    const bool secure = isSecureContextUrl(page.originUrl());
    installNatives(vm, [secure] { return secure; });
}

const char* webCryptoScript() {
    return R"JS(
(function () {
  'use strict';
  var N = typeof __zepraWebCrypto === 'object' ? __zepraWebCrypto : null;
  try { globalThis.__zepraWebCrypto = undefined; delete globalThis.__zepraWebCrypto; } catch (e) {}
  if (!N || typeof crypto !== 'object' || !crypto) return;

  var P = Promise;
  var later = typeof setTimeout === 'function' ? setTimeout : null;
  var def = typeof __zepraDefineGlobal === 'function' ? __zepraDefineGlobal : function (name, value) { globalThis[name] = value; };
  var hidden = function (o, k, v) { Object.defineProperty(o, k, { value: v, writable: true, configurable: true }); };
  var getter = function (o, k, get) { Object.defineProperty(o, k, { get: get, enumerable: true, configurable: true }); };
  var tag = function (C, name) { Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true }); };
  var isObject = function (v) { return v !== null && (typeof v === 'object' || typeof v === 'function'); };

  // The error an operation fails with: a DOMException of that name, or a TypeError
  var fail = function (name, message) {
    if (name === 'TypeError') return new TypeError(message);
    if (typeof DOMException === 'function') return new DOMException(message, name);
    var error = new Error(message);
    error.name = name;
    return error;
  };

  // ---- CryptoKey ----
  var CryptoKey = function CryptoKey() { throw new TypeError('Illegal constructor'); };
  tag(CryptoKey, 'CryptoKey');
  // What a key's attributes return: algorithm and usages are the same objects each time
  var slots = new WeakMap();
  var slotsOf = function (key) {
    var s = isObject(key) ? slots.get(key) : undefined;
    if (!s) {
      s = N.keyInfo(key);
      if (!s) throw new TypeError('Illegal invocation');
      slots.set(key, s);
    }
    return s;
  };
  getter(CryptoKey.prototype, 'type', function () { return slotsOf(this).type; });
  getter(CryptoKey.prototype, 'extractable', function () { return slotsOf(this).extractable; });
  getter(CryptoKey.prototype, 'algorithm', function () { return slotsOf(this).algorithm; });
  getter(CryptoKey.prototype, 'usages', function () { return slotsOf(this).usages; });

  // ---- Algorithm normalization ----
  // WebIDL [EnforceRange] conversion to an unsigned integer of at most `max`
  var integer = function (v, max, name) {
    var x = Number(v);
    if (x !== x || x === Infinity || x === -Infinity) throw new TypeError("The '" + name + "' member is not a finite number");
    x = x < 0 ? Math.ceil(x) : Math.floor(x);
    if (x < 0 || x > max) throw new TypeError("The '" + name + "' member is out of range");
    return x + 0;
  };
  var M = function (name, kind, optional) { return { name: name, kind: kind, optional: !!optional }; };
  var HASH = M('hash', 'hash');
  var NONE = [];
  var aesKeyLength = [M('length', 'u16')];
  var hmacKey = [HASH, M('length', 'u32', true)];
  var curve = [M('namedCurve', 'string')];
  var rsaKeyGen = [M('modulusLength', 'u32'), M('publicExponent', 'buffer'), HASH];
  var rsaImport = [HASH];
  var signing = {
    'HMAC': NONE, 'RSASSA-PKCS1-v1_5': NONE, 'RSA-PSS': [M('saltLength', 'u32')], 'ECDSA': [HASH], 'Ed25519': NONE
  };
  var ciphers = {
    'AES-CBC': [M('iv', 'buffer')],
    'AES-CTR': [M('counter', 'buffer'), M('length', 'u8')],
    'AES-GCM': [M('iv', 'buffer'), M('additionalData', 'buffer', true), M('tagLength', 'u8', true)],
    'RSA-OAEP': [M('label', 'buffer', true)]
  };
  var wrappers = {
    'AES-CBC': ciphers['AES-CBC'], 'AES-CTR': ciphers['AES-CTR'], 'AES-GCM': ciphers['AES-GCM'],
    'RSA-OAEP': ciphers['RSA-OAEP'], 'AES-KW': NONE
  };
  // For each operation, the algorithms registered for it and the members of their dictionaries
  var registered = {
    digest: { 'SHA-1': NONE, 'SHA-256': NONE, 'SHA-384': NONE, 'SHA-512': NONE },
    generateKey: {
      'HMAC': hmacKey, 'AES-CBC': aesKeyLength, 'AES-CTR': aesKeyLength, 'AES-GCM': aesKeyLength, 'AES-KW': aesKeyLength,
      'ECDSA': curve, 'ECDH': curve, 'RSASSA-PKCS1-v1_5': rsaKeyGen, 'RSA-PSS': rsaKeyGen, 'RSA-OAEP': rsaKeyGen,
      'Ed25519': NONE, 'X25519': NONE
    },
    importKey: {
      'HMAC': hmacKey, 'AES-CBC': NONE, 'AES-CTR': NONE, 'AES-GCM': NONE, 'AES-KW': NONE, 'PBKDF2': NONE, 'HKDF': NONE,
      'ECDSA': curve, 'ECDH': curve, 'RSASSA-PKCS1-v1_5': rsaImport, 'RSA-PSS': rsaImport, 'RSA-OAEP': rsaImport,
      'Ed25519': NONE, 'X25519': NONE
    },
    sign: signing,
    verify: signing,
    encrypt: ciphers,
    decrypt: ciphers,
    wrapKey: wrappers,
    unwrapKey: wrappers,
    deriveBits: {
      'ECDH': [M('public', 'key')], 'X25519': [M('public', 'key')],
      'HKDF': [HASH, M('salt', 'buffer'), M('info', 'buffer')],
      'PBKDF2': [M('salt', 'buffer'), M('iterations', 'u32'), HASH]
    },
    // The type of a derived key: what importKey and "get key length" read of it
    derivedKey: {
      'AES-CBC': aesKeyLength, 'AES-CTR': aesKeyLength, 'AES-GCM': aesKeyLength, 'AES-KW': aesKeyLength,
      'HMAC': hmacKey, 'HKDF': NONE, 'PBKDF2': NONE
    }
  };
  var has = function (o, k) { return Object.prototype.hasOwnProperty.call(o, k); };

  // The normalized algorithm of `algorithm` for `operation`: its registered
  // name and the converted members of its dictionary. Buffers and keys are
  // passed on as they are; the native copies them during the same call.
  var normalize = function (operation, algorithm) {
    var dict;
    if (typeof algorithm === 'string') dict = { name: algorithm };
    else if (isObject(algorithm)) dict = algorithm;
    else throw new TypeError('The algorithm is neither a string nor an object');
    var given = dict.name;
    if (given === undefined) throw new TypeError("The algorithm has no 'name' member");
    var name = N.algorithmName(String(given));
    var table = registered[operation];
    if (name === undefined || !has(table, name)) {
      throw fail('NotSupportedError', "The algorithm '" + String(given) + "' is not supported for this operation");
    }
    var members = table[name];
    var out = { name: name };
    for (var i = 0; i < members.length; i++) {
      var m = members[i];
      var v = dict[m.name];
      if (v === undefined) {
        if (m.optional) continue;
        throw new TypeError("The " + name + " algorithm needs a '" + m.name + "' member");
      }
      if (m.kind === 'hash') out[m.name] = normalize('digest', v).name;
      else if (m.kind === 'u32') out[m.name] = integer(v, 4294967295, m.name);
      else if (m.kind === 'u16') out[m.name] = integer(v, 65535, m.name);
      else if (m.kind === 'u8') out[m.name] = integer(v, 255, m.name);
      else if (m.kind === 'string') out[m.name] = String(v);
      else out[m.name] = v;
    }
    return out;
  };

  // ---- Argument conversion ----
  var FORMATS = ['raw', 'spki', 'pkcs8', 'jwk'];
  var formatOf = function (v) {
    var s = String(v);
    if (FORMATS.indexOf(s) < 0) throw new TypeError("'" + s + "' is not a key format");
    return s;
  };
  var strings = function (v, what) {
    if (!isObject(v) || typeof v[Symbol.iterator] !== 'function') throw new TypeError(what + ' is not a sequence');
    return Array.from(v, function (item) { return String(item); });
  };
  var JWK_STRINGS = ['kty', 'use', 'alg', 'crv', 'x', 'y', 'd', 'n', 'e', 'p', 'q', 'dp', 'dq', 'qi', 'k'];
  var jwkOf = function (d) {
    var out = {};
    for (var i = 0; i < JWK_STRINGS.length; i++) {
      var v = d[JWK_STRINGS[i]];
      if (v !== undefined) out[JWK_STRINGS[i]] = String(v);
    }
    var ops = d.key_ops;
    if (ops !== undefined) out.key_ops = strings(ops, "The JWK 'key_ops' member");
    if (d.ext !== undefined) out.ext = !!d.ext;
    if (d.oth !== undefined) out.oth = true;
    return out;
  };

  // ---- SubtleCrypto ----
  var SubtleCrypto = function SubtleCrypto() { throw new TypeError('Illegal constructor'); };
  tag(SubtleCrypto, 'SubtleCrypto');
  var subtle = Object.create(SubtleCrypto.prototype);

  // The promise of a native's answer
  var settle = function (r) {
    if (has(r, 'error')) return P.reject(fail(r.error, r.message));
    if (!has(r, 'job')) return P.resolve(r.value);
    // The operation runs on another thread: ask for its result from timer tasks
    return new P(function (resolve, reject) {
      var delay = 1;
      var schedule = function (fn, ms) { (later || setTimeout)(fn, ms); };
      var poll = function () {
        var done;
        try { done = N.take(r.job, CryptoKey.prototype); } catch (e) { reject(e); return; }
        if (done === undefined) {
          schedule(poll, delay);
          if (delay < 16) delay *= 2;
          return;
        }
        if (has(done, 'error')) reject(fail(done.error, done.message));
        else resolve(done.value);
      };
      schedule(poll, 0);
    });
  };

  // Defines the method `name`: `request` converts its arguments (what it
  // throws rejects the promise), then the native runs the operation
  var method = function (name, required, request) {
    var fn = function () {
      try {
        if (this !== subtle) throw new TypeError('Illegal invocation');
        if (arguments.length < required) {
          throw new TypeError("Failed to execute '" + name + "' on 'SubtleCrypto': " + required +
                              ' arguments required, but only ' + arguments.length + ' present.');
        }
        return settle(N.run(name, request.apply(null, arguments), CryptoKey.prototype));
      } catch (e) {
        return P.reject(e);
      }
    };
    try {
      Object.defineProperty(fn, 'name', { value: name, configurable: true });
      Object.defineProperty(fn, 'length', { value: required, configurable: true });
    } catch (e) {}
    Object.defineProperty(SubtleCrypto.prototype, name, { value: fn, writable: true, enumerable: true, configurable: true });
  };

  method('digest', 2, function (algorithm, data) {
    return { algorithm: normalize('digest', algorithm), data: data };
  });
  method('generateKey', 3, function (algorithm, extractable, keyUsages) {
    var usages = strings(keyUsages, 'The key usages');
    return { algorithm: normalize('generateKey', algorithm), extractable: !!extractable, usages: usages };
  });
  method('importKey', 5, function (format, keyData, algorithm, extractable, keyUsages) {
    var request = { format: formatOf(format), extractable: !!extractable };
    if (request.format === 'jwk') {
      // A JsonWebKey is a dictionary: null and undefined are one without members
      if (keyData === null || keyData === undefined) request.jwk = {};
      else if (!isObject(keyData) || N.isBuffer(keyData)) throw new TypeError('The key data of the jwk format is a JsonWebKey');
      else request.jwk = jwkOf(keyData);
    } else {
      if (!N.isBuffer(keyData)) throw new TypeError('The key data of the ' + request.format + ' format is a BufferSource');
      request.data = keyData;
    }
    request.usages = strings(keyUsages, 'The key usages');
    request.algorithm = normalize('importKey', algorithm);
    return request;
  });
  method('exportKey', 2, function (format, key) {
    return { format: formatOf(format), key: key };
  });
  method('sign', 3, function (algorithm, key, data) {
    return { algorithm: normalize('sign', algorithm), key: key, data: data };
  });
  method('verify', 4, function (algorithm, key, signature, data) {
    return { algorithm: normalize('verify', algorithm), key: key, signature: signature, data: data };
  });
  method('encrypt', 3, function (algorithm, key, data) {
    return { algorithm: normalize('encrypt', algorithm), key: key, data: data };
  });
  method('decrypt', 3, function (algorithm, key, data) {
    return { algorithm: normalize('decrypt', algorithm), key: key, data: data };
  });
  method('deriveBits', 2, function (algorithm, baseKey, length) {
    var request = { algorithm: normalize('deriveBits', algorithm), key: baseKey };
    // unsigned long?: null (or missing) stays null, anything else is ToUint32
    if (length !== undefined && length !== null) request.length = Number(length) >>> 0;
    return request;
  });
  method('deriveKey', 5, function (algorithm, baseKey, derivedKeyType, extractable, keyUsages) {
    var usages = strings(keyUsages, 'The key usages');
    return { algorithm: normalize('deriveBits', algorithm), key: baseKey, second: normalize('derivedKey', derivedKeyType),
             extractable: !!extractable, usages: usages };
  });
  method('wrapKey', 4, function (format, key, wrappingKey, wrapAlgorithm) {
    return { format: formatOf(format), subject: key, key: wrappingKey, algorithm: normalize('wrapKey', wrapAlgorithm) };
  });
  method('unwrapKey', 7, function (format, wrappedKey, unwrappingKey, unwrapAlgorithm, unwrappedKeyAlgorithm, extractable, keyUsages) {
    var usages = strings(keyUsages, 'The key usages');
    return { format: formatOf(format), data: wrappedKey, key: unwrappingKey,
             algorithm: normalize('unwrapKey', unwrapAlgorithm), second: normalize('importKey', unwrappedKeyAlgorithm),
             extractable: !!extractable, usages: usages };
  });

  // crypto.subtle exists in secure contexts only
  getter(crypto, 'subtle', function () { return N.secure() ? subtle : undefined; });
  def('SubtleCrypto', SubtleCrypto);
  def('CryptoKey', CryptoKey);
})();
)JS";
}

} // namespace Zepra::WebCore
