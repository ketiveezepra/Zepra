// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file websocket_bindings.cpp
 * @brief The WebSocket interface. See websocket_bindings.hpp
 *
 * The interface itself is script (kWebSocketScript) on four native hooks.
 * A realm keeps, per WebSocket that is not closed, its connection; the
 * script objects are kept alive by a hidden global (' webSockets', by id)
 * for as long, since a WebSocket that can still fire events must not be
 * collected (WebSockets "Garbage collection").
 */

#include "scripting/websocket_bindings.hpp"
#include "scripting/websocket_connection.hpp"
#include "scripting/main_thread_wake.hpp"
#include "scripting/page_url.hpp"
#include "scripting/request_body.hpp"

#include "browser/user_agent.hpp"

#include "cookie_manager.hpp"
#include "hsts_store.hpp"

#include "runtime/async/promise.hpp"
#include "runtime/execution/js_error.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"

#include <arpa/inet.h>

#include <algorithm>
#include <ctime>
#include <deque>
#include <iostream>
#include <map>
#include <mutex>
#include <vector>

namespace Zepra::WebCore {

using namespace Zepra::Runtime;

namespace {

const char* const kStoreName = " webSockets";

/// A Close frame's reason may not be longer than this in UTF-8 (RFC 6455 section 5.5)
constexpr size_t kMaxReasonBytes = 123;

Value str(const std::string& text) { return Value::string(Zepra::Runtime::collectable(new String(text))); }

bool isFunction(const Value& value) { return value.isObject() && value.asObject()->isFunction(); }

std::string lower(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

/// Throws a DOMException (the realm's own, else an Error with that name)
[[noreturn]] void throwDomException(VM* vm, const std::string& name, const std::string& message) {
    Value ctor = vm->getGlobal("DOMException");
    if (isFunction(ctor)) {
        Value error = vm->construct(static_cast<Function*>(ctor.asObject()), {str(message), str(name)});
        throw ThrownException(error);
    }
    Value error = vm->newError("Error", message);
    if (error.isObject()) error.asObject()->set("name", str(name));
    throw ThrownException(error);
}

/// `text` as well-formed UTF-8: what is not (a lone surrogate of a script
/// string) becomes U+FFFD, as converting to a USVString does
std::string wellFormedUtf8(std::string text) {
    if (WebSocketConnection::isValidUtf8(text)) return text;
    std::string out;
    out.reserve(text.size());
    size_t i = 0;
    while (i < text.size()) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        size_t length = c < 0x80 ? 1 : (c >= 0xC2 && c <= 0xDF) ? 2 : (c >= 0xE0 && c <= 0xEF) ? 3
                      : (c >= 0xF0 && c <= 0xF4) ? 4 : 0;
        if (length > 0 && i + length <= text.size() && WebSocketConnection::isValidUtf8(text.substr(i, length))) {
            out.append(text, i, length);
            i += length;
            continue;
        }
        out += "\xEF\xBF\xBD";
        // A surrogate written as three bytes is one character lost, not three
        const bool surrogate = c == 0xED && i + 2 < text.size() &&
                               (static_cast<unsigned char>(text[i + 1]) & 0xE0) == 0xA0 &&
                               (static_cast<unsigned char>(text[i + 2]) & 0xC0) == 0x80;
        i += surrogate ? 3 : 1;
    }
    return out;
}

/// Whether `protocol` may stand in Sec-WebSocket-Protocol: a token of RFC 7230
bool isProtocolToken(const std::string& protocol) {
    if (protocol.empty()) return false;
    for (unsigned char c : protocol) {
        if (c < 0x21 || c > 0x7E) return false;
        if (std::string("()<>@,;:\\\"/[]?={}").find(static_cast<char>(c)) != std::string::npos) return false;
    }
    return true;
}

/// Whether `hostname` (as in a PageUrl) is this machine: such an address is
/// potentially trustworthy whatever the scheme (Secure Contexts section 3.1)
bool isLoopbackHost(const std::string& hostname) {
    if (hostname == "localhost" || hostname == "[::1]") return true;
    const std::string suffix = ".localhost";
    if (hostname.size() > suffix.size() &&
        hostname.compare(hostname.size() - suffix.size(), suffix.size(), suffix) == 0) {
        return true;
    }
    unsigned char address[sizeof(in_addr)];
    return inet_pton(AF_INET, hostname.c_str(), address) == 1 && address[0] == 127;
}

/// The default of WebSocketPolicy::mayConnect
bool mixedContentAllows(const std::string& pageUrl, const std::string& url) {
    const PageUrl page = PageUrl::parse(pageUrl);
    if (!page.valid || page.protocol != "https:") return true;
    const PageUrl target = PageUrl::parse(url);
    if (!target.valid || target.protocol != "ws:") return true;
    return isLoopbackHost(target.hostname);
}

/// The http(s): URL whose cookies and HSTS state a ws(s): URL shares
std::string httpTwin(const std::string& url) {
    if (url.compare(0, 4, "wss:") == 0) return "https:" + url.substr(4);
    if (url.compare(0, 3, "ws:") == 0) return "http:" + url.substr(3);
    return url;
}

/// A ws: URL of a host that asked for secure connections only becomes wss: (HSTS)
std::string upgradeIfKnownSecure(const std::string& url) {
    if (url.compare(0, 3, "ws:") != 0) return url;
    const std::string upgraded =
        Zepra::Networking::getHstsStore().upgradeUrl(httpTwin(url), static_cast<int64_t>(std::time(nullptr)));
    if (upgraded.compare(0, 6, "https:") == 0) return "wss:" + upgraded.substr(6);
    return url;
}

// WebSocket and CloseEvent on the native hooks
//   __zepraWebSocketOpen(wrapper, state, url, protocols)
//   __zepraWebSocketSend(id, data, binary, open) -> the bytes of data
//   __zepraWebSocketClose(id, code, reason, act, connecting)   (code -1: none given)
//   __zepraWebSocketBuffered(id)
// The realm reports through wrapper.__deliver(kind, ...): 'open' (protocol,
// extensions), 'message' (data, binary, origin), 'closing' (the server
// started the closing handshake) and 'close' (failed, wasClean, code,
// reason, bytes never sent).
const char* const kWebSocketScript = R"JS(
(function () {
  var open = __zepraWebSocketOpen, push = __zepraWebSocketSend, shut = __zepraWebSocketClose,
      buffered = __zepraWebSocketBuffered;
  var hidden = function (target, name, value) {
    Object.defineProperty(target, name, { value: value, writable: true, configurable: true });
  };
  var domError = function (name, message) {
    if (typeof DOMException === 'function') return new DOMException(message, name);
    var e = new Error(message); e.name = name; return e;
  };
  // WebIDL [Clamp] unsigned short
  var clampShort = function (value) {
    var x = Number(value);
    if (x !== x) return 0;
    x = Math.min(Math.max(x, 0), 65535);
    var f = Math.floor(x), d = x - f;
    return d < 0.5 ? f : d > 0.5 ? f + 1 : (f % 2 === 0 ? f : f + 1);
  };

  var CloseEvent = function CloseEvent(type) {
    if (!(this instanceof CloseEvent)) throw new TypeError("Failed to construct 'CloseEvent': Please use the 'new' operator, this DOM object constructor cannot be called as a function.");
    if (arguments.length < 1) throw new TypeError("Failed to construct 'CloseEvent': 1 argument required, but only 0 present.");
    var init = arguments[1];
    if (init === undefined || init === null) init = {};
    else if (typeof init !== 'object' && typeof init !== 'function') {
      throw new TypeError("Failed to construct 'CloseEvent': The provided value is not of type 'CloseEventInit'.");
    }
    var ev = new Event(String(type), init);
    Object.setPrototypeOf(ev, Object.getPrototypeOf(this));
    hidden(ev, '__close', { wasClean: !!init.wasClean,
                            code: init.code === undefined ? 0 : (Number(init.code) >>> 0) & 0xFFFF,
                            reason: init.reason === undefined ? '' : String(init.reason) });
    return ev;
  };
  CloseEvent.prototype = Object.create(Event.prototype);
  hidden(CloseEvent.prototype, 'constructor', CloseEvent);
  var closeAttribute = function (name) {
    Object.defineProperty(CloseEvent.prototype, name, {
      get: function () { return this.__close[name]; }, enumerable: true, configurable: true });
  };
  closeAttribute('wasClean'); closeAttribute('code'); closeAttribute('reason');
  __zepraDefineGlobal('CloseEvent', CloseEvent);

  // An event of interface C with `init`, and `props` as its attributes
  var makeEvent = function (type, C, init, props) {
    var ev = null;
    try { ev = new C(type, init); } catch (e) { ev = null; }
    if (!ev) ev = new Event(type, {});
    for (var k in props) {
      try { Object.defineProperty(ev, k, { value: props[k], configurable: true, enumerable: true, writable: true }); }
      catch (e) { try { ev[k] = props[k]; } catch (e2) {} }
    }
    return ev;
  };
  var report = function (e) {
    if (typeof reportError === 'function') reportError(e); else setTimeout(function () { throw e; }, 0);
  };

  var CONNECTING = 0, OPEN = 1, CLOSING = 2, CLOSED = 3;
  var WebSocket = function WebSocket(url) {
    if (!(this instanceof WebSocket)) throw new TypeError("Failed to construct 'WebSocket': Please use the 'new' operator, this DOM object constructor cannot be called as a function.");
    if (arguments.length < 1) throw new TypeError("Failed to construct 'WebSocket': 1 argument required, but only 0 present.");
    var protocols = arguments[1], list = [];
    if (typeof protocols === 'string') {
      list.push(protocols);
    } else if (protocols !== undefined) {
      var iterable = protocols !== null && typeof protocols === 'object' &&
                     (Array.isArray(protocols) || (typeof Symbol === 'function' && typeof protocols[Symbol.iterator] === 'function'));
      if (iterable) {
        var items = Array.isArray(protocols) ? protocols : Array.from(protocols);
        for (var i = 0; i < items.length; i++) list.push(String(items[i]));
      } else {
        list.push(String(protocols));
      }
    }
    var state = { id: 0, url: '', readyState: CONNECTING, protocol: '', extensions: '', binaryType: 'blob',
                  dropped: 0, listeners: {}, handlers: {} };
    var address = String(url);
    hidden(this, '__ws', state);
    open(this, state, address, list);
  };
  if (typeof EventTarget === 'function' && EventTarget.prototype) WebSocket.prototype = Object.create(EventTarget.prototype);
  hidden(WebSocket.prototype, 'constructor', WebSocket);
  var constants = { CONNECTING: CONNECTING, OPEN: OPEN, CLOSING: CLOSING, CLOSED: CLOSED };
  for (var name in constants) {
    Object.defineProperty(WebSocket, name, { value: constants[name], enumerable: true });
    Object.defineProperty(WebSocket.prototype, name, { value: constants[name], enumerable: true });
  }
  var attribute = function (name) {
    Object.defineProperty(WebSocket.prototype, name, {
      get: function () { return this.__ws[name]; }, enumerable: true, configurable: true });
  };
  attribute('url'); attribute('readyState'); attribute('protocol'); attribute('extensions');
  // What send() queued and the network has not taken; the bytes given to a
  // closing or closed socket stay counted
  Object.defineProperty(WebSocket.prototype, 'bufferedAmount', {
    get: function () {
      var ws = this.__ws;
      return ws.dropped + (ws.readyState === CLOSED ? 0 : buffered(ws.id));
    }, enumerable: true, configurable: true });
  Object.defineProperty(WebSocket.prototype, 'binaryType', {
    get: function () { return this.__ws.binaryType; },
    set: function (value) {
      value = String(value);
      if (value === 'blob' || value === 'arraybuffer') this.__ws.binaryType = value;
    }, enumerable: true, configurable: true });
  // onopen, onmessage, onerror, onclose: a listener of its own, placed where
  // the handler was first set (HTML "event handlers")
  var handlerAttribute = function (type) {
    Object.defineProperty(WebSocket.prototype, 'on' + type, {
      get: function () {
        var handlers = this.__ws.handlers;
        return Object.prototype.hasOwnProperty.call(handlers, type) ? handlers[type] : null;
      },
      set: function (value) {
        var ws = this.__ws;
        if (typeof value !== 'function' && (typeof value !== 'object' || value === null)) value = null;
        if (!Object.prototype.hasOwnProperty.call(ws.handlers, type)) {
          if (value === null) return;
          var list = Object.prototype.hasOwnProperty.call(ws.listeners, type) ? ws.listeners[type] : (ws.listeners[type] = []);
          list.push({ handler: true, fn: null, once: false, capture: false });
        }
        ws.handlers[type] = value;
      }, enumerable: true, configurable: true });
  };
  handlerAttribute('open'); handlerAttribute('message'); handlerAttribute('error'); handlerAttribute('close');

  hidden(WebSocket.prototype, 'send', function send(data) {
    if (arguments.length < 1) throw new TypeError("Failed to execute 'send' on 'WebSocket': 1 argument required, but only 0 present.");
    var ws = this.__ws;
    if (ws.readyState === CONNECTING) {
      throw domError('InvalidStateError', "Failed to execute 'send' on 'WebSocket': Still in CONNECTING state.");
    }
    var binary = false;
    if (typeof data !== 'string') {
      if (data !== null && typeof data === 'object' &&
          (data instanceof ArrayBuffer || ArrayBuffer.isView(data) || (typeof Blob === 'function' && data instanceof Blob))) {
        binary = true;
      } else {
        data = String(data);
      }
    }
    var size = push(ws.id, data, binary, ws.readyState === OPEN);
    if (ws.readyState !== OPEN) ws.dropped += size;
  });
  hidden(WebSocket.prototype, 'close', function close(code, reason) {
    var ws = this.__ws;
    var given = code !== undefined;
    if (given) {
      code = clampShort(code);
      if (code !== 1000 && (code < 3000 || code > 4999)) {
        throw domError('InvalidAccessError', "Failed to execute 'close' on 'WebSocket': The close code must be either 1000, or between 3000 and 4999. " + code + " is neither.");
      }
    }
    var active = ws.readyState === CONNECTING || ws.readyState === OPEN;
    // Throws a SyntaxError for a reason that is too long, before anything changes
    shut(ws.id, given ? code : -1, reason === undefined ? '' : String(reason), active, ws.readyState === CONNECTING);
    if (active) ws.readyState = CLOSING;
  });

  var captures = function (options) {
    return options === true || !!(options && typeof options === 'object' && options.capture);
  };
  hidden(WebSocket.prototype, 'addEventListener', function addEventListener(type, listener, options) {
    if (!listener) return;
    type = String(type);
    var once = !!(options && typeof options === 'object' && options.once), capture = captures(options);
    var all = this.__ws.listeners;
    var list = Object.prototype.hasOwnProperty.call(all, type) ? all[type] : (all[type] = []);
    for (var i = 0; i < list.length; i++) if (list[i].fn === listener && list[i].capture === capture) return;
    list.push({ handler: false, fn: listener, once: once, capture: capture });
  });
  hidden(WebSocket.prototype, 'removeEventListener', function removeEventListener(type, listener, options) {
    if (!listener) return;
    type = String(type);
    var all = this.__ws.listeners, capture = captures(options);
    var list = Object.prototype.hasOwnProperty.call(all, type) ? all[type] : null;
    if (!list) return;
    for (var i = 0; i < list.length; i++) {
      if (list[i].fn === listener && list[i].capture === capture) {
        // A dispatch under way skips it too (DOM "inner invoke": removed listeners do not run)
        list[i].removed = true;
        list.splice(i, 1);
        return;
      }
    }
  });
  hidden(WebSocket.prototype, 'dispatchEvent', function dispatchEvent(ev) {
    var target = this;
    try { Object.defineProperty(ev, 'target', { value: target, configurable: true }); } catch (e) {}
    try { Object.defineProperty(ev, 'currentTarget', { value: target, configurable: true }); } catch (e) {}
    // stopImmediatePropagation() ends this dispatch too
    var stopped = false, stop = ev.stopImmediatePropagation;
    try {
      Object.defineProperty(ev, 'stopImmediatePropagation', { configurable: true, writable: true, value: function () {
        stopped = true;
        if (typeof stop === 'function') { try { stop.call(ev); } catch (e) {} }
      } });
    } catch (e) {}
    var type = ev.type;
    var ws = this.__ws, all = ws.listeners;
    var list = (Object.prototype.hasOwnProperty.call(all, type) ? all[type] : []).slice();
    for (var i = 0; i < list.length && !stopped; i++) {
      var entry = list[i];
      if (entry.removed) continue;
      // The handler attribute's current value runs at the place of its listener
      var fn = entry.handler ? ws.handlers[type] : entry.fn;
      if (entry.once) this.removeEventListener(type, entry.fn, entry.capture);
      try {
        if (typeof fn === 'function') fn.call(this, ev);
        else if (!entry.handler && fn && typeof fn.handleEvent === 'function') fn.handleEvent(ev);
      } catch (e) { report(e); }
    }
    try { delete ev.stopImmediatePropagation; } catch (e) {}
    try { Object.defineProperty(ev, 'currentTarget', { value: null, configurable: true }); } catch (e) {}
    return !ev.defaultPrevented;
  });
  hidden(WebSocket.prototype, '__deliver', function (kind, a, b, c, d, e) {
    var ws = this.__ws;
    if (ws.readyState === CLOSED) return;
    if (kind === 'open') {
      // close() before the handshake ended: the socket closes without having opened
      if (ws.readyState !== CONNECTING) return;
      ws.readyState = OPEN;
      ws.protocol = a;
      ws.extensions = b;
      this.dispatchEvent(makeEvent('open', Event, {}, {}));
    } else if (kind === 'message') {
      if (ws.readyState !== OPEN) return;
      var data = a;
      if (b && ws.binaryType === 'blob' && typeof Blob === 'function') data = new Blob([a]);
      this.dispatchEvent(makeEvent('message', MessageEvent, {},
                                   { data: data, origin: c, lastEventId: '', source: null, ports: [] }));
    } else if (kind === 'closing') {
      if (ws.readyState === OPEN) ws.readyState = CLOSING;
    } else if (kind === 'close') {
      ws.readyState = CLOSED;
      ws.dropped += e;
      if (a) this.dispatchEvent(makeEvent('error', Event, {}, {}));
      this.dispatchEvent(makeEvent('close', CloseEvent, { wasClean: b, code: c, reason: d }, {}));
    }
  });
  __zepraDefineGlobal('WebSocket', WebSocket);
})();
)JS";

/// The ids of the sockets whose connection queued events, left by the connections' threads
struct ReadyList {
    std::mutex mutex;
    std::vector<int> ids;
};

} // namespace

