// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file eventsource_bindings.cpp
 * @brief EventSource and navigator.sendBeacon. See eventsource_bindings.hpp
 *
 * The EventSource interface itself is script (kEventSourceScript) on three
 * native hooks. The host keeps, per EventSource that is not closed, the
 * connection's state and the stream parser; the script objects are kept
 * alive by a hidden global (' eventSources', by id) for as long, since a
 * connecting or open EventSource must not be collected while it can still
 * fire events (HTML "Garbage collection" of server-sent events).
 */

#include "scripting/eventsource_bindings.hpp"
#include "scripting/eventsource_parser.hpp"
#include "scripting/main_thread_wake.hpp"
#include "scripting/page_url.hpp"
#include "scripting/request_body.hpp"

#include "runtime/async/promise.hpp"
#include "runtime/execution/js_error.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <climits>
#include <deque>
#include <iostream>
#include <map>
#include <mutex>
#include <vector>

namespace Zepra::WebCore {

using namespace Zepra::Runtime;

namespace {

/// The reconnection time of an EventSource whose stream gave no `retry`
constexpr uint64_t kDefaultRetryMs = 3000;
/// Failed attempts in a row wait up to this many reconnection times
constexpr uint64_t kMaxBackoff = 16;
/// The bytes of all beacons not yet sent may not pass this (Fetch, keepalive)
constexpr size_t kBeaconLimit = 64 * 1024;

const char* const kStoreName = " eventSources";

Value str(const std::string& text) { return Value::string(Zepra::Runtime::collectable(new String(text))); }

bool isFunction(const Value& value) { return value.isObject() && value.asObject()->isFunction(); }

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

/// A MIME type's essence: what comes before its parameters, lower case, trimmed
std::string mimeEssence(const std::string& contentType) {
    std::string essence = contentType.substr(0, contentType.find(';'));
    const char* const space = " \t\r\n";
    const size_t first = essence.find_first_not_of(space);
    if (first == std::string::npos) return std::string();
    const size_t last = essence.find_last_not_of(space);
    return lower(essence.substr(first, last - first + 1));
}

/// Whether the response's Content-Type is text/event-stream
bool isEventStream(const std::vector<std::pair<std::string, std::string>>& headers) {
    for (const auto& [name, value] : headers) {
        if (lower(name) == "content-type") return mimeEssence(value) == "text/event-stream";
    }
    return false;
}

/// Whether `value` is a CORS-safelisted Content-Type (Fetch, "CORS-safelisted request-header")
bool isSafelistedContentType(const std::string& value) {
    if (value.size() > 128) return false;
    for (unsigned char c : value) {
        if ((c < 0x20 && c != 0x09) || c == 0x7F) return false;
        if (std::string("\"():<>?@[\\]{}").find(static_cast<char>(c)) != std::string::npos) return false;
    }
    const std::string essence = mimeEssence(value);
    return essence == "application/x-www-form-urlencoded" || essence == "multipart/form-data" ||
           essence == "text/plain";
}

/// Throws a DOMException (the realm's own, else an Error with that name)
[[noreturn]] void throwDomException(VM* vm, const std::string& name, const std::string& message) {
    throw ThrownException(vm->newDomException(name, message));
}

// EventSource and navigator.sendBeacon on the native hooks
// __zepraEventSourceOpen(wrapper, state, url), __zepraEventSourceClose(id)
// and __zepraSendBeacon(url, data). The host reports through
// wrapper.__deliver(kind, ...): 'open', 'message' (type, data, lastEventId,
// origin) and 'error' (true: reconnecting, false: failed).
const char* const kEventSourceScript = R"JS(
(function () {
  // Kept from here on: a page may put its own class in their place (old
  // polyfills do), and what is made below still has to be the browser's
  var EventTarget = globalThis.EventTarget, Event = globalThis.Event;
  var classes = { Event: Event, MessageEvent: window.MessageEvent };
  var open = __zepraEventSourceOpen, shut = __zepraEventSourceClose, beacon = __zepraSendBeacon;
  var hidden = function (target, name, value) {
    Object.defineProperty(target, name, { value: value, writable: true, configurable: true });
  };
  var makeEvent = function (type, ctorName, props) {
    var ev = null, C = typeof classes[ctorName] === 'function' ? classes[ctorName] : null;
    try { if (C) ev = new C(type, {}); } catch (e) { ev = null; }
    if (!ev) { try { ev = new Event(type, {}); } catch (e) { ev = null; } }
    if (!ev) {
      ev = { type: type, cancelable: false, defaultPrevented: false, bubbles: false, timeStamp: Date.now(),
             preventDefault: function () {}, stopPropagation: function () {} };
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

  var CONNECTING = 0, OPEN = 1, CLOSED = 2;
  var EventSource = function EventSource(url) {
    if (!(this instanceof EventSource)) throw new TypeError("Failed to construct 'EventSource': Please use the 'new' operator, this DOM object constructor cannot be called as a function.");
    if (arguments.length < 1) throw new TypeError("Failed to construct 'EventSource': 1 argument required, but only 0 present.");
    var init = arguments[1];
    if (init !== undefined && init !== null && typeof init !== 'object' && typeof init !== 'function') {
      throw new TypeError("Failed to construct 'EventSource': The provided value is not of type 'EventSourceInit'.");
    }
    var state = { id: 0, url: '', withCredentials: !!(init && init.withCredentials), readyState: CONNECTING,
                  listeners: {}, handlers: {} };
    var address = String(url);
    hidden(this, '__es', state);
    open(this, state, address);
  };
  if (typeof EventTarget === 'function' && EventTarget.prototype) EventSource.prototype = Object.create(EventTarget.prototype);
  hidden(EventSource.prototype, 'constructor', EventSource);
  var constants = { CONNECTING: CONNECTING, OPEN: OPEN, CLOSED: CLOSED };
  for (var name in constants) {
    Object.defineProperty(EventSource, name, { value: constants[name], enumerable: true });
    Object.defineProperty(EventSource.prototype, name, { value: constants[name], enumerable: true });
  }
  var attribute = function (name) {
    Object.defineProperty(EventSource.prototype, name, {
      get: function () { return this.__es[name]; }, enumerable: true, configurable: true });
  };
  attribute('url'); attribute('withCredentials'); attribute('readyState');
  // onopen, onmessage, onerror: a listener of its own, placed where the
  // handler was first set (HTML "event handlers")
  var handlerAttribute = function (type) {
    Object.defineProperty(EventSource.prototype, 'on' + type, {
      get: function () {
        var handlers = this.__es.handlers;
        return Object.prototype.hasOwnProperty.call(handlers, type) ? handlers[type] : null;
      },
      set: function (value) {
        var es = this.__es;
        if (typeof value !== 'function' && (typeof value !== 'object' || value === null)) value = null;
        if (!Object.prototype.hasOwnProperty.call(es.handlers, type)) {
          if (value === null) return;
          var list = Object.prototype.hasOwnProperty.call(es.listeners, type) ? es.listeners[type] : (es.listeners[type] = []);
          list.push({ handler: true, fn: null, once: false, capture: false });
        }
        es.handlers[type] = value;
      }, enumerable: true, configurable: true });
  };
  handlerAttribute('open'); handlerAttribute('message'); handlerAttribute('error');
  var captures = function (options) {
    return options === true || !!(options && typeof options === 'object' && options.capture);
  };
  hidden(EventSource.prototype, 'close', function close() {
    var es = this.__es;
    if (es.readyState === CLOSED) return;
    es.readyState = CLOSED;
    shut(es.id);
  });
  hidden(EventSource.prototype, 'addEventListener', function addEventListener(type, listener, options) {
    if (!listener) return;
    type = String(type);
    var once = !!(options && typeof options === 'object' && options.once), capture = captures(options);
    var all = this.__es.listeners;
    var list = Object.prototype.hasOwnProperty.call(all, type) ? all[type] : (all[type] = []);
    for (var i = 0; i < list.length; i++) if (list[i].fn === listener && list[i].capture === capture) return;
    list.push({ handler: false, fn: listener, once: once, capture: capture });
  });
  hidden(EventSource.prototype, 'removeEventListener', function removeEventListener(type, listener, options) {
    if (!listener) return;
    type = String(type);
    var all = this.__es.listeners, capture = captures(options);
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
  hidden(EventSource.prototype, 'dispatchEvent', function dispatchEvent(ev) {
    var target = this;
    try { Object.defineProperty(ev, 'target', { value: target, configurable: true }); } catch (e) {}
    try { Object.defineProperty(ev, 'currentTarget', { value: target, configurable: true }); } catch (e) {}
    var type = ev.type;
    var es = this.__es, all = es.listeners;
    var list = (Object.prototype.hasOwnProperty.call(all, type) ? all[type] : []).slice();
    for (var i = 0; i < list.length && !ev.__stopped; i++) {
      var entry = list[i];
      if (entry.removed) continue;
      // The handler attribute's current value runs at the place of its listener
      var fn = entry.handler ? es.handlers[type] : entry.fn;
      if (entry.once) this.removeEventListener(type, entry.fn, entry.capture);
      try {
        if (typeof fn === 'function') fn.call(this, ev);
        else if (!entry.handler && fn && typeof fn.handleEvent === 'function') fn.handleEvent(ev);
      } catch (e) { report(e); }
    }
    return !ev.defaultPrevented;
  });
  hidden(EventSource.prototype, '__deliver', function (kind, a, b, c, d) {
    var es = this.__es;
    if (es.readyState === CLOSED) return;
    if (kind === 'open') {
      es.readyState = OPEN;
      this.dispatchEvent(makeEvent('open', 'Event', {}));
    } else if (kind === 'message') {
      this.dispatchEvent(makeEvent(a, 'MessageEvent', { data: b, origin: d, lastEventId: c, source: null, ports: [] }));
    } else if (kind === 'error') {
      es.readyState = a ? CONNECTING : CLOSED;
      this.dispatchEvent(makeEvent('error', 'Event', {}));
    }
  });
  __zepraDefineGlobal('EventSource', EventSource);

  if (typeof navigator === 'object' && navigator) {
    var sendBeacon = function sendBeacon(url) {
      if (arguments.length < 1) throw new TypeError("Failed to execute 'sendBeacon' on 'Navigator': 1 argument required, but only 0 present.");
      return beacon(String(url), arguments.length > 1 ? arguments[1] : undefined);
    };
    Object.defineProperty(navigator, 'sendBeacon', { value: sendBeacon, writable: true, configurable: true, enumerable: true });
  }
})();
)JS";

/// What the network threads left for the page's thread
struct StreamInbox {
    /// News: the stream host has something for the source, which becomes Open,
    /// Data, End and Refused. Head, Data and End are what the fetch handler
    /// answered. Event is one parsed event, waiting for its own task.
    enum class Kind { News, Open, Head, Data, End, Refused, Event };
    struct Item {
        int source = 0;
        int attempt = 0;
        Kind kind = Kind::End;
        FetchResponse head;     // Head
        std::string bytes;      // Data; Open: the origin that answered
        EventStreamParser::Event event;   // Event
    };
    std::mutex mutex;
    std::vector<Item> items;

    void push(Item item) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            items.push_back(std::move(item));
        }
        wakeMainThread();
    }
};

/// A beacon's share of the bytes in flight. It ends when the request is
/// answered, or when the fetch handler drops the request without an answer.
struct BeaconShare {
    std::shared_ptr<std::atomic<size_t>> counter;
    size_t size = 0;
    std::atomic<bool> released{false};

    BeaconShare(std::shared_ptr<std::atomic<size_t>> total, size_t bytes) : counter(std::move(total)), size(bytes) {
        counter->fetch_add(size);
    }
    ~BeaconShare() { release(); }
    void release() {
        if (!released.exchange(true)) counter->fetch_sub(size);
    }
};

} // namespace

class EventSourceHost : public std::enable_shared_from_this<EventSourceHost> {
public:
    EventSourceHost(ScriptContext& page, EventSourceHooks hooks) : page_(page), hooks_(std::move(hooks)) {}
    ~EventSourceHost() {
        // The page is going: no stream is wanted any more
        for (auto& entry : sources_) {
            letGo(entry.second);
        }
    }

