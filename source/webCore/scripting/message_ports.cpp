// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file message_ports.cpp
 * @brief MessageChannel, MessagePort and message transfer (see message_ports.hpp)
 */

#include "scripting/message_ports.hpp"
#include "scripting/platform_apis_realm.hpp"

#include "builtins/typed_array.hpp"
#include "runtime/async/promise.hpp"
#include "runtime/execution/js_error.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/object_operations.hpp"

#include <deque>
#include <optional>
#include <unordered_map>
#include <utility>

namespace Zepra::WebCore {

using namespace Zepra::Runtime;
namespace B = Zepra::Builtins;

struct MessagePipe {
    struct Side {
        MessagingRealm* realm = nullptr;    // null on its way, and once closed
        PortEnd* end = nullptr;             // the port's, in that realm
        bool started = false;
        bool closed = false;
        uint64_t stay = 0;                  // counts its realms: a task of an earlier stay does nothing
        std::deque<PortMessage> waiting;    // sent to it; once started, with a task each
    };
    Side sides[2];
};

/// A port's end of its pipe, in script's hands: `__end` of the port, for
/// good. The port is detached once its side is no longer attached to this.
/// While both ports are in one realm they keep each other alive, and go
/// together; one whose other is elsewhere is a root (MessagingRealm::trace).
class PortEnd final : public Object {
public:
    explicit PortEnd(PortRef r) : ref(std::move(r)) {}
    ~PortEnd() override { MessagingRealm::detach(this, true); }

    void trace(Tracer& tracer) const override {
        Object::trace(tracer);
        tracer.cell(port);
        tracer.cell(peer);
    }

