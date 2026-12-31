// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file platform_apis_realm.cpp
 * @brief One realm's end of the platform APIs: the natives behind
 *        __zepraPlatform and the tasks that bring it what other realms did
 *        (see platform_apis_realm.hpp). The classes themselves are in
 *        platform_apis_script.cpp.
 */

#include "scripting/platform_apis_realm.hpp"
#include "scripting/main_thread_wake.hpp"
#include "scripting/message_ports.hpp"
#include "scripting/page_services.hpp"
#include "scripting/page_url.hpp"
#include "scripting/platform_apis_compression.hpp"
#include "scripting/web_storage.hpp"

#include "builtins/typed_array.hpp"
#include "runtime/async/promise.hpp"
#include "runtime/execution/js_error.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <deque>
#include <iostream>
#include <unordered_map>
#include <vector>

namespace Zepra::WebCore {

using namespace Zepra::Runtime;
namespace B = Zepra::Builtins;

namespace {

const char* const kGlobalName = "__zepraPlatform";
/// Channel messages that may wait for a realm whose event loop does not run
constexpr size_t kMaxWaitingMessages = 4096;
/// ... and the bytes they may have together: two of the largest
constexpr size_t kMaxWaitingBytes = 2 * kChannelMessageLimits.maxBytes;

Value str(const std::string& text) { return Value::string(new String(text)); }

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

Value bufferOf(VM* vm, const std::string& bytes) {
    auto* buffer = new B::ArrayBufferObject(bytes.size());
    if (!bytes.empty()) std::memcpy(buffer->data(), bytes.data(), bytes.size());
    buffer->setPrototype(realmPrototype(vm, "ArrayBuffer"));
    return Value::object(buffer);
}

/// `text` as a JSON string literal
std::string jsonString(const std::string& text) {
    std::string out = "\"";
    for (unsigned char c : text) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char escape[8];
                    std::snprintf(escape, sizeof(escape), "\\u%04x", c);
                    out += escape;
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
    out += '"';
    return out;
}

std::string lockListJson(const std::vector<LockInfo>& locks) {
    std::string out = "[";
    for (size_t i = 0; i < locks.size(); ++i) {
        if (i) out += ',';
        out += "{\"name\":" + jsonString(locks[i].name) + ",\"mode\":" +
               (locks[i].shared ? "\"shared\"" : "\"exclusive\"") + ",\"clientId\":" +
               jsonString(locks[i].clientId) + "}";
    }
    return out + "]";
}

std::string argText(const std::vector<Value>& args, size_t index) {
    return index < args.size() ? args[index].toString() : std::string("undefined");
}

uint64_t argId(const std::vector<Value>& args, size_t index) {
    if (index >= args.size() || !args[index].isNumber()) return 0;
    const double value = args[index].toNumber();
    return value >= 1 && value < 9007199254740992.0 ? static_cast<uint64_t>(value) : 0;
}

bool argFlag(const std::vector<Value>& args, size_t index) {
    return index < args.size() && args[index].toBoolean();
}

/// A compressor or decompressor as script holds it: freed with the object
class CodecObject final : public Object {
public:
    std::unique_ptr<StreamCodec> codec;
};

CodecObject* argCodec(const std::vector<Value>& args) {
    auto* object = !args.empty() && args[0].isObject() ? dynamic_cast<CodecObject*>(args[0].asObject()) : nullptr;
    if (!object || !object->codec) throw JSError("TypeError", "The stream has no codec");
    return object;
}

/// The realm of each page that has one (main thread only)
std::unordered_map<ScriptContext*, std::weak_ptr<PlatformRealm>>& pageRealms() {
    static auto* realms = new std::unordered_map<ScriptContext*, std::weak_ptr<PlatformRealm>>();
    return *realms;
}

}  // namespace

class PlatformRealm final : public PlatformClient, public std::enable_shared_from_this<PlatformRealm> {
public:
    using TaskRunner = std::function<void(const std::function<void()>&, const char*)>;