class WebSocketRealm : public std::enable_shared_from_this<WebSocketRealm> {
public:
    using TaskRunner = std::function<void(const std::function<void()>&, const char*)>;
    using Console = std::function<void(const std::string&, const std::string&)>;

    WebSocketRealm(VM* vm, ScriptContext& page, std::function<std::string()> baseUrl, TaskRunner runTask,
                   Console console)
        : vm_(vm), page_(page), baseUrl_(std::move(baseUrl)), runTask_(std::move(runTask)),
          console_(std::move(console)) {}

    ~WebSocketRealm() {
        // The realm is going: its connections are told 1001 and report nothing more
        for (auto& entry : sockets_) {
            if (entry.second.connection) entry.second.connection->abandon();
        }
    }

    WebSocketRealm(const WebSocketRealm&) = delete;
    WebSocketRealm& operator=(const WebSocketRealm&) = delete;

    void install();
    /// A worker's realm: it follows its page's policy and is pumped with it
    void attachTo(const std::shared_ptr<WebSocketRealm>& parent) {
        parent_ = parent;
        if (parent) parent->workers_.push_back(weak_from_this());
    }
    void setPolicy(WebSocketPolicy policy) { policy_ = std::move(policy); }
    void pump();
    size_t openCount() const;

private:
    /// A WebSocket that is not closed
    struct Socket {
        std::shared_ptr<WebSocketConnection> connection;   // null: never started (refused)
        std::string url;       // the connection's (wss: when a ws: URL was upgraded)
        std::string origin;    // of the WebSocket's url: the origin of its message events
    };
    /// What a connection reported, waiting for its task
    struct Pending {
        int id = 0;
        WebSocketEvent event;
    };