    const PortRef ref;
    Object* port = nullptr;
    PortEnd* peer = nullptr;   // the other port's, while it is in the same realm
};

namespace {

const char* const kEndKey = "__end";

MessagePipe::Side& sideOf(const PortRef& ref) { return ref.pipe->sides[ref.side]; }
MessagePipe::Side& otherSideOf(const PortRef& ref) { return ref.pipe->sides[1 - ref.side]; }

/// The end of a port, or null for any other object
PortEnd* endOf(const Object* object) {
    if (!object || !object->hasOwnProperty(kEndKey)) return nullptr;
    const auto held = object->getOwnPropertyDescriptor(kEndKey);
    auto* end = held && held->value.isObject() ? dynamic_cast<PortEnd*>(held->value.asObject()) : nullptr;
    return end && end->port == object ? end : nullptr;
}

/// Closes a side no realm has: its messages are lost, and the ports they
/// carry close too (one after the other: a chain of them may be long)
void closeSide(PortRef first) {
    std::vector<PortRef> closing;
    closing.push_back(std::move(first));
    while (!closing.empty()) {
        const PortRef ref = std::move(closing.back());
        closing.pop_back();
        MessagePipe::Side& side = sideOf(ref);
        side.closed = true;
        std::deque<PortMessage> lost;
        lost.swap(side.waiting);
        for (PortMessage& message : lost) {
            if (!message.ports) continue;
            for (PortRef& sent : message.ports->refs) closing.push_back(std::move(sent));
            message.ports->refs.clear();
        }
    }
}

/// The realms that live, by VM (main thread only)
std::unordered_map<VM*, MessagingRealm*>& realms() {
    static auto* all = new std::unordered_map<VM*, MessagingRealm*>();
    return *all;
}

void defineMethod(Object* target, const char* name, size_t arity, NativeFn fn) {
    PropertyDescriptor desc;
    desc.value = Value::object(createNativeFunction(name, std::move(fn), arity));
    target->defineProperty(name, desc);
}

Value argument(const std::vector<Value>& args, size_t index) {
    return index < args.size() ? args[index] : Value::undefined();
}

/// The end `this.__end` of a method called on something is, or a TypeError
PortEnd* endArgument(const std::vector<Value>& args) {
    const Value given = argument(args, 0);
    auto* end = given.isObject() ? dynamic_cast<PortEnd*>(given.asObject()) : nullptr;
    if (!end) throw JSError("TypeError", "Illegal invocation");
    return end;
}

}  // namespace

SentPorts::~SentPorts() {
    for (PortRef& ref : refs) if (!sideOf(ref).end) closeSide(std::move(ref));
}

bool isMessagePort(const Object* object) { return endOf(object) != nullptr; }

// ============================================================================
// The realm
// ============================================================================

MessagingRealm::MessagingRealm(VM* vm, Host host) : vm_(vm), host_(std::move(host)) { realms()[vm_] = this; }

MessagingRealm::~MessagingRealm() {
    leave();
    auto it = realms().find(vm_);
    if (it != realms().end() && it->second == this) realms().erase(it);
}

MessagingRealm* MessagingRealm::of(VM* vm) {
    auto it = realms().find(vm);
    return it == realms().end() ? nullptr : it->second;
}

void MessagingRealm::install(const Value& script) {
    if (!vm_ || !Ops::isCallable(script)) return;
    CellHeap::Hold hold;
    std::weak_ptr<MessagingRealm> weak = weak_from_this();
    auto* natives = new Object();
    // channel(): two entangled ports
    defineMethod(natives, "channel", 0, [weak](Context*, const std::vector<Value>&) -> Value {
        auto realm = weak.lock();
        if (!realm) return Value::undefined();
        auto pipe = std::make_shared<MessagePipe>();
        auto* ports = new Array();
        for (int side : {0, 1}) ports->push(realm->makePort({pipe, side}));
        return Value::object(ports);
    });
    // send(end, data, transfer): a message for the port at the other end
    defineMethod(natives, "send", 3, [weak](Context*, const std::vector<Value>& args) -> Value {
        auto realm = weak.lock();
        PortEnd* end = endArgument(args);
        if (!realm || !attached(end)) return Value::undefined();
        PortMessage message = realm->send(argument(args, 1), argument(args, 2),
                                          "Failed to execute 'postMessage' on 'MessagePort': ", end);
        if (message.ports) {
            // The port it is for is on its way in it: nobody can ever read it
            for (const PortRef& sent : message.ports->refs) if (sent.pipe == end->ref.pipe) return Value::undefined();
        }
        post({end->ref.pipe, 1 - end->ref.side}, std::move(message));
        return Value::undefined();
    });
    defineMethod(natives, "start", 1, [](Context*, const std::vector<Value>& args) -> Value {
        PortEnd* end = endArgument(args);
        if (!attached(end)) return Value::undefined();
        MessagePipe::Side& side = sideOf(end->ref);
        if (std::exchange(side.started, true)) return Value::undefined();
        for (size_t i = side.waiting.size(); i > 0; --i) side.realm->schedule(end->ref);
        return Value::undefined();
    });
    defineMethod(natives, "close", 1, [](Context*, const std::vector<Value>& args) -> Value {
        PortEnd* end = endArgument(args);
        if (!attached(end)) return Value::undefined();
        detach(end, false);
        closeSide(end->ref);
        return Value::undefined();
    });
    defineMethod(natives, "trust", 1, [weak](Context*, const std::vector<Value>& args) -> Value {
        auto realm = weak.lock();
        if (realm && realm->host_.trust && argument(args, 0).isObject()) realm->host_.trust(args[0].asObject());
        return Value::undefined();
    });
    const Value made = vm_->call(static_cast<Function*>(script.asObject()), Value::undefined(), {Value::object(natives)});
    if (!made.isObject()) return;
    Function** const slots[] = {&sequence_, &newPort_, &fire_};
    for (uint32_t i = 0; i < 3; ++i) {
        const Value fn = made.asObject()->get(i);
        if (Ops::isCallable(fn)) *slots[i] = static_cast<Function*>(fn.asObject());
    }
}

// The cells are left alone: they may be garbage that waits to be freed
void MessagingRealm::leave() {
    ended_ = true;
    const auto pipes = std::exchange(pipes_, {});
    for (const auto& pipe : pipes) {
        for (int i : {0, 1}) {
            MessagePipe::Side& side = pipe->sides[i];
            if (side.realm != this) continue;
            side.realm = nullptr;
            side.end = nullptr;
            side.started = false;
            ++side.stay;
            closeSide({pipe, i});
        }
    }
}

// A started port nothing in its realm reaches still gets messages when its
// other is elsewhere, or when some are waiting. One that is not started can
// not be started any more: it goes, which closes the channel for the other.
void MessagingRealm::trace(Tracer& tracer) const {
    for (const Function* fn : {sequence_, newPort_, fire_}) tracer.cell(fn);
    for (const auto& pipe : pipes_) {
        for (int i : {0, 1}) {
            const MessagePipe::Side& side = pipe->sides[i];
            const MessagePipe::Side& other = pipe->sides[1 - i];
            if (side.realm != this) continue;
            if (side.started && (!side.waiting.empty() || (!other.closed && other.realm != this))) tracer.cell(side.end);
        }
    }
}

// ============================================================================
// Ports
// ============================================================================

bool MessagingRealm::attached(const PortEnd* end) { return sideOf(end->ref).end == end; }

Value MessagingRealm::makePort(const PortRef& ref) {
    auto* end = new PortEnd(ref);
    const Value port = newPort_ ? vm_->call(newPort_, Value::undefined(), {Value::object(end)}) : Value::undefined();
    if (port.isObject()) attach(end, port.asObject());
    else closeSide(ref);
    return port;
}

void MessagingRealm::attach(PortEnd* end, Object* port) {
    end->port = port;
    end->gcWrite(port);
    MessagePipe::Side& side = sideOf(end->ref);
    if (side.end) return;
    if (ended_) {
        closeSide(end->ref);
        return;
    }
    side.realm = this;
    side.end = end;
    ++side.stay;
    pipes_.insert(end->ref.pipe);
    const MessagePipe::Side& other = otherSideOf(end->ref);
    if (other.realm != this) return;
    end->peer = other.end;
    end->gcWrite(other.end);
    other.end->peer = end;
    other.end->gcWrite(end);
}

// The port's side is in no realm from now on. `dying`: a collection found
// the port dead, and with it any other it knew
void MessagingRealm::detach(PortEnd* end, bool dying) {
    if (!attached(end)) return;
    MessagePipe::Side& side = sideOf(end->ref);
    if (!dying && end->peer) {
        end->peer->peer = nullptr;
        end->peer = nullptr;
    }
    MessagingRealm* realm = std::exchange(side.realm, nullptr);
    side.end = nullptr;
    side.started = false;
    ++side.stay;
    if (otherSideOf(end->ref).realm != realm) realm->pipes_.erase(end->ref.pipe);
    if (dying) closeSide(end->ref);
}

void MessagingRealm::post(const PortRef& to, PortMessage message) {
    MessagePipe::Side& side = sideOf(to);
    if (side.closed) return;
    side.waiting.push_back(std::move(message));
    if (side.started) side.realm->schedule(to);
}

void MessagingRealm::schedule(const PortRef& to) {
    if (!host_.postTask) return;
    host_.postTask([weak = weak_from_this(), to, stay = sideOf(to).stay] {
        if (auto realm = weak.lock()) realm->deliver(to, stay);
    });
}

// Runs in a task of this realm: the port's next message
void MessagingRealm::deliver(const PortRef& to, uint64_t stay) {
    MessagePipe::Side& side = sideOf(to);
    if (side.realm != this || side.stay != stay || side.waiting.empty() || !fire_) return;
    const PortMessage message = std::move(side.waiting.front());
    side.waiting.pop_front();
    std::vector<Value> args;
    {
        CellHeap::Hold hold;
        const Value port = Value::object(side.end->port);
        Received received;
        Value thrown;
        const bool ok = catchAsValue(vm_, [&] { received = receive(message); }, thrown);
        args = {port, ok ? received.data : Value::null(), ok ? received.ports : Value::object(new Array()), Value::boolean(ok)};
    }
    vm_->callTask(fire_, Value::undefined(), args);
}

// ============================================================================
// Messages
// ============================================================================

struct MessagingRealm::Transfer {
    std::vector<Value> list;
    std::vector<Object*> ports;
    std::vector<PortEnd*> ends;   // theirs
    std::vector<B::ArrayBufferObject*> buffers;
};

void MessagingRealm::refuse(const std::string& message) const {
    throw ThrownException(vm_->newDomException("DataCloneError", message));
}

void MessagingRealm::check(const Transfer& transfer, const std::string& what, const PortEnd* source) const {
    std::unordered_set<const Object*> seen;
    for (size_t i = 0; i < transfer.list.size(); ++i) {
        const Value& item = transfer.list[i];
        const std::string at = " at index " + std::to_string(i);
        Object* object = item.isObject() ? item.asObject() : nullptr;
        const PortEnd* end = endOf(object);
        const auto* buffer = end ? nullptr : dynamic_cast<B::ArrayBufferObject*>(object);
        if (!end && !buffer) refuse(what + "Value" + at + " does not have a transferable type.");
        if (!seen.insert(object).second) refuse(what + (end ? "Message port" : "ArrayBuffer") + at + " is a duplicate of an earlier one.");
        if (end && end == source) refuse(what + "Port" + at + " contains the source port.");
        if (end ? !attached(end) : buffer->isDetached()) refuse(what + (end ? "Port" : "ArrayBuffer") + at + " is already detached.");
    }
}

PortMessage MessagingRealm::send(const Value& data, const Value& transfer, const std::string& what) {
    return send(data, transfer, what, nullptr);
}

PortMessage MessagingRealm::send(const Value& data, const Value& transfer, const std::string& what, const PortEnd* source) {
    CellHeap::Hold hold;
    Transfer moving;
    if (!transfer.isNullOrUndefined() && sequence_) {
        const Value str = Value::string(new String(what));
        moving.list = Ops::listFromArrayLike(vm_->call(sequence_, Value::undefined(), {transfer, str}));
    }
    check(moving, what, source);
    for (const Value& item : moving.list) {
        if (PortEnd* end = endOf(item.asObject())) {
            moving.ends.push_back(end);
            moving.ports.push_back(item.asObject());
        } else {
            moving.buffers.push_back(static_cast<B::ArrayBufferObject*>(item.asObject()));
        }
    }
    PortMessage message;
    message.data = serializeForRealms(vm_, data, what, moving.ports);
    // (a getter in the data may have sent one of them away)
    check(moving, what, source);
    if (!moving.ends.empty()) message.ports = std::make_shared<SentPorts>();
    for (PortEnd* end : moving.ends) {
        detach(end, false);
        message.ports->refs.push_back(end->ref);
    }
    for (B::ArrayBufferObject* buffer : moving.buffers) buffer->detach();
    return message;
}

MessagingRealm::Received MessagingRealm::receive(const PortMessage& message) {
    SentPorts coming;   // (those not made here, should one fail, close)
    if (message.ports) coming.refs.swap(message.ports->refs);
    std::vector<Value> ports;
    auto* list = new Array();
    for (const PortRef& ref : coming.refs) {
        ports.push_back(makePort(ref));
        list->push(ports.back());
    }
    Ops::setIntegrityLevel(list, true);
    return {deserializeInRealm(vm_, message.data, ports), Value::object(list)};
}

Value MessagingRealm::clone(const Value& data, const Value& transfer, const std::string& what) {
    CellHeap::Hold hold;
    return receive(send(data, transfer, what)).data;
}

// ============================================================================
// Script
// ============================================================================

const char* messagePortScript() {
    return R"JS(
(function (natives) {
  'use strict';
  // Kept from here on: a page may put its own class in their place (old
  // polyfills do), and what is made below still has to be the browser's
  var EventTarget = globalThis.EventTarget, Event = globalThis.Event, MessageEvent = globalThis.MessageEvent;
  var hidden = function (target, name, value) {
    Object.defineProperty(target, name, { value: value, writable: true, configurable: true });
  };
  // Straight to the browser: the page may replace reportError, and the error
  // may be one it is not to read (VM::wasThrownMuted)
  var report = __zepraReportThrown;
  // The transfer list of postMessage(message, transfer) or (message, { transfer })
  var sequence = function (given, what) {
    if (typeof given === 'object' && typeof given[Symbol.iterator] !== 'function') {
      given = given.transfer;
      if (given === undefined) return [];
    }
    if (given === null || typeof given !== 'object' || typeof given[Symbol.iterator] !== 'function') {
      throw new TypeError(what + 'The provided value cannot be converted to a sequence.');
    }
    return Array.from(given);
  };

  var MessagePort = function MessagePort() { throw new TypeError('Illegal constructor'); };
  if (typeof EventTarget === 'function') MessagePort.prototype = Object.create(EventTarget.prototype);
  var P = MessagePort.prototype;
  hidden(P, 'constructor', MessagePort);
  Object.defineProperty(P, Symbol.toStringTag, { value: 'MessagePort', configurable: true });
  var newPort = function (end) {
    var port = Object.create(P);
    Object.defineProperty(port, '__end', { value: end });
    hidden(port, '__handlers', { message: null, messageerror: null });
    hidden(port, '__listeners', []);
    return port;
  };

  var define = function (ev, name, value) {
    try { Object.defineProperty(ev, name, { value: value, writable: true, enumerable: true, configurable: true }); }
    catch (e) { try { ev[name] = value; } catch (e2) {} }
  };
  var dispatch = function (port, ev) {
    var stopped = false, stop = ev.stopImmediatePropagation;
    define(ev, 'stopImmediatePropagation', function () {
      stopped = true;
      if (typeof stop === 'function') stop.call(ev);
    });
    define(ev, 'target', port);
    define(ev, 'currentTarget', port);
    var handler = Object.prototype.hasOwnProperty.call(port.__handlers, ev.type) ? port.__handlers[ev.type] : null;
    if (handler) { try { handler.call(port, ev); } catch (e) { report(e); } }
    var list = port.__listeners.slice();
    for (var i = 0; i < list.length && !stopped; i++) {
      var l = list[i];
      if (l.type !== ev.type || port.__listeners.indexOf(l) < 0) continue;
      if (l.once) port.__listeners.splice(port.__listeners.indexOf(l), 1);
      try {
        if (typeof l.fn === 'function') l.fn.call(port, ev);
        else if (typeof l.fn.handleEvent === 'function') l.fn.handleEvent(ev);
      } catch (e) { report(e); }
    }
    define(ev, 'currentTarget', null);
    return !ev.defaultPrevented;
  };
  var fire = function (port, data, ports, ok) {
    var init = { data: data, origin: '', lastEventId: '', source: null, ports: ports };
    var ev = new MessageEvent(ok ? 'message' : 'messageerror', init);
    for (var k in init) if (ev[k] !== init[k]) define(ev, k, init[k]);
    natives.trust(ev);
    dispatch(port, ev);
  };

  // The first onmessage starts the port, a listener does not
  Object.defineProperty(P, 'onmessage', {
    get: function () { return this.__handlers.message; },
    set: function (f) { this.__handlers.message = typeof f === 'function' ? f : null; natives.start(this.__end); },
    enumerable: true, configurable: true
  });
  Object.defineProperty(P, 'onmessageerror', {
    get: function () { return this.__handlers.messageerror; },
    set: function (f) { this.__handlers.messageerror = typeof f === 'function' ? f : null; },
    enumerable: true, configurable: true
  });
  hidden(P, 'postMessage', function postMessage(message, transfer) {
    if (arguments.length < 1) throw new TypeError("Failed to execute 'postMessage' on 'MessagePort': 1 argument required, but only 0 present.");
    natives.send(this.__end, message, transfer);
  });
  hidden(P, 'start', function start() { natives.start(this.__end); });
  hidden(P, 'close', function close() { natives.close(this.__end); });
  hidden(P, 'addEventListener', function addEventListener(type, listener, options) {
    if (!listener) return;
    type = String(type);
    var list = this.__listeners;
    for (var i = 0; i < list.length; i++) if (list[i].type === type && list[i].fn === listener) return;
    var given = options !== null && typeof options === 'object' ? options : {};
    if (given.signal) {
      if (given.signal.aborted) return;
      var port = this;
      given.signal.addEventListener('abort', function () { port.removeEventListener(type, listener); });
    }
    list.push({ type: type, fn: listener, once: !!given.once });
  });
  hidden(P, 'removeEventListener', function removeEventListener(type, listener) {
    var list = this.__listeners;
    type = String(type);
    for (var i = 0; i < list.length; i++) if (list[i].type === type && list[i].fn === listener) { list.splice(i, 1); return; }
  });
  hidden(P, 'dispatchEvent', function dispatchEvent(ev) {
    if (!(ev instanceof Event)) throw new TypeError("Failed to execute 'dispatchEvent' on 'EventTarget': parameter 1 is not of type 'Event'.");
    return dispatch(this, ev);
  });

  var MessageChannel = function MessageChannel() {
    if (!(this instanceof MessageChannel)) throw new TypeError("Failed to construct 'MessageChannel': Please use the 'new' operator, this DOM object constructor cannot be called as a function.");
    var ports = natives.channel();
    this.port1 = ports[0]; this.port2 = ports[1];
  };

  __zepraDefineGlobal('MessagePort', MessagePort);
  __zepraDefineGlobal('MessageChannel', MessageChannel);
  return [sequence, newPort, fire];
})
)JS";
}

} // namespace Zepra::WebCore