    void install();
    void pump();
    void setStreamHost(EventStreamHost host) {
        streamHost_ = host.open ? std::make_shared<EventStreamHost>(std::move(host)) : nullptr;
    }
    size_t openCount() const { return sources_.size(); }

private:
    enum class State { Connecting, Open };
    /// An EventSource that is not closed
    struct Source {
        std::string url;                 // absolute
        bool withCredentials = false;
        State state = State::Connecting;
        int attempt = 0;                 // the request whose results count; 0: none
        std::shared_ptr<EventStreamHost> host;        // where its stream is
        uint64_t stream = 0;             // the host's number for it; 0: none
        std::shared_ptr<std::atomic<bool>> aborted;   // the request's, without a host
        std::unique_ptr<EventStreamParser> parser;    // while open
        std::string origin;              // of the stream's final URL, while open
        std::string lastEventId;         // last event ID string
        uint64_t retryMs = kDefaultRetryMs;           // reconnection time
        uint64_t failures = 0;           // attempts in a row that did not open
        int timer = 0;                   // the wait before the next attempt
    };

    Value open(const std::vector<Value>& args);
    void close(int id);
    Value sendBeacon(const std::vector<Value>& args);

    Source* find(int id) {
        auto it = sources_.find(id);
        return it == sources_.end() ? nullptr : &it->second;
    }
    /// Nobody wants the source's request any more
    static void letGo(Source& s) {
        if (s.stream) s.host->giveUp(s.stream);
        s.stream = 0;
        if (s.aborted) s.aborted->store(true);
    }
    void connect(int id);
    void announce(int id, const std::string& origin);
    void reestablish(int id);
    void fail(int id);
    void remove(int id);
    void deliver(int id, const std::vector<Value>& args);
    void handle(StreamInbox::Item& item, std::deque<StreamInbox::Item>& next);