    PlatformRealm(VM* vm, ScriptContext& page, bool worker, TaskRunner runTask, std::function<bool()> activation)
        : vm_(vm), page_(page), worker_(worker), runTask_(std::move(runTask)), activation_(std::move(activation)) {}

    ~PlatformRealm() override {
        // Channels close and locks are released; nothing of this realm is called after
        host_.reset();
        if (!worker_) {
            auto& realms = pageRealms();
            auto it = realms.find(&page_);
            if (it != realms.end() && it->second.expired()) realms.erase(it);
        }
    }

    PlatformRealm(const PlatformRealm&) = delete;
    PlatformRealm& operator=(const PlatformRealm&) = delete;

    void install();
    /// A worker's realm is pumped with its page's
    void attachTo(const std::shared_ptr<PlatformRealm>& parent) {
        if (parent) parent->workers_.push_back(weak_from_this());
    }
    /// The browser's end of the realm, made when first asked for; null when
    /// the page has no services. From then on the realm hears of onlineChanged.
    PlatformHost* host() {
        if (!host_) {
            if (const auto& make = page_.services().platform) host_ = make(*this, worker_);
        }
        return host_.get();
    }
    void servicesChanged() {
        host_.reset();
        host();
        for (const auto& entry : workers_) {
            if (const auto worker = entry.lock()) worker->servicesChanged();
        }
    }
    void pump();
    /// navigator.locks, .storage and .clipboard exist in secure contexts
    /// only: defines or removes them for the page's URL as it is now
    void exposeSecureMembers();

    // PlatformClient: other realms' script may be running, so these only queue
    void channelMessage(uint64_t channel, const ClonedMessage& message, const std::string& origin) override {
        if (waitingMessages_ >= kMaxWaitingMessages) return;
        Pending item;
        item.kind = Pending::Kind::Message;
        item.id = channel;
        // One that is too much is let go, and arrives as a messageerror event
        if (message && message->size() <= kMaxWaitingBytes - waitingBytes_) item.message = message;
        item.origin = origin;
        ++waitingMessages_;
        waitingBytes_ += item.message ? item.message->size() : 0;
        enqueue(std::move(item));
    }
    void lockAnswer(uint64_t request, LockAnswer answer) override {
        Pending item;
        item.kind = Pending::Kind::Lock;
        item.id = request;
        item.answer = answer;
        enqueue(std::move(item));
    }
    void onlineChanged(bool online) override {
        Pending item;
        item.kind = Pending::Kind::Online;
        item.online = online;
        enqueue(std::move(item));
    }

private:
    struct Pending {
        enum class Kind { Message, Lock, Online } kind = Kind::Message;
        uint64_t id = 0;
        ClonedMessage message;
        std::string origin;
        LockAnswer answer = LockAnswer::Granted;
        bool online = true;
    };

    void enqueue(Pending item) {
        queue_.push_back(std::move(item));
        wakeMainThread();
    }
    void drain();
    void deliver(const Pending& item);

    /// Whether the page has an origin that storage is kept under
    bool opaque() const { return page_.opaqueOrigin() || storageOriginOf(page_.originUrl()).empty(); }
    bool secure() const { return isSecureContextUrl(page_.originUrl()); }
    bool mayLock() { return secure() && !opaque() && host(); }