    Value open(const std::vector<Value>& args);
    Value send(const std::vector<Value>& args);
    Value close(const std::vector<Value>& args);
    Value buffered(const std::vector<Value>& args);

    Socket* find(int id) {
        auto it = sockets_.find(id);
        return it == sockets_.end() ? nullptr : &it->second;
    }
    WebSocketPolicy policy() const {
        if (auto parent = parent_.lock()) return parent->policy_;
        return policy_;
    }
    void log(const std::string& level, const std::string& text) const {
        if (console_) {
            console_(level, text);
        } else if (auto parent = parent_.lock()) {
            parent->log(level, text);
        }
    }
    void drain();
    void handle(Pending& item, const TaskRunner& run);
    void deliver(const TaskRunner& run, int id, const std::function<std::vector<Value>()>& arguments);

    VM* vm_ = nullptr;
    ScriptContext& page_;
    std::function<std::string()> baseUrl_;
    TaskRunner runTask_;
    Console console_;
    WebSocketPolicy policy_;
    std::weak_ptr<WebSocketRealm> parent_;                  // a worker's: its page's realm
    std::vector<std::weak_ptr<WebSocketRealm>> workers_;    // a page's: its workers' realms
    std::shared_ptr<ReadyList> ready_ = std::make_shared<ReadyList>();
    std::map<int, Socket> sockets_;
    std::deque<Pending> queue_;   // in order; what waits while the page's scripts are held stays here
    int nextId_ = 1;
    bool draining_ = false;
};