    ScriptContext& page_;
    EventSourceHooks hooks_;
    std::shared_ptr<EventStreamHost> streamHost_;   // null: the fetch handler answers
    VM* vm_ = nullptr;
    std::shared_ptr<StreamInbox> inbox_ = std::make_shared<StreamInbox>();
    std::map<int, Source> sources_;
    // What arrived while the page's scripts were held (debugger, holdScripts); goes first next time
    std::deque<StreamInbox::Item> backlog_;
    int nextId_ = 1;
    int nextAttempt_ = 1;
    bool pumping_ = false;
    std::shared_ptr<std::atomic<size_t>> beaconBytes_ = std::make_shared<std::atomic<size_t>>(0);
};

void EventSourceHost::install() {
    vm_ = page_.vm();
    if (!vm_) return;
    vm_->setGlobal(kStoreName, Value::object(Zepra::Runtime::collectable(new Object())));

    std::weak_ptr<EventSourceHost> weak = weak_from_this();
    vm_->setGlobal("__zepraEventSourceOpen", Value::object(createNativeFunction("__zepraEventSourceOpen",
        [weak](Context*, const std::vector<Value>& args) -> Value {
            auto host = weak.lock();
            if (!host) throw JSError("Error", "Failed to construct 'EventSource': the page is gone");
            return host->open(args);
        }, 3)));
    vm_->setGlobal("__zepraEventSourceClose", Value::object(createNativeFunction("__zepraEventSourceClose",
        [weak](Context*, const std::vector<Value>& args) -> Value {
            auto host = weak.lock();
            if (host && !args.empty()) host->close(static_cast<int>(args[0].toNumber()));
            return Value::undefined();
        }, 1)));
    vm_->setGlobal("__zepraSendBeacon", Value::object(createNativeFunction("__zepraSendBeacon",
        [weak](Context*, const std::vector<Value>& args) -> Value {
            auto host = weak.lock();
            if (!host) return Value::boolean(false);
            return host->sendBeacon(args);
        }, 2)));
    ScriptResult result = page_.evaluate(kEventSourceScript, "<zepra-eventsource>");
    if (!result.success) std::cerr << "[EventSource] page bindings failed to install: " << result.error << std::endl;
}

// new EventSource(url, init): args are the new object, its state object and the URL
Value EventSourceHost::open(const std::vector<Value>& args) {
    if (args.size() < 3 || !args[0].isObject() || !args[1].isObject()) return Value::undefined();
    const std::string given = args[2].toString();
    PageUrl resolved = PageUrl::resolve(page_.baseUrl(), given);
    if (!resolved.valid) {
        throwDomException(vm_, "SyntaxError", "Failed to construct 'EventSource': Cannot open an EventSource to '" +
                                              given + "'. The URL is invalid.");
    }
    Object* state = args[1].asObject();
    const int id = nextId_++;
    Source source;
    source.url = resolved.href();
    source.withCredentials = state->get("withCredentials").toBoolean();
    state->set("id", Value::number(id));
    state->set("url", str(source.url));
    Value store = vm_->getGlobal(kStoreName);
    if (store.isObject()) store.asObject()->set("s" + std::to_string(id), args[0]);
    sources_[id] = std::move(source);
    connect(id);
    return Value::undefined();
}

void EventSourceHost::close(int id) {
    if (!find(id)) return;
    remove(id);
}

// Forgets the source: its request is given up, its results are ignored and
// the script object may be collected
void EventSourceHost::remove(int id) {
    Source* s = find(id);
    if (!s) return;
    letGo(*s);
    if (s->timer) page_.clearTimeout(s->timer);
    sources_.erase(id);
    Value store = vm_->getGlobal(kStoreName);
    if (store.isObject()) store.asObject()->deleteProperty("s" + std::to_string(id));
}

// Starts the source's request; what comes back reaches handle() through the inbox
void EventSourceHost::connect(int id) {
    Source* s = find(id);
    if (!s) return;
    const int attempt = nextAttempt_++;
    s->attempt = attempt;
    s->state = State::Connecting;
    s->parser.reset();

    const PageUrl target = PageUrl::parse(s->url);
    std::weak_ptr<StreamInbox> inbox = inbox_;
    // Both may answer inside the call; that only fills the inbox
    if (streamHost_) {
        StreamRequest wanted;
        wanted.url = target.withoutFragment();
        wanted.withCredentials = s->withCredentials;
        wanted.lastEventId = s->lastEventId;
        s->host = streamHost_;
        s->stream = streamHost_->open(wanted, [inbox, id, attempt] {
            std::shared_ptr<StreamInbox> box = inbox.lock();
            if (!box) return;   // the page is gone
            StreamInbox::Item item;
            item.source = id;
            item.attempt = attempt;
            item.kind = StreamInbox::Kind::News;
            box->push(std::move(item));
        });
        if (!s->stream) {   // the page has no network any more: no other attempt
            StreamInbox::Item item;
            item.source = id;
            item.attempt = attempt;
            item.kind = StreamInbox::Kind::Refused;
            inbox_->push(std::move(item));
        }
        return;
    }
    s->aborted = std::make_shared<std::atomic<bool>>(false);
    const PageUrl pageUrl = PageUrl::parse(page_.initiatorUrl());
    FetchRequest request;
    request.method = "GET";
    request.url = target.withoutFragment();
    request.headers.emplace_back("Accept", "text/event-stream");
    // The request's cache mode is no-store. Said in a header only within the
    // page's origin: to another origin it would not be a simple CORS request
    // any more and the server would be asked for a preflight.
    if (pageUrl.valid && target.origin() != "null" && target.origin() == pageUrl.origin()) {
        request.headers.emplace_back("Cache-Control", "no-store");
    }
    if (!s->lastEventId.empty()) request.headers.emplace_back("Last-Event-ID", s->lastEventId);
    request.mode = "cors";
    request.credentials = s->withCredentials ? "include" : "same-origin";
    request.initiator = page_.initiatorUrl();
    request.pageUrl = page_.originUrl();
    request.aborted = s->aborted;

    auto push = [inbox, id, attempt](StreamInbox::Kind kind, FetchResponse head, std::string bytes) {
        std::shared_ptr<StreamInbox> box = inbox.lock();
        if (!box) return;   // the page is gone
        StreamInbox::Item item;
        item.source = id;
        item.attempt = attempt;
        item.kind = kind;
        item.head = std::move(head);
        item.bytes = std::move(bytes);
        box->push(std::move(item));
    };
    FetchHandler handler = hooks_.fetchHandler ? hooks_.fetchHandler() : FetchHandler();
    if (!handler) {
        FetchResponse none;
        none.error = "No network available to scripts";
        push(StreamInbox::Kind::Head, std::move(none), std::string());
        return;
    }
    // The whole response at once, when the server has closed it
    handler(request, [push](FetchResponse response) {
        if (!response.error.empty()) {
            push(StreamInbox::Kind::Head, std::move(response), std::string());
            return;
        }
        std::string body = std::move(response.body);
        response.body.clear();
        push(StreamInbox::Kind::Head, std::move(response), std::string());
        push(StreamInbox::Kind::Data, FetchResponse(), std::move(body));
        push(StreamInbox::Kind::End, FetchResponse(), std::string());
    });
}

void EventSourceHost::pump() {
    if (pumping_ || !vm_ || page_.scriptsHeld()) return;
    std::deque<StreamInbox::Item> items;
    items.swap(backlog_);
    {
        std::lock_guard<std::mutex> lock(inbox_->mutex);
        for (StreamInbox::Item& item : inbox_->items) items.push_back(std::move(item));
        inbox_->items.clear();
    }
    if (items.empty()) return;
    pumping_ = true;
    // The host outlives the loop even if a listener ends the page's use of it
    std::shared_ptr<EventSourceHost> self = shared_from_this();
    while (!items.empty()) {
        // A task paused the page's scripts: the rest waits, in order
        if (page_.scriptsHeld()) {
            backlog_.swap(items);
            break;
        }
        StreamInbox::Item item = std::move(items.front());
        items.pop_front();
        handle(item, items);
    }
    pumping_ = false;
}

// `next` is what the pump handles after this item: News and Data items put what they hold at its front
void EventSourceHost::handle(StreamInbox::Item& item, std::deque<StreamInbox::Item>& next) {
    const int id = item.source;
    Source* s = find(id);
    if (!s || s->attempt != item.attempt) return;   // closed, or of an attempt given up
    switch (item.kind) {
        case StreamInbox::Kind::News: {
            if (!s->stream) return;
            std::vector<StreamNews> news = s->host->take(s->stream);
            for (auto it = news.rbegin(); it != news.rend(); ++it) {
                using Kind = StreamInbox::Kind;
                StreamInbox::Item one;
                one.source = id;
                one.attempt = item.attempt;
                switch (it->kind) {
                    case StreamNews::Kind::Open: one.kind = Kind::Open; one.bytes = std::move(it->origin); break;
                    case StreamNews::Kind::Data: one.kind = Kind::Data; one.bytes = std::move(it->bytes); break;
                    case StreamNews::Kind::Ended: one.kind = Kind::End; break;
                    case StreamNews::Kind::Refused: one.kind = Kind::Refused; break;
                }
                next.push_front(std::move(one));
            }
            return;
        }
        case StreamInbox::Kind::Open:
            announce(id, item.bytes);
            return;
        case StreamInbox::Kind::Refused:
            fail(id);
            return;
        case StreamInbox::Kind::Head: {
            if (s->state != State::Connecting) return;
            if (!item.head.error.empty()) {
                // A network error. Without any network another attempt is futile.
                const bool network = hooks_.fetchHandler && hooks_.fetchHandler();
                if (network) reestablish(id);
                else fail(id);
                return;
            }
            if (item.head.status != 200 || !isEventStream(item.head.headers)) {
                fail(id);
                return;
            }
            const PageUrl finalUrl = PageUrl::parse(item.head.url.empty() ? s->url : item.head.url);
            announce(id, finalUrl.valid ? finalUrl.origin() : PageUrl::parse(s->url).origin());
            return;
        }
        case StreamInbox::Kind::Data: {
            if (s->state != State::Open || !s->parser) return;
            std::vector<EventStreamParser::Event> events;
            s->parser->feed(item.bytes, events);
            if (s->parser->retryMs()) s->retryMs = *s->parser->retryMs();
            s->lastEventId = s->parser->lastEventId();
            // Each event is a task of its own
            for (auto it = events.rbegin(); it != events.rend(); ++it) {
                StreamInbox::Item one;
                one.source = id;
                one.attempt = item.attempt;
                one.kind = StreamInbox::Kind::Event;
                one.event = std::move(*it);
                next.push_front(std::move(one));
            }
            return;
        }
        case StreamInbox::Kind::Event: {
            if (s->state != State::Open) return;
            const EventStreamParser::Event& event = item.event;
            deliver(id, {str("message"), str(event.type), str(event.data), str(event.lastEventId), str(s->origin)});
            return;
        }
        case StreamInbox::Kind::End:
            // The body ended or the connection broke. An event the stream
            // did not finish with a blank line is dropped with the parser.
            reestablish(id);
            return;
    }
}

// HTML "announce the connection"
void EventSourceHost::announce(int id, const std::string& origin) {
    Source* s = find(id);
    if (!s || s->state != State::Connecting) return;
    s->state = State::Open;
    s->failures = 0;
    s->parser = std::make_unique<EventStreamParser>(s->lastEventId);
    s->origin = origin;
    deliver(id, {str("open")});
}

// HTML "reestablish the connection": an error event now, the next request
// after the reconnection time
void EventSourceHost::reestablish(int id) {
    Source* s = find(id);
    if (!s) return;
    const bool wasOpen = s->state == State::Open;
    s->state = State::Connecting;
    s->parser.reset();
    s->attempt = 0;
    letGo(*s);
    s->failures = wasOpen ? 0 : s->failures + 1;
    deliver(id, {str("error"), Value::boolean(true)});
    s = find(id);
    if (!s || s->state != State::Connecting || s->attempt != 0 || s->timer) return;
    // Attempts that keep failing wait longer each time (the standard lets a
    // user agent back off)
    uint64_t factor = 1;
    for (uint64_t i = 1; i < s->failures && factor < kMaxBackoff; i++) factor *= 2;
    const uint64_t wait = s->retryMs > static_cast<uint64_t>(INT_MAX) / factor ? static_cast<uint64_t>(INT_MAX)
                                                                              : s->retryMs * factor;
    std::weak_ptr<EventSourceHost> weak = weak_from_this();
    s->timer = page_.setTimeout([weak, id] {
        auto host = weak.lock();
        if (!host) return;
        Source* waiting = host->find(id);
        if (!waiting) return;
        waiting->timer = 0;
        if (waiting->state == State::Connecting && waiting->attempt == 0) host->connect(id);
    }, static_cast<int>(wait));
}

// HTML "fail the connection": closed for good, with an error event
void EventSourceHost::fail(int id) {
    Source* s = find(id);
    if (!s) return;
    s->attempt = 0;
    letGo(*s);
    deliver(id, {str("error"), Value::boolean(false)});
    remove(id);
}

// Calls the script object's __deliver as a task
void EventSourceHost::deliver(int id, const std::vector<Value>& args) {
    Value store = vm_->getGlobal(kStoreName);
    if (!store.isObject()) return;
    Value wrapper = store.asObject()->get("s" + std::to_string(id));
    if (!wrapper.isObject() || !hooks_.runPageTask) return;
    VM* vm = vm_;
    hooks_.runPageTask([&] {
        Value fn = vm->getMember(wrapper, "__deliver");
        if (isFunction(fn)) vm->callTask(static_cast<Function*>(fn.asObject()), wrapper, args);
    }, "EventSource event");
}

// navigator.sendBeacon(url, data) (Beacon, "sendBeacon() method")
Value EventSourceHost::sendBeacon(const std::vector<Value>& args) {
    const std::string given = args.empty() ? std::string("undefined") : args[0].toString();
    PageUrl target = PageUrl::resolve(page_.baseUrl(), given);
    if (!target.valid) {
        throw JSError("TypeError", "Failed to execute 'sendBeacon' on 'Navigator': The URL '" + given + "' is invalid.");
    }
    if (target.protocol != "http:" && target.protocol != "https:") {
        throw JSError("TypeError", "Failed to execute 'sendBeacon' on 'Navigator': Beacons are only supported over HTTP(S).");
    }
    FetchRequest request;
    request.method = "POST";
    request.url = target.withoutFragment();
    request.mode = "no-cors";
    request.credentials = "include";
    request.keepalive = true;
    request.initiator = page_.initiatorUrl();
    request.pageUrl = page_.originUrl();
    if (args.size() > 1 && !args[1].isNullOrUndefined()) {
        std::string contentType;
        extractBody(vm_, args[1], request.body, contentType);
        if (!contentType.empty()) {
            request.headers.emplace_back("Content-Type", contentType);
            // A type a form could not send makes it a CORS request
            if (!isSafelistedContentType(contentType)) request.mode = "cors";
        }
    }
    const size_t size = request.body.size();
    const size_t queued = beaconBytes_->load();
    if (size > kBeaconLimit || queued > kBeaconLimit - size) return Value::boolean(false);
    FetchHandler handler = hooks_.fetchHandler ? hooks_.fetchHandler() : FetchHandler();
    if (!handler) return Value::boolean(false);
    // Nobody reads the response; the bytes stop counting once it is sent
    auto share = std::make_shared<BeaconShare>(beaconBytes_, size);
    handler(request, [share](FetchResponse) { share->release(); });
    return Value::boolean(true);
}

std::shared_ptr<EventSourceHost> installEventSource(ScriptContext& page, EventSourceHooks hooks) {
    auto host = std::make_shared<EventSourceHost>(page, std::move(hooks));
    host->install();
    return host;
}

void setEventStreamHost(ScriptContext& page, EventStreamHost streams) {
    if (EventSourceHost* host = page.eventSourceHost()) host->setStreamHost(std::move(streams));
}

void pumpEventSources(EventSourceHost* host) {
    if (host) host->pump();
}

size_t openEventSourceCount(const ScriptContext& page) {
    const EventSourceHost* host = page.eventSourceHost();
    return host ? host->openCount() : 0;
}

} // namespace Zepra::WebCore
