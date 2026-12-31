// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file message_ports.hpp
 * @brief MessageChannel and MessagePort (HTML 9.4) in pages and workers, and
 *        the transfer of ports and ArrayBuffers with a message
 *
 * Two entangled ports are the two sides of a MessagePipe, which belongs to
 * no realm. A side is attached to the realm its port is in, or on its way in
 * a message. What was sent to it waits in the side, not in the realm: it
 * goes along when the port moves, and keeps its order.
 *
 * MessagingRealm is one realm's part: a page's (ScriptContext) and a
 * worker's (WorkerInstance) are the same, and differ in the task queue they
 * give it. The class MessagePort is script (messagePortScript) over it.
 *
 * Every page and worker runs on the main thread (worker_bindings.hpp), so
 * nothing here locks. A side is only attached to a realm that lives: one
 * that goes closes its sides.
 */

#pragma once

#include "scripting/clone_record.hpp"
#include "scripting/platform_apis_hub.hpp"
#include "heap/heap.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

namespace Zepra::Runtime {
class VM;
}

namespace Zepra::WebCore {

class PortEnd;
struct MessagePipe;

/// One side of a pipe between two ports
struct PortRef {
    std::shared_ptr<MessagePipe> pipe;
    int side = 0;
};

/// The ports of a message on its way. Those nobody received are closed with it
struct SentPorts {
    SentPorts() = default;
    ~SentPorts();
    SentPorts(const SentPorts&) = delete;
    SentPorts& operator=(const SentPorts&) = delete;
    std::vector<PortRef> refs;
};

/// A message on its way: the serialized data and the ports sent along. Both
/// ends are in this process, so the data stays a record: as bytes, a large
/// ArrayBuffer would be copied twice more.
struct PortMessage {
    ClonedRecord data;
    std::shared_ptr<SentPorts> ports;   // null without any
};

class MessagingRealm : public std::enable_shared_from_this<MessagingRealm> {
public:
    /// What the realm needs from its page or worker
    struct Host {
        /// Queues a task of the realm's event loop and wakes it
        std::function<void(std::function<void()>)> postTask;
        /// Makes an event the browser's own (isTrusted)
        std::function<void(Zepra::Runtime::Object*)> trust;
    };
    /// A message as the receiving realm has it
    struct Received {
        Zepra::Runtime::Value data;
        Zepra::Runtime::Value ports;   // a frozen array
    };

    MessagingRealm(Zepra::Runtime::VM* vm, Host host);
    ~MessagingRealm();
    MessagingRealm(const MessagingRealm&) = delete;
    MessagingRealm& operator=(const MessagingRealm&) = delete;

    /// The realm of a VM, or null
    static MessagingRealm* of(Zepra::Runtime::VM* vm);

    /// Defines the classes. `script` is the value of messagePortScript() in
    /// this realm, which has __zepraDefineGlobal and MessageEvent by then
    void install(const Zepra::Runtime::Value& script);
    /// The page or worker is ending: its ports are closed for good
    void leave();

    /// StructuredSerializeWithTransfer (HTML 2.7.7). `transfer` is what
    /// postMessage() was given: a sequence, options with one, or undefined.
    /// Throws a DataCloneError whose message starts with `what`; else the
    /// ports and buffers of the list are out of this realm.
    PortMessage send(const Zepra::Runtime::Value& data, const Zepra::Runtime::Value& transfer, const std::string& what);
    /// StructuredDeserializeWithTransfer. Only once for a message with ports.
    /// The caller has a CellHeap::Hold for as long as it holds the values
    Received receive(const PortMessage& message);
    /// structuredClone(data, { transfer })
    Zepra::Runtime::Value clone(const Zepra::Runtime::Value& data, const Zepra::Runtime::Value& transfer,
                                const std::string& what);

private:
    friend class PortEnd;
    struct Transfer;

    PortMessage send(const Zepra::Runtime::Value& data, const Zepra::Runtime::Value& transfer, const std::string& what,
                     const PortEnd* source);
    void check(const Transfer& transfer, const std::string& what, const PortEnd* source) const;
    [[noreturn]] void refuse(const std::string& message) const;
    Zepra::Runtime::Value makePort(const PortRef& ref);
    void attach(PortEnd* end, Zepra::Runtime::Object* port);
    void schedule(const PortRef& to);
    void deliver(const PortRef& to, uint64_t stay);
    static void post(const PortRef& to, PortMessage message);
    static void detach(PortEnd* end, bool dying);
    static bool attached(const PortEnd* end);
    void trace(Zepra::Runtime::Tracer& tracer) const;

    Zepra::Runtime::VM* vm_;
    Host host_;
    bool ended_ = false;
    std::unordered_set<std::shared_ptr<MessagePipe>> pipes_;   // with a side attached here
    // The script's functions
    Zepra::Runtime::Function* sequence_ = nullptr;   // (transfer, what) -> an array
    Zepra::Runtime::Function* newPort_ = nullptr;    // (end) -> a port
    Zepra::Runtime::Function* fire_ = nullptr;       // (port, data, ports, whether the data could be made)
    Zepra::Runtime::RootTracer roots_{[this](Zepra::Runtime::Tracer& t) { trace(t); }};
};

/// Whether it is a MessagePort, of any realm
bool isMessagePort(const Zepra::Runtime::Object* object);

/// The classes; evaluates to the function MessagingRealm::install() takes
const char* messagePortScript();

} // namespace Zepra::WebCore