void WebSocketRealm::install() {
    if (!vm_) return;
    vm_->setGlobal(kStoreName, Value::object(Zepra::Runtime::collectable(new Object())));

    std::weak_ptr<WebSocketRealm> weak = weak_from_this();
    vm_->setGlobal("__zepraWebSocketOpen", Value::object(createNativeFunction("__zepraWebSocketOpen",
        [weak](Context*, const std::vector<Value>& args) -> Value {
            auto realm = weak.lock();
            if (!realm) throw JSError("Error", "Failed to construct 'WebSocket': the page is gone");
            return realm->open(args);
        }, 4)));
    vm_->setGlobal("__zepraWebSocketSend", Value::object(createNativeFunction("__zepraWebSocketSend",
        [weak](Context*, const std::vector<Value>& args) -> Value {
            auto realm = weak.lock();
            return realm ? realm->send(args) : Value::number(0);
        }, 4)));
    vm_->setGlobal("__zepraWebSocketClose", Value::object(createNativeFunction("__zepraWebSocketClose",
        [weak](Context*, const std::vector<Value>& args) -> Value {
            auto realm = weak.lock();
            return realm ? realm->close(args) : Value::undefined();
        }, 4)));
    vm_->setGlobal("__zepraWebSocketBuffered", Value::object(createNativeFunction("__zepraWebSocketBuffered",
        [weak](Context*, const std::vector<Value>& args) -> Value {
            auto realm = weak.lock();
            return realm ? realm->buffered(args) : Value::number(0);
        }, 1)));
}