    VM* vm_;
    ScriptContext& page_;      // a worker's realm: the page that owns the worker
    bool worker_;
    TaskRunner runTask_;
    std::function<bool()> activation_;
    std::deque<Pending> queue_;
    size_t waitingMessages_ = 0;   // channel messages not delivered yet
    size_t waitingBytes_ = 0;      // ... and what they hold
    bool draining_ = false;
    int exposed_ = -1;         // whether navigator has the secure-context members; -1 before the first look
    std::vector<std::weak_ptr<PlatformRealm>> workers_;
    std::unique_ptr<PlatformHost> host_;
};

void PlatformRealm::install() {
    auto* platform = new Object();
    platform->setPrototype(vm_->intrinsic(VM::Intrinsic::Object));
    vm_->setGlobal(kGlobalName, Value::object(platform));
    platform->set("worker", Value::boolean(worker_));

    std::weak_ptr<PlatformRealm> weak = weak_from_this();
    using Body = std::function<Value(PlatformRealm&, const std::vector<Value>&)>;
    auto method = [&](const char* name, size_t arity, Body body) {
        defineMethod(platform, name, arity, [weak, body = std::move(body)](Context*, const std::vector<Value>& args) -> Value {
            auto realm = weak.lock();
            if (!realm) return Value::undefined();
            return body(*realm, args);
        });
    };
    method("secure", 0, [](PlatformRealm& r, const std::vector<Value>&) { return Value::boolean(r.secure()); });
    method("hasStorageKey", 0, [](PlatformRealm& r, const std::vector<Value>&) { return Value::boolean(!r.opaque()); });
    method("online", 0, [](PlatformRealm& r, const std::vector<Value>&) {
        const PlatformHost* host = r.host();
        return Value::boolean(!host || host->online());
    });

    // ---- BroadcastChannel ----
    // The channel's id, 0 for one that reaches nobody: there is no host, or it has too many
    method("channelOpen", 1, [](PlatformRealm& r, const std::vector<Value>& args) {
        PlatformHost* host = r.host();
        return Value::number(host ? static_cast<double>(host->openChannel(argText(args, 0))) : 0);
    });
    method("channelClose", 1, [](PlatformRealm& r, const std::vector<Value>& args) {
        const uint64_t id = argId(args, 0);
        if (PlatformHost* host = id ? r.host() : nullptr) host->closeChannel(id);
        return Value::undefined();
    });
    method("channelPost", 2, [](PlatformRealm& r, const std::vector<Value>& args) {
        const char* what = "Failed to execute 'postMessage' on 'BroadcastChannel': ";
        // (what cannot be sent throws, also when nobody would get it)
        const ClonedRecord record = serializeForRealms(r.vm_, args.size() > 1 ? args[1] : Value::undefined(), what,
                                                       {}, &kChannelMessageLimits);
        const ClonedMessage message = encodeForBrowser(r.vm_, *record, what, kChannelMessageLimits);
        const uint64_t id = argId(args, 0);
        if (PlatformHost* host = id ? r.host() : nullptr) host->postToChannel(id, message);
        return Value::undefined();
    });

    // ---- Web Locks ----
    // lockRequest(name, shared, ifAvailable, steal): the request's id, 0 when the page may not use locks
    method("lockRequest", 4, [](PlatformRealm& r, const std::vector<Value>& args) {
        if (!r.mayLock()) return Value::number(0);
        const std::string name = argText(args, 0);
        const uint64_t id = r.host()->requestLock(name, argFlag(args, 1), argFlag(args, 2), argFlag(args, 3));
        return Value::number(static_cast<double>(id));
    });
    method("lockRelease", 1, [](PlatformRealm& r, const std::vector<Value>& args) {
        if (PlatformHost* host = r.host()) host->releaseLock(argId(args, 0));
        return Value::undefined();
    });
    method("mayLock", 0, [](PlatformRealm& r, const std::vector<Value>&) { return Value::boolean(r.mayLock()); });
    // The snapshot of LockManager.query() as JSON
    method("lockQuery", 0, [](PlatformRealm& r, const std::vector<Value>&) {
        LockSnapshot snapshot;
        if (r.mayLock()) snapshot = r.host()->queryLocks();
        return str("{\"held\":" + lockListJson(snapshot.held) + ",\"pending\":" + lockListJson(snapshot.pending) + "}");
    });

    // ---- structuredClone ----
    // clone(value, transfer), where transfer is an array or undefined
    method("clone", 2, [](PlatformRealm& r, const std::vector<Value>& args) {
        const char* what = r.worker_ ? "Failed to execute 'structuredClone' on 'WorkerGlobalScope': "
                                     : "Failed to execute 'structuredClone' on 'Window': ";
        if (MessagingRealm* messaging = MessagingRealm::of(r.vm_); messaging && args.size() > 1 && args[1].isObject()) {
            return messaging->clone(args[0], args[1], what);
        }
        const ClonedRecord record = serializeForRealms(r.vm_, args.empty() ? Value::undefined() : args[0], what);
        return deserializeInRealm(r.vm_, record);
    });

    // ---- CompressionStream / DecompressionStream ----
    method("codecAvailable", 0, [](PlatformRealm&, const std::vector<Value>&) {
        return Value::boolean(StreamCodec::available());
    });
    // codecCreate(format, decompress)
    method("codecCreate", 2, [](PlatformRealm& r, const std::vector<Value>& args) {
        const bool decompress = argFlag(args, 1);
        const std::string iface = decompress ? "DecompressionStream" : "CompressionStream";
        const std::string name = argText(args, 0);
        StreamCodec::Format format;
        if (!StreamCodec::parseFormat(name, format)) {
            throw JSError("TypeError", "Failed to construct '" + iface + "': Unsupported compression format: '" + name + "'");
        }
        std::unique_ptr<StreamCodec> codec = StreamCodec::create(format, decompress);
        if (!codec) throw JSError("TypeError", "Failed to construct '" + iface + "': the codec could not be started");
        auto* object = new CodecObject();
        object->setPrototype(r.vm_->intrinsic(VM::Intrinsic::Object));
        object->codec = std::move(codec);
        return Value::object(object);
    });
    // codecWrite(codec, ArrayBuffer): the output that is ready, as an ArrayBuffer
    method("codecWrite", 2, [](PlatformRealm& r, const std::vector<Value>& args) {
        CodecObject* object = argCodec(args);
        auto* input = args.size() > 1 && args[1].isObject() ? dynamic_cast<B::ArrayBufferObject*>(args[1].asObject()) : nullptr;
        if (!input) throw JSError("TypeError", "The chunk is not an ArrayBuffer");
        std::string out, error;
        if (!object->codec->write(input->data(), input->byteLength(), out, error)) {
            object->codec.reset();
            throw JSError("TypeError", error);
        }
        return bufferOf(r.vm_, out);
    });
    // codecFinish(codec): the rest of the output; the codec is done
    method("codecFinish", 1, [](PlatformRealm& r, const std::vector<Value>& args) {
        CodecObject* object = argCodec(args);
        std::string out, error;
        const bool ok = object->codec->finish(out, error);
        object->codec.reset();
        if (!ok) throw JSError("TypeError", error);
        return bufferOf(r.vm_, out);
    });

    // ---- navigator.clipboard ----
    // Both answer 1 when the browser says no (a worker, not a secure context,
    // no user activation, or text that is not the page's to read) and 2 when
    // there is no clipboard to use.
    method("clipboardWrite", 1, [](PlatformRealm& r, const std::vector<Value>& args) {
        const std::string text = args.empty() ? std::string() : args[0].toString();
        PlatformHost* host = r.host();
        const ClipboardRead answer = host ? host->writeClipboard(text) : ClipboardRead::Unavailable;
        return Value::number(answer == ClipboardRead::Ok ? 0 : answer == ClipboardRead::Denied ? 1 : 2);
    });
    // The clipboard's text, else 1 or 2 as above
    method("clipboardRead", 0, [](PlatformRealm& r, const std::vector<Value>&) {
        std::string text;
        PlatformHost* host = r.host();
        const ClipboardRead answer = host ? host->readClipboard(text) : ClipboardRead::Unavailable;
        if (answer == ClipboardRead::Ok) return str(text);
        return Value::number(answer == ClipboardRead::Denied ? 1 : 2);
    });
    method("clipboardReadAsks", 0, [](PlatformRealm& r, const std::vector<Value>&) {
        const PlatformHost* host = r.host();
        return Value::boolean(host && host->clipboardReadAsks());
    });
    method("activation", 0, [](PlatformRealm& r, const std::vector<Value>&) {
        return Value::boolean(!r.worker_ && r.activation_ && r.activation_());
    });

    // ---- navigator.storage ----
    // Without a host nothing is kept, under the usual quota
    const auto estimate = [](PlatformRealm& r) {
        if (r.opaque()) return StorageEstimate{};
        PlatformHost* host = r.host();
        return host ? host->storageEstimate() : StorageEstimate{0, StorageArea::kDefaultQuota};
    };
    method("storageUsage", 0, [estimate](PlatformRealm& r, const std::vector<Value>&) {
        return Value::number(static_cast<double>(estimate(r).usage));
    });
    method("storageQuota", 0, [estimate](PlatformRealm& r, const std::vector<Value>&) {
        return Value::number(static_cast<double>(estimate(r).quota));
    });

    exposeSecureMembers();
}

// Each member is an accessor over the object the script keeps for it
// (__zepraPlatform.nav_<name>), so this needs no script to run
void PlatformRealm::exposeSecureMembers() {
    const bool isSecure = secure();
    if (exposed_ == (isSecure ? 1 : 0)) return;
    Value navigator = vm_->getGlobal("navigator");
    if (!navigator.isObject()) return;
    exposed_ = isSecure ? 1 : 0;
    // Members are the interface's (interfaceMembersScript); a worker's are its navigator's own
    Object* nav = navigator.asObject();
    if (!worker_ && nav->prototype() && nav->prototype() != vm_->intrinsic(VM::Intrinsic::Object)) nav = nav->prototype();
    std::weak_ptr<PlatformRealm> weak = weak_from_this();
    for (const char* name : {"locks", "storage", "clipboard"}) {
        if (worker_ && std::strcmp(name, "clipboard") == 0) continue;   // a page's only
        if (!isSecure) {
            nav->deleteProperty(name);
            continue;
        }
        const std::string slot = std::string("nav_") + name;
        PropertyDescriptor desc;
        desc.getter = Value::object(createNativeFunction(
            std::string("get ") + name, [weak, slot](Context*, const std::vector<Value>&) -> Value {
                auto realm = weak.lock();
                if (!realm) return Value::undefined();
                Value platform = realm->vm_->getGlobal(kGlobalName);
                return platform.isObject() ? platform.asObject()->get(slot) : Value::undefined();
            }, 0));
        desc.attributes = PropertyAttribute::Enumerable | PropertyAttribute::Configurable;
        nav->defineProperty(name, desc);
    }
}

void PlatformRealm::pump() {
    // A task may end a realm (a worker is terminated, the page closes):
    // nothing of a realm is used once it is gone
    std::weak_ptr<PlatformRealm> alive = weak_from_this();
    drain();
    if (alive.expired()) return;
    workers_.erase(std::remove_if(workers_.begin(), workers_.end(),
                                  [](const std::weak_ptr<PlatformRealm>& w) { return w.expired(); }),
                   workers_.end());
    const std::vector<std::weak_ptr<PlatformRealm>> workers = workers_;
    for (const auto& entry : workers) {
        PlatformRealm* worker = entry.lock().get();   // owned by its WorkerInstance
        if (worker) worker->drain();
        if (alive.expired()) return;
    }
}

// Each waiting item is one task. What a task queues for this realm waits
// for the next turn of the event loop.
void PlatformRealm::drain() {
    if (draining_ || queue_.empty() || !runTask_) return;
    std::weak_ptr<PlatformRealm> alive = weak_from_this();
    draining_ = true;
    std::deque<Pending> batch;
    batch.swap(queue_);
    // What was not run goes back in front of what arrived meanwhile
    auto putBack = [&] {
        while (!batch.empty()) {
            queue_.push_front(std::move(batch.back()));
            batch.pop_back();
        }
        draining_ = false;
    };
    while (!batch.empty()) {
        // A page whose scripts are held (a dialog, a debugger pause) runs no
        // task: the rest waits, in order, instead of being lost
        if (page_.scriptsHeld()) break;
        const Pending item = std::move(batch.front());
        batch.pop_front();
        if (item.kind == Pending::Kind::Message) {
            --waitingMessages_;
            waitingBytes_ -= item.message ? item.message->size() : 0;
        }
        const char* what = item.kind == Pending::Kind::Message ? "BroadcastChannel message"
                         : item.kind == Pending::Kind::Lock ? "lock request"
                                                            : "online state change";
        try {
            runTask_([&] { deliver(item); }, what);
        } catch (...) {
            if (!alive.expired()) putBack();
            throw;
        }
        if (alive.expired()) return;
    }
    putBack();
    if (!queue_.empty()) wakeMainThread();
}

// Runs inside a task of this realm: calls __zepraPlatform.deliver
void PlatformRealm::deliver(const Pending& item) {
    Value platform = vm_->getGlobal(kGlobalName);
    if (!platform.isObject()) return;
    Value fn = platform.asObject()->get("deliver");
    if (!isFunction(fn)) return;
    std::vector<Value> args;
    switch (item.kind) {
        case Pending::Kind::Message: {
            // Bytes that are no value, and a value this realm cannot make, arrive as a messageerror event
            Value data = Value::null();
            Value thrown;
            const bool ok = catchAsValue(vm_, [&] { data = deserializeBytes(vm_, item.message, kChannelMessageLimits); }, thrown);
            args = {str("message"), Value::number(static_cast<double>(item.id)), ok ? data : Value::null(),
                    str(item.origin), Value::boolean(ok)};
            break;
        }
        case Pending::Kind::Lock: {
            const char* answer = item.answer == LockAnswer::Granted ? "granted"
                               : item.answer == LockAnswer::NotAvailable ? "unavailable"
                                                                         : "stolen";
            args = {str("lock"), Value::number(static_cast<double>(item.id)), str(answer)};
            break;
        }
        case Pending::Kind::Online:
            args = {str("online"), Value::number(0), Value::boolean(item.online)};
            break;
    }
    callValue(vm_, fn, platform, args);
}

std::shared_ptr<PlatformRealm> installPlatformApis(ScriptContext& page, PlatformPageHooks hooks) {
    VM* vm = page.vm();
    if (!vm) return nullptr;
    auto realm = std::make_shared<PlatformRealm>(vm, page, false, std::move(hooks.runTask),
                                                 std::move(hooks.transientActivation));
    realm->install();
    pageRealms()[&page] = realm;
    ScriptResult result = page.evaluate(platformApisScript(), "<zepra-platform-apis>");
    if (!result.success) std::cerr << "[PlatformApis] page bindings failed to install: " << result.error << std::endl;
    return realm;
}

std::shared_ptr<PlatformRealm> installWorkerPlatformApis(Zepra::Runtime::VM* vm, ScriptContext& page,
                                                         std::function<void(const std::function<void()>&)> runTask) {
    if (!vm) return nullptr;
    PlatformRealm::TaskRunner runner;
    if (runTask) runner = [run = std::move(runTask)](const std::function<void()>& task, const char*) { run(task); };
    auto realm = std::make_shared<PlatformRealm>(vm, page, true, std::move(runner), nullptr);
    realm->install();
    auto& realms = pageRealms();
    auto parent = realms.find(&page);
    realm->attachTo(parent == realms.end() ? nullptr : parent->second.lock());
    // (it may listen for `offline` and ask for nothing)
    realm->host();
    return realm;
}

void pumpPlatformApis(PlatformRealm* realm) {
    if (realm) realm->pump();
}

void platformPageUrlChanged(PlatformRealm* realm) {
    if (!realm) return;
    realm->exposeSecureMembers();
    // (it may listen for `offline` and ask for nothing)
    realm->host();
}

void platformServicesChanged(PlatformRealm* realm) {
    if (realm) realm->servicesChanged();
}

} // namespace Zepra::WebCore