// new WebSocket(url, protocols): args are the new object, its state object,
// the URL and the protocols as an array of strings
Value WebSocketRealm::open(const std::vector<Value>& args) {
    if (args.size() < 4 || !args[0].isObject() || !args[1].isObject()) return Value::undefined();
    const std::string failure = "Failed to construct 'WebSocket': ";
    const std::string given = args[2].toString();
    const std::string pageUrl = page_.pageUrl();
    PageUrl url = PageUrl::resolve(baseUrl_ ? baseUrl_() : pageUrl, given);
    if (!url.valid) throwDomException(vm_, "SyntaxError", failure + "The URL '" + given + "' is invalid.");
    if (url.protocol == "http:") url.protocol = "ws:";
    else if (url.protocol == "https:") url.protocol = "wss:";
    if (url.protocol != "ws:" && url.protocol != "wss:") {
        throwDomException(vm_, "SyntaxError", failure + "The URL's scheme must be either 'http', 'https', 'ws', or 'wss'. '" +
                                              url.protocol.substr(0, url.protocol.size() - 1) + "' is not allowed.");
    }
    if (url.hostname.empty()) throwDomException(vm_, "SyntaxError", failure + "The URL '" + given + "' is invalid.");
    if (url.hasFragment) {
        throwDomException(vm_, "SyntaxError", failure + "The URL contains a fragment identifier ('" + url.fragment +
                                              "'). Fragment identifiers are not allowed in WebSocket URLs.");
    }

    std::vector<std::string> protocols;
    if (args[3].isObject()) {
        const Object* list = args[3].asObject();
        std::vector<std::string> seen;
        for (size_t i = 0; i < list->length(); ++i) {
            const std::string protocol = list->get(static_cast<uint32_t>(i)).toString();
            if (!isProtocolToken(protocol)) {
                throwDomException(vm_, "SyntaxError", failure + "The subprotocol '" + protocol + "' is invalid.");
            }
            const std::string folded = lower(protocol);
            if (std::find(seen.begin(), seen.end(), folded) != seen.end()) {
                throwDomException(vm_, "SyntaxError", failure + "The subprotocol '" + protocol + "' is duplicated.");
            }
            seen.push_back(folded);
            protocols.push_back(protocol);
        }
    }

    const int id = nextId_++;
    Socket socket;
    socket.origin = url.origin();
    const std::string href = url.href();
    socket.url = upgradeIfKnownSecure(href);
    Object* state = args[1].asObject();
    state->set("id", Value::number(id));
    state->set("url", str(href));
    Value store = vm_->getGlobal(kStoreName);
    if (store.isObject()) store.asObject()->set("s" + std::to_string(id), args[0]);

    const WebSocketPolicy rules = policy();
    const bool allowed = rules.mayConnect ? rules.mayConnect(pageUrl, socket.url) : mixedContentAllows(pageUrl, socket.url);
    if (!allowed) {
        // Refused connections fail like those the network refused, after the constructor returned
        Pending refused;
        refused.id = id;
        refused.event.kind = WebSocketEvent::Kind::Closed;
        refused.event.failed = true;
        refused.event.error = "the page may not connect to it (an insecure connection from a secure page)";
        queue_.push_back(std::move(refused));
        sockets_[id] = std::move(socket);
        wakeMainThread();
        return Value::undefined();
    }

    WebSocketRequest request;
    request.url = socket.url;
    request.protocols = std::move(protocols);
    request.origin = PageUrl::parse(pageUrl).origin();
    request.userAgent = rules.userAgent.empty() ? std::string(Zepra::Networking::kUserAgent) : rules.userAgent;
    if (rules.cookiesFor) {
        request.cookies = rules.cookiesFor(socket.url, pageUrl);
    } else {
        Zepra::Networking::CookieContext context;
        context.initiator = pageUrl;
        request.cookies = Zepra::Networking::getCookieManager().getCookiesForUrl(httpTwin(socket.url), context);
    }
    // Called on the connection's thread: it only notes which socket has news
    std::weak_ptr<ReadyList> ready = ready_;
    socket.connection = WebSocketConnection::start(std::move(request), [ready, id] {
        std::shared_ptr<ReadyList> list = ready.lock();
        if (!list) return;   // the realm is gone
        {
            std::lock_guard<std::mutex> lock(list->mutex);
            if (list->ids.empty() || list->ids.back() != id) list->ids.push_back(id);
        }
        wakeMainThread();
    });
    sockets_[id] = std::move(socket);
    return Value::undefined();
}

// send(): args are the id, the data, whether it is binary and whether the
// socket is open. The answer is the size of the data in bytes.
Value WebSocketRealm::send(const std::vector<Value>& args) {
    if (args.size() < 4) return Value::number(0);
    std::string bytes;
    const bool binary = args[2].toBoolean();
    if (binary) {
        std::string type;
        extractBody(vm_, args[1], bytes, type);
    } else {
        bytes = wellFormedUtf8(args[1].toString());
    }
    const double size = static_cast<double>(bytes.size());
    if (args[3].toBoolean()) {
        Socket* socket = find(static_cast<int>(args[0].toNumber()));
        if (socket && socket->connection) socket->connection->send(std::move(bytes), binary);
    }
    return Value::number(size);
}

// close(): args are the id, the code (-1: none), the reason, whether the
// socket is connecting or open, and whether it is connecting: such a socket
// fails, also when its handshake has ended and its open event only waits
Value WebSocketRealm::close(const std::vector<Value>& args) {
    if (args.size() < 4) return Value::undefined();
    const std::string reason = wellFormedUtf8(args[2].toString());
    if (reason.size() > kMaxReasonBytes) {
        throwDomException(vm_, "SyntaxError", "Failed to execute 'close' on 'WebSocket': The close reason must not be "
                                              "greater than 123 UTF-8 bytes.");
    }
    if (!args[3].toBoolean()) return Value::undefined();
    Socket* socket = find(static_cast<int>(args[0].toNumber()));
    const bool connecting = args.size() > 4 && args[4].toBoolean();
    if (socket && socket->connection) {
        socket->connection->close(static_cast<int>(args[1].toNumber()), reason, connecting);
    }
    return Value::undefined();
}

Value WebSocketRealm::buffered(const std::vector<Value>& args) {
    Socket* socket = args.empty() ? nullptr : find(static_cast<int>(args[0].toNumber()));
    if (!socket || !socket->connection) return Value::number(0);
    return Value::number(static_cast<double>(socket->connection->bufferedAmount()));
}

size_t WebSocketRealm::openCount() const {
    size_t count = sockets_.size();
    for (const auto& entry : workers_) {
        if (auto worker = entry.lock()) count += worker->sockets_.size();
    }
    return count;
}

void WebSocketRealm::pump() {
    // A task may end a realm (a worker is terminated, the page closes):
    // nothing of a realm is used once it is gone
    std::weak_ptr<WebSocketRealm> alive = weak_from_this();
    drain();
    if (alive.expired()) return;
    workers_.erase(std::remove_if(workers_.begin(), workers_.end(),
                                  [](const std::weak_ptr<WebSocketRealm>& w) { return w.expired(); }),
                   workers_.end());
    const std::vector<std::weak_ptr<WebSocketRealm>> workers = workers_;
    for (const auto& entry : workers) {
        WebSocketRealm* worker = entry.lock().get();   // owned by its WorkerInstance
        if (worker) worker->drain();
        if (alive.expired()) return;
    }
}

// Each event a connection reported is one task, in the order they happened
void WebSocketRealm::drain() {
    if (draining_ || !runTask_) return;
    std::vector<int> news;
    {
        std::lock_guard<std::mutex> lock(ready_->mutex);
        news.swap(ready_->ids);
    }
    for (int id : news) {
        Socket* socket = find(id);
        if (!socket || !socket->connection) continue;
        for (WebSocketEvent& event : socket->connection->takeEvents()) {
            Pending item;
            item.id = id;
            item.event = std::move(event);
            queue_.push_back(std::move(item));
        }
    }
    if (queue_.empty()) return;

    std::weak_ptr<WebSocketRealm> alive = weak_from_this();
    // A copy: the realm, and its members with it, may go during a task
    const TaskRunner run = runTask_;
    draining_ = true;
    try {
        while (!queue_.empty()) {
            // A page whose scripts are held (a dialog, a debugger pause) runs
            // no task: the rest waits, in order
            if (page_.scriptsHeld()) break;
            Pending item = std::move(queue_.front());
            queue_.pop_front();
            handle(item, run);
            if (alive.expired()) return;
        }
    } catch (...) {
        if (!alive.expired()) draining_ = false;
        throw;
    }
    draining_ = false;
    if (!queue_.empty()) wakeMainThread();
}

void WebSocketRealm::handle(Pending& item, const TaskRunner& run) {
    const int id = item.id;
    Socket* socket = find(id);
    if (!socket) return;
    WebSocketEvent& event = item.event;
    switch (event.kind) {
        case WebSocketEvent::Kind::Open: {
            if (!event.setCookies.empty()) {
                const std::string pageUrl = page_.pageUrl();
                const WebSocketPolicy rules = policy();
                if (rules.storeCookies) {
                    rules.storeCookies(socket->url, pageUrl, event.setCookies);
                } else {
                    Zepra::Networking::CookieContext context;
                    context.initiator = pageUrl;
                    const std::string twin = httpTwin(socket->url);
                    for (const std::string& value : event.setCookies) {
                        Zepra::Networking::getCookieManager().setCookie(value, twin, context);
                    }
                }
            }
            deliver(run, id, [&event] {
                return std::vector<Value>{str("open"), str(event.protocol), str(event.extensions)};
            });
            return;
        }
        case WebSocketEvent::Kind::Text: {
            const std::string origin = socket->origin;
            deliver(run, id, [&event, &origin] {
                return std::vector<Value>{str("message"), str(event.data), Value::boolean(false), str(origin)};
            });
            return;
        }
        case WebSocketEvent::Kind::Binary: {
            const std::string origin = socket->origin;
            VM* vm = vm_;
            deliver(run, id, [&event, &origin, vm] {
                return std::vector<Value>{str("message"), makeArrayBuffer(vm, event.data), Value::boolean(true),
                                          str(origin)};
            });
            return;
        }
        case WebSocketEvent::Kind::Closing: {
            deliver(run, id, [] { return std::vector<Value>{str("closing")}; });
            return;
        }
        case WebSocketEvent::Kind::Closed: {
            // The connection is over. Natives find no socket from here on;
            // the script object stays reachable until its close event was fired.
            const double unsent = socket->connection ? static_cast<double>(socket->connection->bufferedAmount()) : 0;
            const std::string url = socket->url;
            sockets_.erase(id);
            if (event.failed) log("error", "WebSocket connection to '" + url + "' failed: " + event.error);
            std::weak_ptr<WebSocketRealm> alive = weak_from_this();
            VM* vm = vm_;
            deliver(run, id, [&event, unsent] {
                return std::vector<Value>{str("close"), Value::boolean(event.failed), Value::boolean(event.wasClean),
                                          Value::number(static_cast<double>(event.code)), str(event.data),
                                          Value::number(unsent)};
            });
            if (alive.expired()) return;
            Value store = vm->getGlobal(kStoreName);
            if (store.isObject()) store.asObject()->deleteProperty("s" + std::to_string(id));
            return;
        }
    }
}

// Calls the script object's __deliver as a task. The arguments are made
// inside the task, so nothing of script is held across its start.
void WebSocketRealm::deliver(const TaskRunner& run, int id, const std::function<std::vector<Value>()>& arguments) {
    VM* vm = vm_;
    const std::string key = "s" + std::to_string(id);
    run([vm, &key, &arguments] {
        Value store = vm->getGlobal(kStoreName);
        if (!store.isObject()) return;
        Value wrapper = store.asObject()->get(key);
        if (!wrapper.isObject()) return;
        Value fn = vm->getMember(wrapper, "__deliver");
        if (isFunction(fn)) callValue(vm, fn, wrapper, arguments());
    }, "WebSocket event");
}

std::shared_ptr<WebSocketRealm> installWebSockets(ScriptContext& page, WebSocketHooks hooks) {
    VM* vm = page.vm();
    if (!vm) return nullptr;
    auto realm = std::make_shared<WebSocketRealm>(vm, page, nullptr, std::move(hooks.runPageTask),
                                                  std::move(hooks.console));
    realm->install();
    ScriptResult result = page.evaluate(kWebSocketScript, "<zepra-websocket>");
    if (!result.success) std::cerr << "[WebSocket] page bindings failed to install: " << result.error << std::endl;
    return realm;
}

std::shared_ptr<WebSocketRealm> installWorkerWebSockets(Zepra::Runtime::VM* vm, ScriptContext& page,
                                                        std::function<std::string()> baseUrl,
                                                        std::function<void(const std::function<void()>&)> runTask) {
    if (!vm) return nullptr;
    WebSocketRealm::TaskRunner runner;
    if (runTask) runner = [run = std::move(runTask)](const std::function<void()>& task, const char*) { run(task); };
    auto realm = std::make_shared<WebSocketRealm>(vm, page, std::move(baseUrl), std::move(runner), nullptr);
    realm->install();
    WebSocketRealm* parent = page.webSocketRealm();
    realm->attachTo(parent ? parent->shared_from_this() : nullptr);
    return realm;
}

const std::string& webSocketScript() {
    static const std::string script = kWebSocketScript;
    return script;
}

void setWebSocketPolicy(ScriptContext& page, WebSocketPolicy policy) {
    if (WebSocketRealm* realm = page.webSocketRealm()) realm->setPolicy(std::move(policy));
}

void pumpWebSockets(WebSocketRealm* realm) {
    if (realm) realm->pump();
}

size_t openWebSocketCount(const ScriptContext& page) {
    const WebSocketRealm* realm = page.webSocketRealm();
    return realm ? realm->openCount() : 0;
}

} // namespace Zepra::WebCore
