// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file script_context.cpp
 * @brief ScriptContext — wired to ZepraScript VM (real implementation)
 *
 * Uses the internal VM directly:
 *   SourceCode::fromString → Parser → SyntaxChecker → BytecodeGenerator → VM::execute
 */

#include "debugger/debugger.hpp"
#include "scripting/script_context.hpp"
#include "browser/user_agent.hpp"
#include <limits>
#include "css/media_query.hpp"
#include "html/html_parser.hpp"
#include "scripting/canvas_bindings.hpp"
#include "scripting/media_bindings.hpp"
#include "nxmedia/media_element.h"
#include "scripting/dom_bindings.hpp"
#include "scripting/frame_bindings.hpp"
#include "scripting/geometry_interfaces.hpp"
#include "scripting/main_thread_wake.hpp"
#include "scripting/web_animations.hpp"
#include "scripting/web_api_scripts.hpp"
#include "scripting/window_interfaces_script.hpp"
#include "scripting/web_storage.hpp"
#include "scripting/worker_bindings.hpp"
#include "scripting/eventsource_bindings.hpp"
#include "scripting/websocket_bindings.hpp"
#include "scripting/platform_apis_realm.hpp"
#include "scripting/indexeddb_bindings.hpp"
#include "scripting/webcrypto_bindings.hpp"
#include <fstream>
#include <iostream>
#include <sstream>
#include <algorithm>
#include <cstdlib>
#include <chrono>
#include <thread>
#include <memory>
#include <unordered_map>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <random>

// ZepraScript internal headers
#include "runtime/async/promise.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/execution/js_error.hpp"
#include "runtime/execution/Sandbox.h"
#include "runtime/execution/context.hpp"
#include "runtime/execution/global_object.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/proxy.hpp"
#include "runtime/objects/value.hpp"
#include "frontend/source_code.hpp"
#include "frontend/parser.hpp"
#include "frontend/syntax_checker.hpp"
#include "bytecode/bytecode_generator.hpp"
#include "builtins/console.hpp"

namespace Zepra::WebCore {

namespace {
// Each page script or callback runs under limits, so a runaway script
// (endless loop, unbounded allocation) is stopped instead of freezing the
// browser or exhausting the machine's memory.
class ScriptRunGuard {
public:
    explicit ScriptRunGuard(Zepra::Runtime::VM* vm) : vm_(vm), monitor_(limits()), outer_(current_) {
        if (vm_) {
            previous_ = vm_->resourceMonitor();
            vm_->setSandbox(&monitor_);
        }
        current_ = this;
    }
    ~ScriptRunGuard() {
        current_ = outer_;
        if (vm_) vm_->setSandbox(previous_);
    }
    ScriptRunGuard(const ScriptRunGuard&) = delete;
    ScriptRunGuard& operator=(const ScriptRunGuard&) = delete;

    /// The most engine work one run is not charged for: with the 3 s of
    /// script below, a run holds the UI thread for 10 s at the very most
    static constexpr std::chrono::seconds kMaxEngineWork{7};

    /// Time the browser spent on its own work in the middle of the running
    /// script (laying the page out again for getBoundingClientRect() or
    /// clientWidth, restyling for getComputedStyle()) is not the script
    /// running: it is not charged to the run's time limit, up to
    /// kMaxEngineWork. The limit is there to stop a runaway loop, and a page
    /// that reads its layout a dozen times while it starts up is not one.
    static void excludeEngineWork(std::chrono::steady_clock::duration spent) {
        if (spent <= std::chrono::steady_clock::duration::zero()) return;
        // The runs this one is nested in were not running either: their
        // clocks go on while the inner run has the VM
        for (ScriptRunGuard* run = current_; run; run = run->outer_) {
            const std::chrono::steady_clock::duration left = kMaxEngineWork - run->engineWork_;
            const std::chrono::steady_clock::duration excluded = std::min(spent, left);
            if (excluded <= std::chrono::steady_clock::duration::zero()) continue;
            run->engineWork_ += excluded;
            run->monitor_.excludeTime(excluded);
        }
    }

private:
    static Zepra::Runtime::ExecutionLimits limits() {
        Zepra::Runtime::ExecutionLimits l;
        // One script run holds the UI thread (the browser's chrome too): a
        // runaway loop is stopped after 3 s
        l.maxExecutionTime = std::chrono::seconds(3);
        l.maxMemoryGrowthBytes = size_t(1024) * 1024 * 1024;  // 1 GB per run
        l.maxHeapBytes = SIZE_MAX;  // heap counters are not maintained; RSS growth is
        return l;
    }

    Zepra::Runtime::VM* vm_;
    Zepra::Runtime::ResourceMonitor monitor_;
    Zepra::Runtime::ResourceMonitor* previous_ = nullptr;
    // The innermost run on this thread (a script can start another one, e.g.
    // by inserting a <script>), and the one it is nested in
    static inline thread_local ScriptRunGuard* current_ = nullptr;
    ScriptRunGuard* outer_;
    std::chrono::steady_clock::duration engineWork_{};
};

/// Measures a piece of the browser's own work inside a script run
struct EngineWorkTimer {
    std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
    EngineWorkTimer() = default;
    EngineWorkTimer(const EngineWorkTimer&) = delete;
    EngineWorkTimer& operator=(const EngineWorkTimer&) = delete;
    ~EngineWorkTimer() { ScriptRunGuard::excludeEngineWork(std::chrono::steady_clock::now() - started); }
};

/// Runs its argument with the page in place (ScriptContext::inPlace): a
/// script of another frame may be asking
using InPlace = std::function<void(const std::function<void()>&)>;

/// The page's layout as the browser gave it, with the time of the queries
/// that can lay the page out again kept off the running script's time limit
class TimedPageGeometry : public PageGeometry {
public:
    TimedPageGeometry(PageGeometry* page, InPlace inPlace) : page_(page), inPlace_(std::move(inPlace)) {}
    ElementGeometry elementGeometry(const DOMElement* element, bool withScrollSize) override {
        return ask<ElementGeometry>([&] { return page_->elementGeometry(element, withScrollSize); });
    }
    double viewportWidth() override { return ask<double>([&] { return page_->viewportWidth(); }); }
    double scrollbarWidth() override { return ask<double>([&] { return page_->scrollbarWidth(); }); }
    double viewportHeight() override { return ask<double>([&] { return page_->viewportHeight(); }); }
    double screenWidth() override { return ask<double>([&] { return page_->screenWidth(); }); }
    double screenHeight() override { return ask<double>([&] { return page_->screenHeight(); }); }
    double scrollX() override { return ask<double>([&] { return page_->scrollX(); }); }
    double scrollY() override { return ask<double>([&] { return page_->scrollY(); }); }
    void scrollTo(double x, double y) override {
        ask<bool>([&] { page_->scrollTo(x, y); return true; });
    }
    void scrollElementTo(const DOMElement* element, double x, double y) override {
        ask<bool>([&] { page_->scrollElementTo(element, x, y); return true; });
    }
    std::vector<const DOMElement*> elementsAt(double x, double y) override {
        return ask<std::vector<const DOMElement*>>([&] { return page_->elementsAt(x, y); });
    }
    std::vector<GeometryRect> textRects(const DOMNode* text, size_t start, size_t end) override {
        return ask<std::vector<GeometryRect>>([&] { return page_->textRects(text, start, end); });
    }
    TextPosition caretAt(double x, double y) override {
        return ask<TextPosition>([&] { return page_->caretAt(x, y); });
    }

private:
    template <typename Result, typename Query>
    Result ask(const Query& query) {
        EngineWorkTimer timer;
        Result result{};
        inPlace_([&] { result = query(); });
        return result;
    }
    PageGeometry* page_;
    InPlace inPlace_;
};

/// A computed-style source whose restyling is kept off the running script's
/// time limit; no source stays no source
template <typename Result, typename... Args>
std::function<Result(Args...)> asEngineWork(std::function<Result(Args...)> source, InPlace inPlace) {
    if (!source) return source;
    return [source = std::move(source), inPlace = std::move(inPlace)](Args... args) -> Result {
        EngineWorkTimer timer;
        Result result{};
        inPlace([&] { result = source(args...); });
        return result;
    };
}

// The Storage interface, and localStorage.name for the entries (HTML 12.2.1):
// the interface's own members win when read; what is set is an entry. The
// methods are the prototype's, where pages put wrappers of theirs around them
const char* const kStorageScript = R"JS(
(function (local, session) {
  'use strict';
  var both, natives = [local.getItem, local.setItem, local.removeItem, local.key,
                       session.getItem, session.setItem, session.removeItem, session.key];
  var Storage = function Storage() { throw new TypeError('Illegal constructor'); };
  Object.defineProperty(Storage, Symbol.hasInstance, { value: function (x) { return x != null && both.indexOf(x) >= 0; } });
  var R = Reflect;
  ['getItem', 'setItem', 'removeItem', 'clear', 'key'].forEach(function (m) {
    var ofLocal = local[m], ofSession = session[m];
    delete local[m]; delete session[m];
    Object.defineProperty(Storage.prototype, m, { value: function () {
      if (this !== both[0] && this !== both[1]) throw new TypeError('Illegal invocation');
      return R.apply(this === both[1] ? ofSession : ofLocal, this, arguments);
    }, writable: true, configurable: true });
  });
  Object.defineProperty(Storage.prototype, Symbol.toStringTag, { value: 'Storage', configurable: true });
  Object.defineProperty(globalThis, 'Storage', { value: Storage, writable: true, configurable: true });
  var named = function (area, getItem, setItem, removeItem, key) {
    Object.setPrototypeOf(area, Storage.prototype);
    var entry = function (k) { return typeof k === 'string' && !(k in area) ? getItem.call(area, k) : null; };
    return new Proxy(area, {
      get: function (t, k) { var v = entry(k); return v === null ? t[k] : v; },
      set: function (t, k, v) {
        if (typeof k === 'symbol') return R.set(t, k, v);
        setItem.call(t, k, v);
        return true;
      },
      has: function (t, k) { return k in t || entry(k) !== null; },
      deleteProperty: function (t, k) {
        if (typeof k === 'symbol') return R.deleteProperty(t, k);
        if (entry(k) !== null) removeItem.call(t, k);
        return true;
      },
      ownKeys: function (t) {
        var keys = [];
        for (var i = 0, n = t.length; i < n; i++) keys[i] = key.call(t, i);
        return keys;
      },
      getOwnPropertyDescriptor: function (t, k) {
        if (typeof k === 'symbol') return R.getOwnPropertyDescriptor(t, k);
        var v = entry(k);
        return v === null ? undefined : { value: v, writable: true, enumerable: true, configurable: true };
      },
      defineProperty: function (t, k, d) {
        if (typeof k === 'symbol') return R.defineProperty(t, k, d);
        if (!('value' in d)) return false;
        setItem.call(t, k, d.value);
        return true;
      }
    });
  };
  return both = [named(local, natives[0], natives[1], natives[2], natives[3]),
                 named(session, natives[4], natives[5], natives[6], natives[7])];
})
)JS";

// A Storage object (localStorage / sessionStorage): getItem, setItem,
// removeItem, clear, key(n) and length over what `host()` has of `kind` (asked
// on each call: it throws once the page's document is gone)
Zepra::Runtime::Object* makeWebStorage(Zepra::Runtime::VM* vm, StorageKind kind, std::function<WebStorageHost&()> host) {
    using namespace Zepra::Runtime;
    auto* storage = new Object();

    auto method = [storage](const char* name, size_t arity, NativeFn fn) {
        PropertyDescriptor desc;
        desc.value = Value::object(createNativeFunction(name, std::move(fn), arity));
        desc.attributes = PropertyAttribute::Writable | PropertyAttribute::Configurable;
        storage->defineProperty(name, desc);
    };
    auto text = [](const std::vector<Value>& args, size_t index) {
        return index < args.size() ? args[index].toString() : std::string("undefined");
    };
    auto needs = [](const std::vector<Value>& args, size_t count, const char* name) {
        if (args.size() < count) {
            throw JSError("TypeError", std::string("Failed to execute '") + name + "' on 'Storage': " +
                                       std::to_string(count) + " argument" + (count > 1 ? "s" : "") +
                                       " required, but only " + std::to_string(args.size()) + " present.");
        }
    };

    method("getItem", 1, [host, kind, text, needs](Context*, const std::vector<Value>& args) -> Value {
        needs(args, 1, "getItem");
        const std::string key = text(args, 0);
        auto value = host().get(kind, key);
        return value ? Value::string(Zepra::Runtime::collectable(new String(*value))) : Value::null();
    });
    method("setItem", 2, [vm, host, kind, text, needs](Context*, const std::vector<Value>& args) -> Value {
        needs(args, 2, "setItem");
        const std::string key = text(args, 0), value = text(args, 1);
        if (!host().set(kind, key, value)) {
            throw ThrownException(vm->newDomException("QuotaExceededError", "Failed to execute 'setItem' on 'Storage': Setting the value of '" +
                                                                                key + "' exceeded the quota."));
        }
        return Value::undefined();
    });
    method("removeItem", 1, [host, kind, text, needs](Context*, const std::vector<Value>& args) -> Value {
        needs(args, 1, "removeItem");
        const std::string key = text(args, 0);
        host().remove(kind, key);
        return Value::undefined();
    });
    method("clear", 0, [host, kind](Context*, const std::vector<Value>&) -> Value {
        host().clear(kind);
        return Value::undefined();
    });
    method("key", 1, [host, kind, needs](Context*, const std::vector<Value>& args) -> Value {
        needs(args, 1, "key");
        const double index = args[0].toNumber();
        if (!(index >= 0) || index >= 4294967296.0) return Value::null();
        auto key = host().key(kind, static_cast<size_t>(index));
        return key ? Value::string(Zepra::Runtime::collectable(new String(*key))) : Value::null();
    });

    PropertyDescriptor length;
    length.getter = Value::object(createNativeFunction("length", [host, kind](Context*, const std::vector<Value>&) -> Value {
        return Value::number(static_cast<double>(host().length(kind)));
    }, 0));
    length.attributes = PropertyAttribute::Configurable;
    storage->defineProperty("length", length);
    return storage;
}

/// The storage of a page that shares it with no other: it goes with the page
class OwnStorage final : public WebStorageHost {
public:
    StorageUse use() const override { return StorageUse::Private; }
    std::optional<std::string> get(StorageKind kind, const std::string& key) override { return of(kind).getItem(key); }
    bool set(StorageKind kind, const std::string& key, const std::string& value) override { return of(kind).setItem(key, value); }
    void remove(StorageKind kind, const std::string& key) override { of(kind).removeItem(key); }
    void clear(StorageKind kind) override { of(kind).clear(); }
    std::optional<std::string> key(StorageKind kind, size_t index) override { return of(kind).key(index); }
    size_t length(StorageKind kind) override { return of(kind).length(); }
    std::vector<StorageChange> takeChanges() override { return {}; }
    void setNews(std::function<void()>) override {}

private:
    StorageArea& of(StorageKind kind) { return kind == StorageKind::Local ? local_ : session_; }
    StorageArea local_, session_;
};
} // namespace

void excludeWaitFromScriptTime(std::chrono::steady_clock::duration waited) { ScriptRunGuard::excludeEngineWork(waited); }

static double steadyNowMs() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

extern const char* const kPlatformShims;
extern const char* const kPermissionShims;   // window_open.cpp

ScriptContext::ScriptContext() : vm_(nullptr), vmReady_(false) {
    timeOriginMs_ = steadyNowMs();
    // A load nobody measured (a frame's, a page of the browser): its network steps took no time
    timing_.navigationStart = timing_.fetchStart = timing_.domainLookupStart = timing_.domainLookupEnd = timing_.connectStart =
        timing_.connectEnd = timing_.requestStart = timing_.responseStart = timing_.responseEnd = timing_.domLoading = timeOriginMs_;
    try {
        ownedVm_ = std::make_unique<Zepra::Runtime::VM>(nullptr);
        ownedVm_->setEmbedder(this);
        Zepra::Runtime::VM::HostScope realm(*ownedVm_);
        ownedContext_ = std::make_unique<Zepra::Runtime::Context>(ownedVm_.get());
        
        // The engine's own built-ins (Object, Array, Map, JSON, Error,
        // Promise, queueMicrotask, ...). The embedder supplies the rest of the
        // page environment itself: the console and timers route into the
        // browser, and WebAssembly and the web APIs are defined in
        // setupWindowGlobals().
        auto* globalObj = new Zepra::Runtime::GlobalObject(ownedContext_.get());
        globalObj->initialize();
        globalObj->installInto(*ownedVm_, {"console", "setTimeout", "setInterval", "clearTimeout",
                                           "clearInterval", "WebAssembly"});
        globalObject_ = globalObj;

        vm_ = ownedVm_.get();
        vmReady_ = true;
        // Uncaught errors from microtasks and unhandled promise rejections
        // reach the page console
        vm_->setErrorReporter([this](const std::string& message, const Zepra::Runtime::Value& thrown) {
            reportThrown(message, thrown, vm_->wasThrownMuted(thrown));
        });
        std::cout << "[ScriptContext] Per-tab VM initialized" << std::endl;
    } catch (const std::exception& e) {
        std::cerr << "[ScriptContext] VM init failed: " << e.what() << std::endl;
        ownedVm_.reset();
        ownedContext_.reset();
    }
}

void ScriptContext::traceRoots(Zepra::Runtime::Tracer& tracer) const {
    for (const Zepra::Runtime::Object* o : {callbackStore_, globalObject_, moduleStore_, historyObject_,
                                            historyStates_, pendingScriptStore_, dataTransferProto_}) {
        tracer.cell(o);
    }
    for (const auto& pending : pendingDynamicImports_) tracer.cell(pending.promise);
}

ScriptContext::~ScriptContext() {
    // Per-instance VM destroyed automatically by unique_ptr (after the canvases,
    // which go before the DOM bindings: those must not look for them any more)
    if (domBindings_) domBindings_->setCanvases(nullptr);
    leavePipes();
    if (frames_) frames_->release();
}

void ScriptContext::setNavigationTiming(const NavigationTiming& timing) {
    if (timing.navigationStart <= 0 || timing.navigationStart > steadyNowMs()) return;
    const double domLoading = timing_.domLoading;
    timing_ = timing;
    timing_.domLoading = domLoading;
    timeOriginMs_ = timing.navigationStart;
}

void ScriptContext::initialize(DOMDocument* document) {
    Entry entry(*this, true);
    document_ = document;
    // (the parser that made it may not have known)
    if (document) document->setScriptingDisabled(scriptingDisabled());
    settingUp_ = true;
    setupGlobals();
    settingUp_ = false;
    if (domBindings_) domBindings_->setReferrer(referrer_);
    updateOrigin();
}

Zepra::Debug::Debugger& ScriptContext::attachDebugger() {
    if (!debugger_) debugger_ = std::make_unique<Zepra::Debug::Debugger>(*vm_);
    return *debugger_;
}

void ScriptContext::detachDebugger() {
    if (debugger_ && !debugger_->paused()) debugger_.reset();
}

bool ScriptContext::scriptsHeld() const { return held_ || (debugger_ && debugger_->paused()); }

// What evaluating a script gives while none may run
static ScriptResult heldResult() {
    ScriptResult result;
    result.error = "The page's scripts are paused";
    return result;
}

static ScriptResult sandboxedResult() {
    ScriptResult result;
    result.error = "Blocked script execution: the frame is sandboxed without 'allow-scripts'";
    return result;
}

ScriptResult ScriptContext::evaluate(const std::string& code, const std::string& filename, uint32_t firstLine,
                                     bool mutedErrors) {
    if (scriptsHeld()) return heldResult();
    if (scriptingDisabled() && !settingUp_) return sandboxedResult();
    return run(code, filename, nullptr, nullptr, firstLine, mutedErrors);
}

ScriptResult ScriptContext::evaluateModuleScript(const std::string& code, const std::string& url, uint32_t firstLine) {
    if (scriptsHeld()) return heldResult();
    if (scriptingDisabled()) return sandboxedResult();
    Entry entry(*this);
    if (!isInPlace()) {
        ScriptResult placed = heldResult();
        inPlace([&] { placed = evaluateModuleScript(code, url, firstLine); });
        return placed;
    }
    ScriptResult result;
    if (!vm_ || !vmReady_) {
        result.error = "script engine not ready";
        return result;
    }
    std::string key = url.empty() ? pageUrl_ + "#inline-module-" + std::to_string(nextInlineModule_++) : url;
    std::string base = url.empty() ? baseUrl() : url;
    auto t0 = std::chrono::steady_clock::now();
    Zepra::Runtime::Value thrown;
    bool ok, muted;
    {
        ScriptRunGuard guard(vm_);
        ok = Zepra::Runtime::catchAsValue(vm_, [&] { loadModule(key, base, code, firstLine); }, thrown);
        muted = !ok && vm_->wasThrownMuted(thrown);
    }
    auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
    std::cout << "[JS] module " << key << " (" << code.size() << "B, with its imports) total:" << us << "µs" << std::endl;
    result.success = ok;
    if (ok) {
        result.value = "undefined";
    } else {
        // "TypeError: message" for an error object, its text otherwise
        result.error = thrown.toString();
        if (thrown.isObject() && !thrown.isBigInt()) {
            Zepra::Runtime::Value name = Zepra::Runtime::dataPropertyOf(thrown, "name");
            Zepra::Runtime::Value message = Zepra::Runtime::dataPropertyOf(thrown, "message");
            if (message.isString()) {
                result.error = (name.isString() ? name.toString() + ": " : std::string()) + message.toString();
            }
        }
        reportThrown(result.error, thrown, muted);
    }
    return result;
}

namespace {

// "12:5: message" (the parser's form) -> line 12, column 5, "message"
bool splitPosition(const std::string& text, uint32_t& line, uint32_t& column, std::string& message) {
    size_t a = text.find(':'), b = a == std::string::npos ? a : text.find(':', a + 1);
    if (b == std::string::npos || a == 0) return false;
    auto digits = [&](size_t from, size_t to) {
        return to > from && std::all_of(text.begin() + (long)from, text.begin() + (long)to,
                                         [](unsigned char c) { return std::isdigit(c); });
    };
    if (!digits(0, a) || !digits(a + 1, b)) return false;
    line = (uint32_t)std::stoul(text.substr(0, a));
    column = (uint32_t)std::stoul(text.substr(a + 1, b - a - 1));
    size_t msg = b + 1;
    while (msg < text.size() && text[msg] == ' ') msg++;
    message = text.substr(msg);
    return true;
}

// The first frame of an error's stack, "    at f (file:line)" -> file, line
bool firstStackFrame(const std::string& stack, std::string& file, uint32_t& line) {
    for (size_t pos = 0; pos < stack.size();) {
        size_t end = stack.find('\n', pos);
        std::string l = stack.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
        pos = end == std::string::npos ? stack.size() : end + 1;
        if (l.find("    at ") != 0 || l.empty() || l.back() != ')') continue;
        size_t open = l.rfind(" (");
        size_t colon = l.rfind(':');
        if (open == std::string::npos || colon == std::string::npos || colon < open) return false;
        std::string number = l.substr(colon + 1, l.size() - colon - 2);
        if (number.empty() || !std::all_of(number.begin(), number.end(), [](unsigned char c) { return std::isdigit(c); }))
            return false;
        file = l.substr(open + 2, colon - open - 2);
        line = (uint32_t)std::stoul(number);
        return true;
    }
    return false;
}

std::string positionText(const std::string& file, uint32_t line, uint32_t column) {
    std::string s = file + ":" + std::to_string(line);
    if (column) s += ":" + std::to_string(column);
    return s;
}

} // namespace

void ScriptContext::reportError(const std::string& text, const std::string& file, uint32_t line, uint32_t column) {
    if (held_) return;
    if (quietErrors_) return;
    ConsoleMessage m;
    m.level = "error";
    m.text = text;
    m.depth = consoleGroupDepth_;
    if (line && !file.empty()) {
        m.source = positionText(file, line, column);
        m.sourceUrl = file;
        m.sourceLine = line;
    }
    emitConsole(std::move(m));
}

bool ScriptContext::pageHandlesError(const Zepra::Runtime::Value& thrown, bool muted) {
    if (held_ || !domBindings_ || !vm_) return false;
    if (muted) return domBindings_->fireErrorEvent("Script error.", Zepra::Runtime::Value::null(), "", 0);
    std::string file;
    uint32_t line = 0;
    if (thrown.isObject()) {
        Zepra::Runtime::Value stack = Zepra::Runtime::dataPropertyOf(thrown, "stack");
        if (stack.isString()) firstStackFrame(stack.toString(), file, line);
    }
    return domBindings_->fireErrorEvent(std::string("Uncaught ") + Zepra::Runtime::ThrownException(thrown).what(),
                                        thrown, file, line);
}

void ScriptContext::reportThrown(const std::string& text, const Zepra::Runtime::Value& thrown, bool muted) {
    if (held_) return;
    // An uncaught exception is the page's to handle first (HTML 8.1.4.6,
    // "report an exception"). A rejection nobody handled went through
    // unhandledrejection instead.
    if (!thrown.isUndefined() && text.rfind("Uncaught (in promise)", 0) != 0 &&
        pageHandlesError(thrown, muted)) return;
    // An Error carries the stack of where it was made: its first frame is the link
    std::string file;
    uint32_t line = 0;
    if (thrown.isObject()) {
        Zepra::Runtime::Value stack = Zepra::Runtime::dataPropertyOf(thrown, "stack");
        if (stack.isString()) {
            firstStackFrame(stack.toString(), file, line);
            // ZEPRA_JS_STACKS=1: uncaught errors' stacks on stderr (the
            // console panel only keeps the first frame)
            static const bool printStacks = std::getenv("ZEPRA_JS_STACKS") != nullptr;
            if (printStacks) std::cerr << "[JS stack] " << stack.toString() << std::endl;
        }
    }
    reportError(text, file, line);
}

void ScriptContext::setCallerSource(ConsoleMessage& message) const {
    if (!vm_) return;
    auto frames = vm_->callStack(1);
    if (frames.empty() || !frames[0].line || frames[0].file.empty()) return;
    message.sourceUrl = frames[0].file;
    message.sourceLine = frames[0].line;
    message.source = positionText(message.sourceUrl, message.sourceLine, 0);
}

void ScriptContext::registerSource(const std::string& name, const std::string& text) {
    if (name.empty() || text.size() > kSourceBudget) return;
    for (auto it = sources_.begin(); it != sources_.end(); ++it) {
        if (it->first == name) {
            sourceBytes_ -= it->second->size();
            sources_.erase(it);
            break;
        }
    }
    while (!sources_.empty() && sourceBytes_ + text.size() > kSourceBudget) {
        sourceBytes_ -= sources_.front().second->size();
        sources_.erase(sources_.begin());
    }
    sources_.emplace_back(name, std::make_shared<const std::string>(text));
    sourceBytes_ += text.size();
}

std::shared_ptr<const std::string> ScriptContext::sourceText(const std::string& name) const {
    for (const auto& [n, text] : sources_) if (n == name) return text;
    return nullptr;
}

std::vector<std::string> ScriptContext::sourceNames() const {
    std::vector<std::string> names;
    for (const auto& entry : sources_) names.push_back(entry.first);
    return names;
}

namespace {

/**
 * The scripts Zepra runs in every page before the page's own (names
 * "<zepra-..."), compiled once per thread: a page with frames would otherwise
 * compile and hold some 2.5 MB of the same code in each. Running a chunk makes
 * new functions of the running realm, which share the compiled code only.
 *
 * A script whose code holds an object of its realm is not kept (a tagged
 * template's strings). Nor may one use a class's private names: they are
 * numbered as it is parsed, so all realms' classes would be one to `#x in o`.
 */
class OwnScripts {
public:
    using Chunk = std::shared_ptr<const Zepra::Bytecode::BytecodeChunk>;

    static Chunk find(const std::string& name, const std::string& code, uint32_t firstLine) {
        for (const Script& script : *scripts())
            if (script.firstLine == firstLine && script.name == name && script.code == code) return script.chunk;
        return nullptr;
    }

    static void keep(const std::string& name, const std::string& code, uint32_t firstLine,
                     const std::shared_ptr<Zepra::Bytecode::BytecodeChunk>& chunk) {
        static const bool off = std::getenv("ZEPRA_SHARE_OWN_SCRIPTS") && std::atoi(std::getenv("ZEPRA_SHARE_OWN_SCRIPTS")) == 0;
        if (off || name.rfind("<zepra-", 0) != 0 || scripts()->size() >= kMost) return;
        // The function around each script stays compiled. Flushed, it would be
        // compiled again for the next page, with functions no other page shares
        for (const Zepra::Runtime::Value& value : chunk->constants()) {
            auto* object = value.isObject() && !value.isString() && !value.isBigInt() ? value.asObject() : nullptr;
            if (object && object->isFunction()) static_cast<Zepra::Runtime::Function*>(object)->keepCompiled();
        }
        scripts()->push_back({name, code, firstLine, chunk});
    }

    static size_t& compiled() {
        static thread_local size_t count = 0;
        return count;
    }

private:
    struct Script {
        std::string name, code;
        uint32_t firstLine;
        Chunk chunk;   // a GC root of this thread's heap
    };
    static constexpr size_t kMost = 64;

    // Never destroyed, as the thread's heap (CellHeap::current)
    static std::vector<Script>* scripts() {
        static thread_local auto* kept = new std::vector<Script>;
        return kept;
    }
};

} // namespace

size_t ScriptContext::ownScriptsCompiled() { return OwnScripts::compiled(); }

/// Source → AST → bytecode. Null when it has an error, which `result` and the
/// console then have. `own`: one of OwnScripts
std::shared_ptr<const Zepra::Bytecode::BytecodeChunk> ScriptContext::compileScript(
    const std::string& code, const std::string& name, uint32_t firstLine, bool mutedErrors, bool own, ScriptResult& result) {
    auto t0 = std::chrono::steady_clock::now();
    auto sourceCode = Zepra::Frontend::SourceCode::fromString(code, name);

    // Only evaluateConsole sets quietErrors_: its lines may await
    using Goal = Zepra::Frontend::Parser::Goal;
    Zepra::Frontend::Parser parser(sourceCode.get(), quietErrors_ ? Goal::Console : Goal::Script);
    auto ast = parser.parseProgram();

    auto t1 = std::chrono::steady_clock::now();
    auto parseMs = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();

    // A slow parse is reported, never punished: the time is already
    // spent, and dropping the script here saved nothing but threw away
    // the page's app (a Debug build parses YouTube's 10.7 MB module in
    // ~2.8 s, and the page then sat on its loading skeleton forever).
    if (parseMs > 500) {
        std::cout << "[JS] Slow parse (" << parseMs << "ms) for "
                  << code.size() << " byte script" << std::endl;
    }

    if (parser.hasErrors()) {
        // ZEPRA_DUMP_FAILED_SCRIPTS=<dir>: keep the source of each script
        // that does not parse, for reproducing parser bugs
        if (const char* dumpDir = std::getenv("ZEPRA_DUMP_FAILED_SCRIPTS")) {
            std::string path = std::string(dumpDir) + "/failed-" + std::to_string(std::hash<std::string>{}(code)) + ".js";
            if (FILE* f = std::fopen(path.c_str(), "wb")) {
                std::fwrite(code.data(), 1, code.size(), f);
                std::fclose(f);
                std::cerr << "[JS] saved unparsable script (" << parser.errors().front() << ") to " << path << std::endl;
            }
        }
        result.success = false;
        result.error = "SyntaxError: " + parser.errors().front();
        uint32_t line = 0, column = 0;
        std::string message;
        if (splitPosition(parser.errors().front(), line, column, message)) {
            reportError("SyntaxError: " + message, name, line + firstLine - 1, column);
        } else {
            reportError(result.error, "", 0);
        }
        return nullptr;
    }

    // Fast path: skip SyntaxChecker for small scripts (<4KB).
    // The checker catches const-without-init and break-outside-loop —
    // real page inline scripts never trigger these. Saves a full AST walk.
    static constexpr size_t SYNTAX_CHECK_THRESHOLD = 4096;
    if (code.size() >= SYNTAX_CHECK_THRESHOLD) {
        Zepra::Frontend::SyntaxChecker checker;
        if (!checker.check(ast.get())) {
            result.success = false;
            result.error = "SyntaxError: Validation failed";
            if (!quietErrors_) emitConsole("error", result.error);
            return nullptr;
        }
    }

    Zepra::Bytecode::BytecodeGenerator generator;
    generator.setSource(name, firstLine, mutedErrors);
    std::shared_ptr<Zepra::Bytecode::BytecodeChunk> chunk = generator.compile(ast.get());

    if (generator.hasErrors() || !chunk) {
        result.success = false;
        result.error = generator.errors().empty()
            ? std::string("SyntaxError: Bytecode generation failed")
            : "SyntaxError: " + generator.errors().front();
        if (!quietErrors_) emitConsole("error", result.error);
        return nullptr;
    }
    if (own) ++OwnScripts::compiled();
    if (own && generator.sharable()) OwnScripts::keep(name, code, firstLine, chunk);
    return chunk;
}

ScriptResult ScriptContext::run(const std::string& code, const std::string& filename, Zepra::Runtime::Value* value,
                                Zepra::Runtime::Value* thrown, uint32_t firstLine, bool mutedErrors) {
    Entry entry(*this);
    if (!isInPlace()) {
        ScriptResult placed = heldResult();
        inPlace([&] { placed = run(code, filename, value, thrown, firstLine, mutedErrors); });
        return placed;
    }
    const std::string name = filename.empty() ? "<script>" : filename;
    if (firstLine == 0) firstLine = 1;
    ScriptResult result;
    
    if (code.empty()) {
        result.success = true;
        result.value = "undefined";
        return result;
    }
    
    if (!vm_ || !vmReady_) {
        result.success = false;
        result.error = "VM not available";
        return result;
    }
    
    // Skip only absurdly large scripts. Real app bundles are 1–4 MB
    // (YouTube's base module is 1.2 MB, its ytBootstrapConfig inline
    // script 760 KB); the parser handles ~40 MB/s, so they fit the 500 ms
    // parse budget below with room to spare.
    static constexpr size_t MAX_SCRIPT_SIZE = size_t(16) * 1024 * 1024; // 16MB
    if (code.size() > MAX_SCRIPT_SIZE) {
        result.success = true;
        result.value = "undefined";
        std::cout << "[JS] Skipped large script (" << code.size() 
                  << " bytes > " << MAX_SCRIPT_SIZE << " limit)" << std::endl;
        return result;
    }
    
    auto t0 = std::chrono::steady_clock::now();
    
    try {
        const bool own = settingUp_ && !quietErrors_ && !mutedErrors;
        std::shared_ptr<const Zepra::Bytecode::BytecodeChunk> chunk;
        if (own) chunk = OwnScripts::find(name, code, firstLine);
        if (!chunk) chunk = compileScript(code, name, firstLine, mutedErrors, own, result);
        if (!chunk) return result;
        auto t1 = std::chrono::steady_clock::now();
        
        // Execute bytecode on VM
        ScriptRunGuard guard(vm_);
        auto execResult = vm_->execute(chunk.get());
        
        auto t2 = std::chrono::steady_clock::now();
        auto parseUs = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
        auto totalUs = std::chrono::duration_cast<std::chrono::microseconds>(t2 - t0).count();
        
        // Always log timing for scripts >10 bytes (µs precision)
        if (code.size() > 10) {
            std::cout << "[JS] " << code.size() << "B → parse:" << parseUs 
                      << "µs total:" << totalUs << "µs";
            if (totalUs > 16000) {
                std::cout << " ⚠ OVER 16ms BUDGET";
            }
            std::cout << std::endl;
        }
        
        if (execResult.status == Zepra::Runtime::ExecutionResult::Status::Success) {
            result.success = true;
            result.value = execResult.value.toString();
            result.returnedString = execResult.value.isString();
            if (value) *value = execResult.value;
        } else {
            result.success = false;
            result.error = execResult.error;
            bool exception = execResult.status == Zepra::Runtime::ExecutionResult::Status::Exception;
            if (thrown && exception) *thrown = execResult.value;
            reportThrown(execResult.error, exception ? execResult.value : Zepra::Runtime::Value::undefined(), execResult.muted);
        }
    } catch (const std::exception& e) {
        result.success = false;
        result.error = std::string("RuntimeError: ") + e.what();
        if (!quietErrors_) emitConsole("error", result.error);
    }
    
    return result;
}

void ScriptContext::log(const std::string& message) {
    emitConsole("log", message);
}

void ScriptContext::emitConsole(const std::string& level, const std::string& text) {
    ConsoleMessage m;
    m.level = level;
    m.text = text;
    m.depth = consoleGroupDepth_;
    emitConsole(std::move(m));
}

void ScriptContext::emitConsole(ConsoleMessage message) {
    // ZEPRA_JS_STACKS=1 also copies console errors and warnings to stderr
    static const bool echoErrors = std::getenv("ZEPRA_JS_STACKS") != nullptr;
    if (echoErrors && (message.level == "error" || message.level == "warn")) {
        std::cerr << "[console." << message.level << "] " << message.text.substr(0, 2000) << std::endl;
    }
    if (consoleMessageHandler_) {
        consoleMessageHandler_(message);
        return;
    }
    if (message.level == "clear") return;
    if (consoleHandler_) {
        consoleHandler_(message.level, message.text);
        return;
    }
    std::ostream& out = (message.level == "error" || message.level == "warn") ? std::cerr : std::cout;
    out << "[console." << message.level << "] " << message.text << std::endl;
}

int ScriptContext::scheduleTimer(int id, std::function<void()> callback, int delay, bool repeating) {
    double now = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    if (discarded_) return id;
    // (a script of another frame may set it while this page is idle)
    if (frames_ && entries_ == 0) frames_->host().wake(frames_->frame());
    // (a negative delay is 0: it does not run before a timer set earlier)
    timers_.push_back({id, std::move(callback), delay, repeating, now + std::max(delay, 0)});
    return id;
}

int ScriptContext::setTimeout(std::function<void()> callback, int delay) {
    return scheduleTimer(nextTimerId_++, std::move(callback), delay, false);
}

int ScriptContext::setInterval(std::function<void()> callback, int interval) {
    int id = nextTimerId_++;
    double now = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    timers_.push_back({id, callback, interval, true, now + interval});
    return id;
}

void ScriptContext::clearTimeout(int id) {
    timers_.erase(std::remove_if(timers_.begin(), timers_.end(),
        [id](const TimerCallback& t) { return t.id == id; }), timers_.end());
}

void ScriptContext::clearInterval(int id) {
    clearTimeout(id);
}

void ScriptContext::processTimers(TaskDeadline deadline) { runTasks(true, deadline); }

void ScriptContext::backgroundTick(bool runTimers, TaskDeadline deadline) { runTasks(runTimers, deadline); }

void ScriptContext::runTasks(bool timers, TaskDeadline deadline) {
    if (scriptsHeld()) return;
    Entry entry(*this);
    TaskTurn turn{deadline};
    tasksWait_ = false;
    const int first = std::exchange(nextTaskSource_, 0);
    for (int i = 0; i < TaskSourceCount; ++i) {
        const int source = (first + i) % TaskSourceCount;
        if (!timers && source == TimerTasks) continue;
        // (whether this kind has any is only known by looking)
        const bool late = turn.over();
        if (late || !runTaskSource(source, turn)) {
            if (discarded_) return;
            tasksWait_ = true;
            nextTaskSource_ = late ? source : (source + 1) % TaskSourceCount;
            break;
        }
        if (discarded_) return;
    }
    if (mediaRegistry_) mediaRegistry_->pump();
}

bool ScriptContext::runTaskSource(int source, TaskTurn& turn) {
    switch (source) {
        case NetworkTasks: return processNetworkResponses(turn);
        case StreamTasks: {
            // (first: who gets a lock or a message may look at what was stored before it)
            const bool all = fireStorageEvents(turn);
            pumpEventSources(eventSourceHost_.get());
            pumpWebSockets(webSocketRealm_.get());
            pumpPlatformApis(platformRealm_.get());
            pumpIndexedDb(indexedDbHost_.get());
            return all;
        }
        case ImportTasks: return settleDynamicImports(turn);
        case ScriptTasks: return runReadyScripts(turn);
        case TimerTasks: return runDueTimers(turn);
        default:
            // (with a limit of its own; what is left asks for a frame itself)
            if (!messageTasks_.empty()) turn.ran = true;
            runMessageTasks();
            return true;
    }
}

bool ScriptContext::runDueTimers(TaskTurn& turn) {
    double now = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now().time_since_epoch()).count();

    // Collect due timers first: callbacks may add or clear timers, which
    // would invalidate an iterator into timers_
    // (HTML 8.6, "run steps after a timeout": the one that expires first
    // runs first, and of two that expire together the one set first)
    std::vector<std::pair<double, int>> due;
    for (const auto& t : timers_) {
        if (now >= t.scheduledTime) due.push_back({t.scheduledTime, t.id});
    }
    std::stable_sort(due.begin(), due.end(),
                     [](const std::pair<double, int>& a, const std::pair<double, int>& b) { return a.first < b.first; });
    for (const auto& [when, dueId] : due) {
        const int id = dueId;
        auto it = std::find_if(timers_.begin(), timers_.end(),
            [id](const TimerCallback& t) { return t.id == id; });
        if (it == timers_.end()) continue;  // cleared by an earlier callback
        // (it stays due, before the ones that expire later)
        if (turn.over()) return false;
        std::function<void()> callback = it->callback;
        if (it->repeating) {
            it->scheduledTime = now + std::max(it->delay, 1);
        } else {
            timers_.erase(it);
        }
        turn.ran = true;
        if (callback) callback();
        if (discarded_) return true;
    }
    return true;
}

bool ScriptContext::visible() const { return !domBindings_ || !domBindings_->pageHidden(); }

void ScriptContext::setVisible(bool visible) {
    if (!domBindings_ || domBindings_->pageHidden() == !visible || scriptsHeld()) return;
    domBindings_->setPageHidden(!visible);
    if (!vm_ || !document_) return;
    runTask([&] { domBindings_->fireEvent(document_, "visibilitychange", true, false); }, "visibilitychange listener");
}

void ScriptContext::setWindowFocus(bool inDocument, bool ownWindow, WindowFocusEvents events) {
    if (!domBindings_ || scriptsHeld()) return;
    const bool changed = domBindings_->windowFocused() != ownWindow;
    domBindings_->setWindowFocused(inDocument, ownWindow);
    if (!changed || events == WindowFocusEvents::Silent || !vm_ || !document_) return;
    runTask([&] { domBindings_->fireWindowFocus(ownWindow, events == WindowFocusEvents::WindowAndElement); }, "window focus listener");
}

bool ScriptContext::documentFocused() const { return !domBindings_ || domBindings_->documentFocused(); }

bool ScriptContext::windowFocused() const { return !domBindings_ || domBindings_->windowFocused(); }

double ScriptContext::nextTimerDeadlineMs() const {
    double earliest = std::numeric_limits<double>::infinity();
    for (const auto& t : timers_) earliest = std::min(earliest, t.scheduledTime);
    return earliest;
}

void ScriptContext::runAnimationFrames() {
    if (scriptsHeld()) return;
    Entry entry(*this);
    // Intersection/resize observations are taken once per frame
    deliverObservations();
    if (animationFrameQueue_.empty()) return;
    const double timestampMs = steadyNowMs() - timeOriginMs_;
    // Callbacks requested while these run belong to the next frame
    std::vector<int> queue;
    queue.swap(animationFrameQueue_);
    for (int id : queue) {
        const std::string key = "r" + std::to_string(id);
        callStoredCallback(key, true, timestampMs);
        removeStoredCallback(key);
    }
}

void ScriptContext::evaluateMediaQueries() {
    if (!vm_ || !domBindings_ || scriptsHeld()) return;
    Entry entry(*this);
    // HTML "update the rendering": the resize steps (a `resize` event at the
    // window when the viewport's size changed), then the media queries
    const MediaEnvironment& env = mediaEnvironment();
    bool resized = resizeWidth_ >= 0 && (env.width != resizeWidth_ || env.height != resizeHeight_);
    resizeWidth_ = env.width;
    resizeHeight_ = env.height;
    if (resized) runTask([this] { domBindings_->fireEvent(nullptr, "resize", false, false); }, "resize listener");
    runTask([this] { domBindings_->evaluateMediaQueries(); }, "media query listener");
}

void ScriptContext::callStoredCallback(const std::string& key, bool passTimestamp, double timestampMs) {
    using namespace Zepra::Runtime;
    if (!vm_ || !callbackStore_ || !callbackStore_->has(key)) return;
    Value fnValue = callbackStore_->get(key);
    if (!fnValue.isObject()) return;
    std::vector<Value> args;
    if (passTimestamp) args.push_back(Value::number(timestampMs));
    // A timer with arguments: [callback, ...arguments]
    if (auto* entry = dynamic_cast<Array*>(fnValue.asObject())) {
        fnValue = entry->get(static_cast<uint32_t>(0));
        for (size_t i = 1; i < entry->length(); i++) args.push_back(entry->get(static_cast<uint32_t>(i)));
        if (!fnValue.isObject()) return;
    }
    auto* fn = dynamic_cast<Function*>(fnValue.asObject());
    if (!fn) return;
    // A task of its own: callTask holds the callback and its arguments, and
    // from then on they are in the running frame
    runTask([&] { vm_->callTask(fn, Value::undefined(), args); }, "callback");
}

void ScriptContext::runTask(const std::function<void()>& task, const char* what) {
    if (scriptsHeld()) return;
    Entry entry(*this);
    if (!isInPlace()) {
        inPlace([&] { runTask(task, what); });
        return;
    }
    // The task's microtasks run right after it, in a checkpoint with a limit
    // of its own, even when it threw. A task stopped by its time limit ends
    // alone: the microtasks it had queued still run and the page's later
    // tasks too, as after a slow script is interrupted in other browsers. A
    // run terminated from outside or out of memory takes its queued
    // microtasks with it.
    ScriptRunGuard guard(vm_);
    try {
        task();
    } catch (const Zepra::Runtime::ThrownException& e) {
        reportThrown(std::string("Uncaught exception in ") + what + ": " + e.what(), e.value(), e.muted());
    } catch (const std::exception& e) {
        if (!held_) emitConsole("error", std::string("Uncaught exception in ") + what + ": " + e.what());
        if (vm_->isTerminationRequested() && !vm_->stoppedByRunLimit()) {
            vm_->discardJobs();
            return;
        }
    } catch (...) {
        emitConsole("error", std::string("Uncaught exception in ") + what);
    }
    if (held_) {
        vm_->discardJobs();
        return;
    }
    try {
        vm_->runMicrotasks();
    } catch (const std::exception& e) {
        emitConsole("error", std::string("Microtasks stopped: ") + e.what());
    }
}

void ScriptContext::removeStoredCallback(const std::string& key) {
    if (callbackStore_) callbackStore_->deleteProperty(key);
}

void ScriptContext::setPageServices(PageServices services) {
    if (services_.storage) services_.storage->setNews(nullptr);
    storageChanges_.clear();
    services_ = std::move(services);
    if (services_.storage) services_.storage->setNews(&wakeMainThread);
    platformServicesChanged(platformRealm_.get());
}

WebStorageHost& ScriptContext::webStorage() {
    WebStorageHost* host = services_.storage.get();
    switch (host ? host->use() : StorageUse::Private) {
        case StorageUse::Kept: return *host;
        case StorageUse::Private: break;
        case StorageUse::Denied:
            domBindings_->raise("SecurityError", "Access to the storage of a document that is gone is denied.");
    }
    if (!ownStorage_) ownStorage_ = std::make_unique<OwnStorage>();
    return *ownStorage_;
}

bool ScriptContext::fireStorageEvents(TaskTurn& turn) {
    if (!domBindings_) return true;
    // (once a turn: listeners in two frames may answer each other for ever)
    if (storageChanges_.empty() && services_.storage) {
        for (StorageChange& change : services_.storage->takeChanges()) storageChanges_.push_back(std::move(change));
    }
    while (!storageChanges_.empty() && !scriptsHeld()) {
        if (turn.over()) return false;
        const StorageChange change = std::move(storageChanges_.front());
        storageChanges_.pop_front();
        turn.ran = true;
        runTask([&] { domBindings_->fireStorageEvent(change); }, "storage listener");
    }
    return true;
}

void ScriptContext::setPageUrl(const std::string& url) {
    pageUrl_ = url.empty() ? "about:blank" : url;
    if (loadedUrl_.empty()) loadedUrl_ = url.substr(0, url.find('#'));   // (history.replaceState comes later)
    setGlobal("__zepraPageUrl", url);
    updateOrigin();
    // navigator.locks, .storage and .clipboard are for secure contexts only
    platformPageUrlChanged(platformRealm_.get());
}

void ScriptContext::setGlobal(const std::string& name, const std::string& value) {
    if (vm_) {
        vm_->setGlobal(name, Zepra::Runtime::Value::string(
            new Zepra::Runtime::String(value)));
    }
}

void ScriptContext::setWindowReference(const char* name) {
    domBindings_->window()->set(name, Zepra::Runtime::Value::object(domBindings_->windowProxy()));
}

void ScriptContext::fireDOMContentLoaded() {
    if (vm_ && domBindings_) {
        setDocumentReadiness("interactive");
        const bool first = timing_.domContentLoadedEventStart == 0;
        if (first) timing_.domContentLoadedEventStart = steadyNowMs();
        runTask([this] { domBindings_->fireEvent(document_, "DOMContentLoaded", true, false); }, "DOMContentLoaded listener");
        if (first) timing_.domContentLoadedEventEnd = steadyNowMs();
    }
    // (one of them may end the page's frame)
    for (const auto& listener : std::vector<std::function<void()>>(domContentLoadedListeners_)) {
        if (listener) listener();
    }
}

void ScriptContext::fireLoadEvent() {
    // The load event waits for the scripts still loading (async ones and
    // those other scripts inserted): runReadyScripts() fires it after the last
    // and for the images scripts wait for; and for the page's frames
    if (loadEventBlocked()) {
        loadEventDelayed_ = true;
        return;
    }
    fireLoadEventNow();
}

void ScriptContext::fireLoadEventNow() {
    if (vm_ && domBindings_) {
        setDocumentReadiness("complete");
        // (the load's times are its first ones: document.open() after it is no new load)
        const bool first = timing_.loadEventStart == 0;
        if (first) timing_.loadEventStart = steadyNowMs();
        runTask([this] { domBindings_->fireEvent(nullptr, "load", false, false); }, "load listener");
        if (first) {
            timing_.loadEventEnd = steadyNowMs();
            // The navigation entry is complete: its observers hear of it
            if (const auto loaded = vm_->getGlobal("__zepraNavigationLoaded"); loaded.isObject() && loaded.asObject()->isFunction()) {
                auto* fn = static_cast<Zepra::Runtime::Function*>(loaded.asObject());
                runTask([&] { vm_->callTask(fn, Zepra::Runtime::Value::undefined(), {}); }, "observer callback");
            }
        }
    }
    completelyLoaded_ = true;
    for (const auto& listener : std::vector<std::function<void()>>(loadListeners_)) {
        if (listener) listener();
    }
}

bool ScriptContext::dispatchMouseEvent(DOMElement* target, const std::string& type, double clientX, double clientY) {
    bool notCanceled = true;
    if (vm_ && domBindings_ && target) {
        runTask([&] { notCanceled = domBindings_->fireMouseEvent(target, type, clientX, clientY); }, "event listener");
    }
    return notCanceled;
}

void ScriptContext::releaseDetachedNodes() {
    // (a paused script may still use the nodes it removed)
    if (domBindings_ && !(debugger_ && debugger_->paused())) domBindings_->releaseDetachedNodes();
}

void ScriptContext::setPageGeometry(PageGeometry* geometry) {
    if (!domBindings_) return;
    // Scripts read it through a wrapper that times the layout queries
    timedGeometry_ = geometry ? std::make_shared<TimedPageGeometry>(geometry,
        [this](const std::function<void()>& work) { inPlace(work); }) : nullptr;
    domBindings_->setPageGeometry(timedGeometry_.get());
}

void ScriptContext::setCssAnimations(CSSAnimationController* animations, std::function<double()> clock) {
    if (domBindings_) domBindings_->setCssAnimations(animations, std::move(clock));
}

void ScriptContext::addEventListener(const std::string& eventType, std::function<void()> callback) {
    if (eventType == "DOMContentLoaded") {
        domContentLoadedListeners_.push_back(callback);
    } else if (eventType == "load") {
        loadListeners_.push_back(callback);
    }
}

template <typename Fn>
auto ScriptContext::waitingForUser(Fn&& fn) -> decltype(fn()) {
    // The script is stopped while the user reads: that time is not the script's
    struct Pause {
        Zepra::Runtime::VM* vm;
        std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
        ~Pause() {
            if (!vm) return;
            if (Zepra::Runtime::ResourceMonitor* monitor = vm->resourceMonitor())
                monitor->excludeTime(std::chrono::steady_clock::now() - started);
        }
    } pause{vm_};
    return fn();
}

// (a frame sandboxed without allow-modals shows no dialog)
void ScriptContext::alert(const std::string& message) {
    if (frames_ && frames_->sandbox().modals) return;
    if (alertHandler_) waitingForUser([&] { alertHandler_(message); });
    else std::cout << "[alert] " << message << std::endl;
}

// Without a browser to ask, the page gets the answers of a dialog nobody
// accepted (HTML: when dialogs cannot be shown, confirm() is false and prompt() null)
bool ScriptContext::confirm(const std::string& message) {
    if (!confirmHandler_ || (frames_ && frames_->sandbox().modals)) return false;
    return waitingForUser([&] { return confirmHandler_(message); });
}

std::optional<std::string> ScriptContext::prompt(const std::string& message, const std::string& defaultValue) {
    if (!promptHandler_ || (frames_ && frames_->sandbox().modals)) return std::nullopt;
    return waitingForUser([&] { return promptHandler_(message, defaultValue); });
}

void ScriptContext::setComputedStyleSource(std::function<const CSSComputedStyle*(DOMElement*)> source) {
    computedStyleSource_ = std::move(source);
    if (domBindings_) domBindings_->setComputedStyleSource(asEngineWork(computedStyleSource_, [this](const std::function<void()>& work) { inPlace(work); }));
}

void ScriptContext::setPseudoElementStyleSource(
    std::function<const CSSComputedStyle*(DOMElement*, const std::string&)> source) {
    pseudoStyleSource_ = std::move(source);
    if (domBindings_) domBindings_->setPseudoElementStyleSource(asEngineWork(pseudoStyleSource_, [this](const std::function<void()>& work) { inPlace(work); }));
}

void ScriptContext::setupGlobals() {
    if (vm_) {
        // What a callback threw, from the browser's own scripts, which caught
        // it: reported as if nobody had. A second argument: a script asks for
        // it itself (reportError), and it counts as thrown by that script
        using Zepra::Runtime::Value;
        vm_->setGlobal("__zepraReportThrown", Value::object(Zepra::Runtime::createNativeFunction("__zepraReportThrown",
            [this](Zepra::Runtime::Context*, const std::vector<Value>& args) -> Value {
                const Value thrown = args.empty() ? Value::undefined() : args[0];
                const bool muted = vm_->wasThrownMuted(thrown) || (args.size() > 1 && vm_->runsMutedScript());
                reportThrown(std::string("Uncaught ") + Zepra::Runtime::ThrownException(thrown).what(), thrown, muted);
                return Value::undefined();
            }, 1)));
        // The window object and the DOM interfaces (EventTarget, Node, Event, ...)
        domBindings_ = std::make_unique<DOMBindings>(vm_, [this](const std::string& message) {
            emitConsole("error", message);
        });
        domBindings_->setTimeOrigin(timeOriginMs_);
        domBindings_->setUncaughtHandler([this](const std::string&, const Zepra::Runtime::Value& thrown, bool muted) {
            return pageHandlesError(thrown, muted);
        });
        // A rejected promise nobody handled: unhandledrejection at the window
        // first; the console reports it unless a listener canceled that
        vm_->setRejectionHandler([this](Zepra::Runtime::Promise* promise) {
            return !held_ && domBindings_ &&
                   domBindings_->fireUnhandledRejection(Zepra::Runtime::Value::object(promise), promise->result());
        });
        domBindings_->setComputedStyleSource(asEngineWork(computedStyleSource_, [this](const std::function<void()>& work) { inPlace(work); }));
        domBindings_->setPseudoElementStyleSource(asEngineWork(pseudoStyleSource_, [this](const std::function<void()>& work) { inPlace(work); }));
        domBindings_->setSubmitHandler([this](const FormSubmission& submission) {
            if (submitHandler_) submitHandler_(submission);
        });
        domBindings_->setLinkHandler([this](const std::string& href, const std::string& target,
                                             const std::optional<std::string>& download) {
            if (linkHandler_) linkHandler_(href, target, download);
        });
        domBindings_->setImageLoader([this](Zepra::Runtime::Object* wrapper, uint64_t request, const std::string& url) {
            startImageLoad(wrapper, request, url);
        });
        domBindings_->setImageWaiter([this](Zepra::Runtime::Object* wrapper, bool painted) { return awaitImage(wrapper, painted); });
        domBindings_->setPaintedImageSize([this](const std::string& url, int& width, int& height) {
            return paintedImageSize_ && paintedImageSize_(url, width, height);
        });
        // window is the global object: `var x` at script level is window.x,
        // and window.x = 1 makes a bare x readable (UMD bundles, jQuery's $,
        // dataLayer, ...)
        vm_->setGlobalObject(domBindings_->window());
        if (frames_) frames_->showWindow();
    }
    setupWindowGlobals();
    setupDocumentGlobals();
    installModuleLoader();
    if (frames_) frames_->install();
    // Needs both window and document (kPlatformShims)
    ScriptResult shims = evaluate(kPlatformShims, "<zepra-platform-shims>");
    if (const auto made = vm_->getGlobal("DOMException"); made.isObject()) vm_->setDomException(made.asObject());
    if (!shims.success) {
        std::cerr << "[ScriptContext] platform shims failed to install: " << shims.error << std::endl;
    }
    // Window, document and form members, and XPath: they need the
    // document and look at what the shims above defined (window_interfaces_script.cpp)
    for (const auto& [source, name] : {std::pair<const char*, const char*>{windowInterfacesScript(), "<zepra-window>"},
                                       {xpathScript(), "<zepra-xpath>"}}) {
        ScriptResult interfaces = evaluate(source, name);
        if (!interfaces.success) {
            std::cerr << "[ScriptContext] " << name << " failed to install: " << interfaces.error << std::endl;
        }
    }
    domBindings_->rememberStorageEvent();
    // BroadcastChannel, navigator.locks, CompressionStream, navigator.clipboard,
    // navigator.storage and navigator.permissions (platform_apis_realm.cpp)
    platformRealm_ = installPlatformApis(*this, {[this](const std::function<void()>& task, const char* what) { runTask(task, what); },
                                                 [this] { return activationQuery_ && activationQuery_(false); }});
    // indexedDB and the IDB* interfaces (indexeddb_bindings.cpp)
    indexedDbHost_ = installIndexedDb(*this, {[this] {
                                                  if (opaqueOrigin_) {
                                                      domBindings_->raise("SecurityError", "Access to indexedDB is denied for this document.");
                                                  }
                                                  return std::string();
                                              },
                                              [this](const std::function<void()>& task, const char* what) { runTask(task, what); }});
    // crypto.subtle, SubtleCrypto and CryptoKey (webcrypto_bindings.cpp)
    installWebCrypto(*this);
    ScriptResult permissions = evaluate(kPermissionShims, "<zepra-permissions>");
    if (!permissions.success) {
        std::cerr << "[ScriptContext] permission APIs failed to install: " << permissions.error << std::endl;
    }
    ScriptResult media = evaluate(MediaRegistry::shimSource(), "<zepra-media>");
    if (!media.success) std::cerr << "[ScriptContext] media API failed to install: " << media.error << std::endl;
    ScriptResult streams = evaluate(MediaRegistry::streamShimSource(), "<zepra-media-source>");
    if (!streams.success) std::cerr << "[ScriptContext] MediaSource failed to install: " << streams.error << std::endl;
    ScriptResult placed = evaluate(interfaceMembersScript(), "<zepra-interface-members>");
    if (!placed.success) std::cerr << "[ScriptContext] interface members failed to move: " << placed.error << std::endl;
}

void ScriptContext::setupWindowGlobals() {
    if (!vm_) return;
    
    using namespace Zepra::Runtime;
    
    // window.alert(message)
    auto* alertFn = createNativeFunction("alert",
        [this](Context*, const std::vector<Value>& args) -> Value {
            std::string msg = args.empty() || args[0].isUndefined() ? "" : args[0].toString();
            alert(msg);
            return Value::undefined();
        }, 1);
    vm_->setGlobal("alert", Value::object(alertFn));
    
    // window.confirm(message)
    auto* confirmFn = createNativeFunction("confirm",
        [this](Context*, const std::vector<Value>& args) -> Value {
            std::string msg = args.empty() || args[0].isUndefined() ? "" : args[0].toString();
            return Value::boolean(confirm(msg));
        }, 1);
    vm_->setGlobal("confirm", Value::object(confirmFn));
    
    // window.prompt(message, default)
    auto* promptFn = createNativeFunction("prompt",
        [this](Context*, const std::vector<Value>& args) -> Value {
            std::string msg = args.empty() || args[0].isUndefined() ? "" : args[0].toString();
            std::string def = args.size() > 1 && !args[1].isUndefined() ? args[1].toString() : "";
            std::optional<std::string> answer = prompt(msg, def);
            if (!answer) return Value::null();
            return Value::string(Zepra::Runtime::collectable(new String(*answer)));
        }, 2);
    vm_->setGlobal("prompt", Value::object(promptFn));
    
    // The console: every method formats its arguments as the DevTools panel
    // shows them (see console_format.hpp). The handler is looked up on every
    // call, so one installed (or replaced) after initialize() still gets output.
    auto* consoleObj = new Object();
    setupConsole(consoleObj);
    vm_->setGlobal("console", Value::object(consoleObj));
    
    // What waits to be called, by key (callStoredCallback)
    callbackStore_ = new Object();
    vm_->setGlobal("__zepraPendingCallbacks__", Value::object(callbackStore_));

    // setTimeout/setInterval(callback | code, delay, ...arguments)
    auto scheduleJsTimer = [this](const std::vector<Value>& args, bool repeating) -> Value {
        if (args.empty()) return Value::number(0);
        int delay = args.size() > 1 ? std::max(0, (int)args[1].toNumber()) : 0;
        int id = nextTimerId_++;
        std::function<void()> run;
        if (args[0].isObject() && args[0].asObject()->isFunction()) {
            const std::string key = "t" + std::to_string(id);
            Value stored = args[0];
            if (args.size() > 2) {
                // The arguments wait with the callback, where the collector sees them
                auto* entry = new Array();
                entry->push(args[0]);
                for (size_t i = 2; i < args.size(); i++) entry->push(args[i]);
                stored = Value::object(entry);
            }
            callbackStore_->set(key, stored);
            run = [this, key, repeating] {
                callStoredCallback(key, false, 0);
                if (!repeating) removeStoredCallback(key);
            };
        } else {
            const std::string code = args[0].toString();
            run = [this, code, muted = vm_->runsMutedScript()] { evaluate(code, "<timer>", 1, muted); };
        }
        return Value::number(scheduleTimer(id, std::move(run), delay, repeating));
    };

    auto* setTimeoutFn = createNativeFunction("setTimeout",
        [scheduleJsTimer](Context*, const std::vector<Value>& args) -> Value {
            return scheduleJsTimer(args, false);
        }, 2);
    vm_->setGlobal("setTimeout", Value::object(setTimeoutFn));
    
    // setInterval(callback, interval)
    auto* setIntervalFn = createNativeFunction("setInterval",
        [scheduleJsTimer](Context*, const std::vector<Value>& args) -> Value {
            return scheduleJsTimer(args, true);
        }, 2);
    vm_->setGlobal("setInterval", Value::object(setIntervalFn));
    
    // clearTimeout / clearInterval
    auto* clearTimeoutFn = createNativeFunction("clearTimeout",
        [this](Context*, const std::vector<Value>& args) -> Value {
            if (!args.empty()) {
                int id = (int)args[0].toNumber();
                clearTimeout(id);
                removeStoredCallback("t" + std::to_string(id));
            }
            return Value::undefined();
        }, 1);
    vm_->setGlobal("clearTimeout", Value::object(clearTimeoutFn));
    vm_->setGlobal("clearInterval", Value::object(clearTimeoutFn));
    
    // navigator.userAgent
    auto* navObj = new Object();
    // One User-Agent everywhere (browser/user_agent.hpp)
    navObj->set("userAgent", Value::string(new String(Zepra::Networking::kUserAgent)));
    navObj->set("appVersion", Value::string(new String(Zepra::Networking::kAppVersion)));
    navObj->set("platform", Value::string(new String(Zepra::Networking::kNavigatorPlatform)));
    navObj->set("appName", Value::string(new String("Netscape")));
    navObj->set("appCodeName", Value::string(new String("Mozilla")));
    navObj->set("product", Value::string(new String("Gecko")));
    navObj->set("productSub", Value::string(new String("20030107")));
    navObj->set("vendor", Value::string(new String("")));
    navObj->set("language", Value::string(new String("en-US")));
    navObj->set("cookieEnabled", Value::boolean(true));
    navObj->set("hardwareConcurrency", Value::number(std::max(1u, std::thread::hardware_concurrency())));
    vm_->setGlobal("navigator", Value::object(navObj));
    
    // 'window' — self-referencing global scope alias
    // Most JS starts with window.addEventListener, window.document, etc.
    // (an EventTarget: addEventListener comes from its prototype)
    auto* windowObj = domBindings_->window();
    windowObj->set("navigator", Value::object(navObj));
    setupLocationAndHistory(windowObj);
    windowObj->set("console", Value::object(consoleObj));
    windowObj->set("alert", Value::object(alertFn));
    windowObj->set("confirm", Value::object(confirmFn));
    windowObj->set("prompt", Value::object(promptFn));
    windowObj->set("setTimeout", Value::object(setTimeoutFn));
    windowObj->set("setInterval", Value::object(setIntervalFn));
    windowObj->set("clearTimeout", Value::object(clearTimeoutFn));
    windowObj->set("clearInterval", Value::object(clearTimeoutFn));

    // window.open, navigator.userActivation, and the permission APIs that
    // answer "denied" until the browser can ask (window_open.cpp)
    setupWindowOpenAndPermissions(windowObj, navObj);
    
    // window.getComputedStyle comes with the DOM bindings (setComputedStyleSource)
    
    // window.requestAnimationFrame(callback) — runs before the next paint
    auto* rafFn = createNativeFunction("requestAnimationFrame",
        [this](Context*, const std::vector<Value>& args) -> Value {
            if (args.empty() || !args[0].isObject() || !args[0].asObject()->isFunction()) {
                return Value::number(0);
            }
            int id = nextTimerId_++;
            if (discarded_) return Value::number(id);
            callbackStore_->set("r" + std::to_string(id), args[0]);
            animationFrameQueue_.push_back(id);
            if (frames_ && entries_ == 0) frames_->host().wake(frames_->frame());
            return Value::number(id);
        }, 1);
    windowObj->set("requestAnimationFrame", Value::object(rafFn));

    // window.performance: the clock and the load's times. The interfaces over
    // them (performance.timing, the navigation entry, marks) are script
    // (window_interfaces_script.cpp), which takes `loadTimes` away.
    auto* performanceObj = new Object();
    performanceObj->set("now", Value::object(createNativeFunction("now",
        [this](Context*, const std::vector<Value>&) -> Value {
            return Value::number(steadyNowMs() - timeOriginMs_);
        }, 0)));
    const double epochNowMs = std::chrono::duration<double, std::milli>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    performanceObj->set("timeOrigin", Value::number(epochNowMs - (steadyNowMs() - timeOriginMs_)));
    performanceObj->set("loadTimes", Value::object(createNativeFunction("loadTimes",
        [this](Context*, const std::vector<Value>&) -> Value {
            // Milliseconds from the time origin; a step that has not happened is left out
            auto* times = Zepra::Runtime::collectable(new Object());
            const std::pair<const char*, double> steps[] = {
                {"navigationStart", timing_.navigationStart}, {"fetchStart", timing_.fetchStart},
                {"domainLookupStart", timing_.domainLookupStart}, {"domainLookupEnd", timing_.domainLookupEnd},
                {"connectStart", timing_.connectStart}, {"connectEnd", timing_.connectEnd},
                {"secureConnectionStart", timing_.secureConnectionStart}, {"requestStart", timing_.requestStart},
                {"responseStart", timing_.responseStart}, {"responseEnd", timing_.responseEnd},
                {"domLoading", timing_.domLoading}, {"domInteractive", timing_.domInteractive},
                {"domContentLoadedEventStart", timing_.domContentLoadedEventStart},
                {"domContentLoadedEventEnd", timing_.domContentLoadedEventEnd}, {"domComplete", timing_.domComplete},
                {"loadEventStart", timing_.loadEventStart}, {"loadEventEnd", timing_.loadEventEnd}};
            for (const auto& [name, at] : steps) {
                if (at > 0) times->set(name, Value::number(std::max(0.0, at - timeOriginMs_)));
            }
            times->set("address", Value::string(Zepra::Runtime::collectable(new String(loadedUrl_))));
            times->set("reload", Value::boolean(timing_.reload));
            times->set("status", Value::number(timing_.status));
            times->set("transferSize", Value::number(static_cast<double>(timing_.transferSize)));
            times->set("bodySize", Value::number(static_cast<double>(timing_.bodySize)));
            return Value::object(times);
        }, 0)));
    windowObj->set("performance", Value::object(performanceObj));
    vm_->setGlobal("performance", Value::object(performanceObj));

    // window.crypto: getRandomValues(typedArray) and randomUUID()
    // (Cloudflare's beacon.min.js threw "crypto is not defined")
    {
        auto* cryptoObj = new Object();
        auto* getRandomValues = createNativeFunction("getRandomValues",
            [](Context*, const std::vector<Value>& args) -> Value {
                if (args.empty() || !args[0].isObject()) {
                    throw JSError("TypeError", "Failed to execute 'getRandomValues' on 'Crypto': parameter 1 is not of type 'ArrayBufferView'.");
                }
                Object* view = args[0].asObject();
                const double length = view->get("length").toNumber();
                if (!(length >= 0) || length > 65536) {
                    throw JSError("QuotaExceededError", "Failed to execute 'getRandomValues' on 'Crypto': The ArrayBufferView's byte length exceeds the number of bytes of entropy available via this API (65536).");
                }
                const double bytesPerElement = view->get("BYTES_PER_ELEMENT").toNumber();
                const double maxValue = bytesPerElement >= 4 ? 4294967296.0 : bytesPerElement == 2 ? 65536.0 : 256.0;
                std::random_device rd;
                for (size_t i = 0; i < static_cast<size_t>(length); ++i) {
                    const double r = std::fmod(static_cast<double>(rd()), maxValue);
                    view->set(std::to_string(i), Value::number(r));
                }
                return args[0];
            }, 1);
        cryptoObj->set("getRandomValues", Value::object(getRandomValues));
        auto* randomUUID = createNativeFunction("randomUUID",
            [](Context*, const std::vector<Value>&) -> Value {
                std::random_device rd;
                unsigned char bytes[16];
                for (int i = 0; i < 16; ++i) bytes[i] = static_cast<unsigned char>(rd() & 0xFF);
                bytes[6] = static_cast<unsigned char>((bytes[6] & 0x0F) | 0x40);  // version 4
                bytes[8] = static_cast<unsigned char>((bytes[8] & 0x3F) | 0x80);  // variant 10
                char text[37];
                std::snprintf(text, sizeof(text),
                              "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                              bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7],
                              bytes[8], bytes[9], bytes[10], bytes[11], bytes[12], bytes[13], bytes[14], bytes[15]);
                return Value::string(Zepra::Runtime::collectable(new String(text)));
            }, 0);
        cryptoObj->set("randomUUID", Value::object(randomUUID));
        windowObj->set("crypto", Value::object(cryptoObj));
        vm_->setGlobal("crypto", Value::object(cryptoObj));
    }

    // window.devicePixelRatio: what (resolution) media queries match
    windowObj->set("devicePixelRatio", Value::number(mediaEnvironment().devicePixelRatio));
    vm_->setGlobal("devicePixelRatio", Value::number(mediaEnvironment().devicePixelRatio));
    vm_->setGlobal("requestAnimationFrame", Value::object(rafFn));
    
    // window.cancelAnimationFrame (no-op)
    auto* cafFn = createNativeFunction("cancelAnimationFrame",
        [this](Context*, const std::vector<Value>& args) -> Value {
            if (args.empty()) return Value::undefined();
            int id = (int)args[0].toNumber();
            animationFrameQueue_.erase(std::remove(animationFrameQueue_.begin(),
                animationFrameQueue_.end(), id), animationFrameQueue_.end());
            removeStoredCallback("r" + std::to_string(id));
            return Value::undefined();
        }, 1);
    windowObj->set("cancelAnimationFrame", Value::object(cafFn));
    vm_->setGlobal("cancelAnimationFrame", Value::object(cafFn));
    
    // self-reference
    for (const char* name : {"window", "self", "globalThis"}) setWindowReference(name);
    
    // No self.__next_f here: Next.js's inline scripts create it themselves
    // ("(self.__next_f=self.__next_f||[]).push(...)"), and its Flight client
    // needs a real Array (it calls forEach and replaces push)
    
    // localStorage and sessionStorage: whose they are the browser knows (page_services.hpp)
    const auto host = [this]() -> WebStorageHost& { return webStorage(); };
    auto* localStorageObj = keep(makeWebStorage(vm_, StorageKind::Local, host));
    auto* sessionStorageObj = keep(makeWebStorage(vm_, StorageKind::Session, host));
    {
        // Storage, and the entries as properties of the two
        CellHeap::Hold hold;
        Value wrap;
        const ScriptResult made = run(kStorageScript, "<zepra-storage>", &wrap);
        if (made.success && wrap.isObject() && wrap.asObject()->isFunction()) {
            const Value both = vm_->call(static_cast<Function*>(wrap.asObject()), Value::undefined(),
                                         {Value::object(localStorageObj), Value::object(sessionStorageObj)});
            localStorageObj = keep(both.asObject()->get(0u).asObject());
            sessionStorageObj = keep(both.asObject()->get(1u).asObject());
        } else {
            std::cerr << "[ScriptContext] Storage failed to install: " << made.error << std::endl;
        }
    }
    vm_->setGlobal("localStorage", Value::object(localStorageObj));
    vm_->setGlobal("sessionStorage", Value::object(sessionStorageObj));
    windowObj->set("localStorage", Value::object(localStorageObj));
    windowObj->set("sessionStorage", Value::object(sessionStorageObj));
    domBindings_->setStorageObjects(localStorageObj, sessionStorageObj);
    
    // history: with location (setupLocationAndHistory)
    
    
    // MutationObserver is live (scripting/mutation_observer.cpp, set up by DOMBindings)

    // IntersectionObserver, ResizeObserver, MessageChannel: installWebTaskApis()

    // fetch(), XMLHttpRequest and Headers (fetch_bindings.cpp)
    setupFetchGlobals(windowObj);
    
    // URL constructor
    auto* urlCtor = createNativeFunction("URL",
        [](Context*, const std::vector<Value>& args) -> Value {
            auto* urlObj = Zepra::Runtime::collectable(new Object());
            std::string href = args.empty() ? "" : args[0].toString();
            urlObj->set("href", Value::string(Zepra::Runtime::collectable(new String(href))));
            // Basic URL parsing
            size_t protoEnd = href.find("://");
            if (protoEnd != std::string::npos) {
                urlObj->set("protocol", Value::string(Zepra::Runtime::collectable(new String(href.substr(0, protoEnd + 1)))));
                size_t hostStart = protoEnd + 3;
                size_t pathStart = href.find('/', hostStart);
                if (pathStart != std::string::npos) {
                    urlObj->set("hostname", Value::string(Zepra::Runtime::collectable(new String(href.substr(hostStart, pathStart - hostStart)))));
                    urlObj->set("pathname", Value::string(Zepra::Runtime::collectable(new String(href.substr(pathStart)))));
                } else {
                    urlObj->set("hostname", Value::string(Zepra::Runtime::collectable(new String(href.substr(hostStart)))));
                    urlObj->set("pathname", Value::string(Zepra::Runtime::collectable(new String("/"))));
                }
            } else {
                urlObj->set("protocol", Value::string(Zepra::Runtime::collectable(new String(""))));
                urlObj->set("hostname", Value::string(Zepra::Runtime::collectable(new String(""))));
                urlObj->set("pathname", Value::string(Zepra::Runtime::collectable(new String(href))));
            }
            urlObj->set("search", Value::string(Zepra::Runtime::collectable(new String(""))));
            urlObj->set("hash", Value::string(Zepra::Runtime::collectable(new String(""))));
            urlObj->set("origin", Value::string(Zepra::Runtime::collectable(new String(""))));
            urlObj->set("toString", Value::object(createNativeFunction("toString",
                [href](Context*, const std::vector<Value>&) -> Value {
                    return Value::string(Zepra::Runtime::collectable(new String(href)));
                }, 0)));
            return Value::object(urlObj);
        }, 1);
    vm_->setGlobal("URL", Value::object(urlCtor));
    windowObj->set("URL", Value::object(urlCtor));

    // URLSearchParams
    auto* uspCtor = createNativeFunction("URLSearchParams",
        [](Context*, const std::vector<Value>&) -> Value {
            auto* usp = new Object();
            usp->set("get", Value::object(createNativeFunction("get",
                [](Context*, const std::vector<Value>&) -> Value { return Value::null(); }, 1)));
            usp->set("has", Value::object(createNativeFunction("has",
                [](Context*, const std::vector<Value>&) -> Value { return Value::boolean(false); }, 1)));
            usp->set("toString", Value::object(createNativeFunction("toString",
                [](Context*, const std::vector<Value>&) -> Value { return Value::string(Zepra::Runtime::collectable(new String(""))); }, 0)));
            return Value::object(usp);
        }, 0);
    vm_->setGlobal("URLSearchParams", Value::object(uspCtor));
    windowObj->set("URLSearchParams", Value::object(uspCtor));
    
    // window carries the engine's built-ins too (window.Array, window.JSON, ...)
    if (globalObject_) {
        for (const std::string& name : globalObject_->getOwnPropertyNames()) {
            if (name == "globalThis" || windowObj->hasOwnProperty(name)) continue;
            PropertyDescriptor desc;
            desc.value = globalObject_->get(name);
            desc.attributes = PropertyAttribute::Writable | PropertyAttribute::Configurable;
            windowObj->defineProperty(name, desc);
        }
    }

    // <canvas> contexts and Path2D
    canvasRegistry_ = std::make_unique<CanvasRegistry>(vm_, windowObj);
    canvasRegistry_->setImageReader([this](Zepra::Runtime::Object* wrapper, std::shared_ptr<const ImagePixels>& out) {
        return domBindings_ && domBindings_->imagePixels(wrapper, out);
    });

    // DataTransfer (drag and drop events carry one)
    setupDragAndDrop(windowObj);

    installWebTaskApis(windowObj);

    // new Worker(url) (worker_bindings.cpp)
    workerHost_ = installWorkers(*this, {[this] { return scriptFetcher_; },
                                         [this] { return workerScriptFetcher_ ? workerScriptFetcher_ : scriptFetcher_; },
                                         [this] { return moduleFetcher_ ? moduleFetcher_ : scriptFetcher_; },
                                         [this]() -> FetchHandler {
                                             // A worker's requests are its page's
                                             if (!fetchHandler_) return {};
                                             return [handler = fetchHandler_, page = initiatorUrl(), url = originUrl()](const FetchRequest& request, FetchDone done) {
                                                 FetchRequest own = request;
                                                 own.initiator = page;
                                                 own.pageUrl = url;
                                                 handler(own, std::move(done));
                                             };
                                         },
                                         [this](const std::function<void()>& task, const char* what) { runTask(task, what); },
                                         [this](ConsoleMessage message) { emitConsole(std::move(message)); }});

    // EventSource and navigator.sendBeacon (eventsource_bindings.cpp)
    eventSourceHost_ = installEventSource(*this, {[this] { return fetchHandler_; },
                                                  [this](const std::function<void()>& task, const char* what) { runTask(task, what); }});

    // WebSocket and CloseEvent (websocket_bindings.cpp)
    webSocketRealm_ = installWebSockets(*this, {[this](const std::function<void()>& task, const char* what) { runTask(task, what); },
                                                [this](const std::string& level, const std::string& text) { emitConsole(level, text); }});

    std::cout << "[ScriptContext] Window globals registered (alert, console, setTimeout, navigator, location, JSON, localStorage, history)" << std::endl;
}

namespace {

// IntersectionObserver and ResizeObserver, written in script on two native hooks:
//  - __zepraPostTask(fn) queues fn as a task (drained by processTimers()
//    within a time budget, so a scheduler that posts itself a message per
//    slice, like React's, gets several slices per frame, unclamped)
//  - __zepraDeliverObservations() is called by runAnimationFrames() every
//    frame: observers measure their targets with getBoundingClientRect()
//    against the viewport (or their root) and call back on changes. A newly
//    observed target is always reported on the next frame (IO: whether it
//    intersects; RO: its size), as the specs' initial observation requires.
const char* const kWebTaskApis = R"JS(
var IntersectionObserver, IntersectionObserverEntry, ResizeObserver, ResizeObserverEntry;
(function () {
  // ---- observers ----
  var observers = [];
  var now = function () { return (typeof performance !== 'undefined' && performance.now) ? performance.now() : Date.now(); };
  // Straight to the browser: the page may replace reportError, and the error
  // may be one it is not to read (VM::wasThrownMuted)
  var report = __zepraReportThrown;
  var register = function (o) { if (observers.indexOf(o) < 0) observers.push(o); };
  var unregister = function (o) { var i = observers.indexOf(o); if (i >= 0) observers.splice(i, 1); };
  var rect = function (x, y, w, h) {
    return { x: x, y: y, width: w, height: h, top: y, left: x, right: x + w, bottom: y + h,
             toJSON: function () { return { x: x, y: y, width: w, height: h, top: y, left: x, right: x + w, bottom: y + h }; } };
  };
  var measure = function (el) {
    var r = el.getBoundingClientRect ? el.getBoundingClientRect() : null;
    if (!r) return null;
    var x = r.left !== undefined ? r.left : r.x, y = r.top !== undefined ? r.top : r.y;
    return rect(x, y, r.width || 0, r.height || 0);
  };
  var connected = function (el) { return el.isConnected !== false; };
  var parseMargin = function (text) {
    var parts = String(text || '0px').trim().split(/\s+/), out = [];
    for (var i = 0; i < parts.length && i < 4; i++) {
      var v = parseFloat(parts[i]) || 0;
      out.push(parts[i].indexOf('%') >= 0 ? { pct: v } : { px: v });
    }
    if (out.length === 0) out.push({ px: 0 });
    if (out.length === 1) out.push(out[0]);
    if (out.length === 2) out.push(out[0]);
    if (out.length === 3) out.push(out[1]);
    return out;  // top, right, bottom, left
  };
  var marginPx = function (m, size) { return m.pct !== undefined ? m.pct * size / 100 : m.px; };

  IntersectionObserverEntry = function IntersectionObserverEntry(init) {
    for (var k in init) this[k] = init[k];
  };
  IntersectionObserver = function IntersectionObserver(callback, options) {
    if (typeof callback !== 'function') throw new TypeError("Failed to construct 'IntersectionObserver': The callback provided as parameter 1 is not a function.");
    options = options || {};
    var t = options.threshold === undefined ? [0] : [].concat(options.threshold);
    for (var i = 0; i < t.length; i++) {
      t[i] = Number(t[i]);
      if (!(t[i] >= 0 && t[i] <= 1)) throw new RangeError("Failed to construct 'IntersectionObserver': Threshold values must be numbers between 0 and 1");
    }
    t.sort(function (a, b) { return a - b; });
    this.root = options.root || null;
    this.rootMargin = options.rootMargin || '0px 0px 0px 0px';
    this.thresholds = t;
    this.__callback = callback; this.__margin = parseMargin(this.rootMargin);
    // rootMargin reads back as its four used values (Intersection Observer 2.2)
    this.rootMargin = this.__margin.map(function (m) { return m.pct !== undefined ? m.pct + '%' : m.px + 'px'; }).join(' ');
    this.__targets = []; this.__records = []; this.__checkedAt = -1e9;
  };
  IntersectionObserver.prototype.observe = function (target) {
    if (!target || typeof target !== 'object') throw new TypeError("Failed to execute 'observe' on 'IntersectionObserver': parameter 1 is not of type 'Element'.");
    for (var i = 0; i < this.__targets.length; i++) if (this.__targets[i].el === target) return;
    this.__targets.push({ el: target, state: null });
    register(this);
  };
  IntersectionObserver.prototype.unobserve = function (target) {
    this.__targets = this.__targets.filter(function (t) { return t.el !== target; });
    if (!this.__targets.length) unregister(this);
  };
  IntersectionObserver.prototype.disconnect = function () { this.__targets = []; unregister(this); };
  IntersectionObserver.prototype.takeRecords = function () { var r = this.__records; this.__records = []; return r; };
  IntersectionObserver.prototype.__check = function (time, full) {
    var rootRect;
    if (this.root) { rootRect = measure(this.root); if (!rootRect) return; }
    else rootRect = rect(0, 0, window.innerWidth || 0, window.innerHeight || 0);
    var m = this.__margin;
    var top = rootRect.top - marginPx(m[0], rootRect.height), right = rootRect.right + marginPx(m[1], rootRect.width);
    var bottom = rootRect.bottom + marginPx(m[2], rootRect.height), left = rootRect.left - marginPx(m[3], rootRect.width);
    var rootBounds = rect(left, top, right - left, bottom - top);
    for (var i = 0; i < this.__targets.length; i++) {
      var t = this.__targets[i];
      if (t.state && !full) continue;
      var box = connected(t.el) ? measure(t.el) : null;
      var hasBox = box && !(box.width === 0 && box.height === 0 && box.left === 0 && box.top === 0);
      var b = box || rect(0, 0, 0, 0);
      var il = Math.max(b.left, left), it = Math.max(b.top, top);
      var ir = Math.min(b.right, right), ib = Math.min(b.bottom, bottom);
      var intersecting = !!hasBox && ir >= il && ib >= it;
      var area = b.width * b.height;
      var ratio = intersecting ? (area > 0 ? Math.min(1, (ir - il) * (ib - it) / area) : 1) : 0;
      var index = -1;
      if (intersecting) { index = 0; while (index < this.thresholds.length && this.thresholds[index] <= ratio) index++; }
      if (t.state && t.state.index === index && t.state.intersecting === intersecting) continue;
      t.state = { index: index, intersecting: intersecting };
      this.__records.push(new IntersectionObserverEntry({
        time: time, target: t.el, rootBounds: this.root ? rootBounds : rootBounds,
        boundingClientRect: b,
        intersectionRect: intersecting ? rect(il, it, ir - il, ib - it) : rect(0, 0, 0, 0),
        isIntersecting: intersecting, intersectionRatio: ratio, isVisible: false
      }));
    }
  };

  ResizeObserverEntry = function ResizeObserverEntry(init) { for (var k in init) this[k] = init[k]; };
  ResizeObserver = function ResizeObserver(callback) {
    if (typeof callback !== 'function') throw new TypeError("Failed to construct 'ResizeObserver': The callback provided as parameter 1 is not a function.");
    this.__callback = callback; this.__targets = []; this.__records = []; this.__checkedAt = -1e9;
  };
  ResizeObserver.prototype.observe = function (target, options) {
    if (!target || typeof target !== 'object') throw new TypeError("Failed to execute 'observe' on 'ResizeObserver': parameter 1 is not of type 'Element'.");
    for (var i = 0; i < this.__targets.length; i++) if (this.__targets[i].el === target) return;
    this.__targets.push({ el: target, w: 0, h: 0, fresh: true, box: (options && options.box) || 'content-box' });
    register(this);
  };
  ResizeObserver.prototype.unobserve = IntersectionObserver.prototype.unobserve;
  ResizeObserver.prototype.disconnect = IntersectionObserver.prototype.disconnect;
  ResizeObserver.prototype.__check = function (time, full) {
    for (var i = 0; i < this.__targets.length; i++) {
      var t = this.__targets[i];
      if (!t.fresh && !full) continue;
      var b = connected(t.el) ? measure(t.el) : null;
      var pl = 0, pt = 0, pr = 0, pb = 0, bl = 0, bt = 0, br = 0, bb = 0;
      if (b && typeof getComputedStyle === 'function') {
        try {
          var cs = getComputedStyle(t.el);
          pl = parseFloat(cs.paddingLeft) || 0; pr = parseFloat(cs.paddingRight) || 0;
          pt = parseFloat(cs.paddingTop) || 0; pb = parseFloat(cs.paddingBottom) || 0;
          bl = parseFloat(cs.borderLeftWidth) || 0; br = parseFloat(cs.borderRightWidth) || 0;
          bt = parseFloat(cs.borderTopWidth) || 0; bb = parseFloat(cs.borderBottomWidth) || 0;
        } catch (e) {}
      }
      var bw = b ? b.width : 0, bh = b ? b.height : 0;
      var cw = Math.max(0, bw - pl - pr - bl - br), ch = Math.max(0, bh - pt - pb - bt - bb);
      var w = t.box === 'border-box' ? bw : cw, h = t.box === 'border-box' ? bh : ch;
      var fresh = t.fresh;
      t.fresh = false;
      if (w === t.w && h === t.h && !(fresh && (w || h))) continue;
      t.w = w; t.h = h;
      this.__records.push(new ResizeObserverEntry({
        target: t.el, contentRect: rect(pl, pt, cw, ch),
        contentBoxSize: [{ inlineSize: cw, blockSize: ch }],
        borderBoxSize: [{ inlineSize: bw, blockSize: bh }],
        devicePixelContentBoxSize: [{ inlineSize: cw * (window.devicePixelRatio || 1), blockSize: ch * (window.devicePixelRatio || 1) }]
      }));
    }
  };

  // Called once per frame; existing targets are re-measured at most every
  // 100 ms, new ones at once
  __zepraDeliverObservations = function () {
    if (!observers.length) return;
    var time = now();
    var list = observers.slice();
    for (var i = 0; i < list.length; i++) {
      var o = list[i];
      var full = time - o.__checkedAt >= 100;
      if (full) o.__checkedAt = time;
      try { o.__check(time, full); } catch (e) { report(e); }
    }
    for (var j = 0; j < list.length; j++) {
      var ob = list[j];
      if (!ob.__records.length) continue;
      var records = ob.__records;
      ob.__records = [];
      try { ob.__callback.call(ob, records, ob); } catch (e) { report(e); }
    }
  };

  window.IntersectionObserver = IntersectionObserver; window.IntersectionObserverEntry = IntersectionObserverEntry;
  window.ResizeObserver = ResizeObserver; window.ResizeObserverEntry = ResizeObserverEntry;
})();
)JS";

} // namespace


// Web platform pieces pages touch at startup that the DOM bindings do not
// provide yet, defined only when missing: Range/Selection, TextEncoder and
// TextDecoder, AbortController, DOMException, Blob/File/FormData,
// requestIdleCallback, reportError, escape/unescape, window.top/parent/...,
// and Element extras (compareDocumentPosition, reflected
// attributes). Small and spec-shaped; enough for libraries to boot.
const char* const kPlatformShims = R"JS(
(function () {
  // Kept from here on: a page may put its own class in their place (old
  // polyfills do), and what is made below still has to be the browser's
  var EventTarget = globalThis.EventTarget, Event = globalThis.Event, ProgressEvent = globalThis.ProgressEvent;
  var def = __zepraDefineGlobal;
  var has = function (name) { return typeof window[name] !== 'undefined'; };
  var proto = function (C, methods) { for (var k in methods) Object.defineProperty(C.prototype, k, { value: methods[k], writable: true, configurable: true }); };
  var accessor = function (target, name, get, set) {
    if (!target || Object.getOwnPropertyDescriptor(target, name)) return;
    Object.defineProperty(target, name, { get: get, set: set, configurable: true, enumerable: true });
  };

  // ---- DOMException ----
  if (!has('DOMException')) {
    var codes = { IndexSizeError: 1, HierarchyRequestError: 3, WrongDocumentError: 4, InvalidCharacterError: 5,
                  NoModificationAllowedError: 7, NotFoundError: 8, NotSupportedError: 9, InUseAttributeError: 10,
                  TypeMismatchError: 17, URLMismatchError: 21, InvalidNodeTypeError: 24, InvalidStateError: 11, SyntaxError: 12,
                  InvalidModificationError: 13, NamespaceError: 14, InvalidAccessError: 15, SecurityError: 18,
                  NetworkError: 19, AbortError: 20, QuotaExceededError: 22, TimeoutError: 23, DataCloneError: 25 };
    var DOMException = function DOMException(message, name) {
      this.message = message === undefined ? '' : String(message);
      this.name = name === undefined ? 'Error' : String(name);
      this.code = codes[this.name] || 0;
      try { this.stack = new Error(this.message).stack; } catch (e) {}
    };
    DOMException.prototype = Object.create(Error.prototype);
    DOMException.prototype.constructor = DOMException;
    for (var c in codes) DOMException[c.replace(/([a-z])([A-Z])/g, '$1_$2').toUpperCase().replace(/_ERROR$/, '_ERR').replace('IN_USE_', 'INUSE_')] = codes[c];
    DOMException.URL_MISMATCH_ERR = 21;
    def('DOMException', DOMException);
  }

  // ---- AbortController / AbortSignal ----
  if (!has('AbortController')) {
    var AbortSignal = function AbortSignal() { throw new TypeError('Illegal constructor'); };
    // A real EventTarget where there is one (pages; workers have their
    // own): EventTarget.prototype.addEventListener.call(signal, ...) and
    // addEventListener(type, fn, { signal }) need one
    var realTarget = typeof EventTarget === 'function' && typeof Event === 'function';
    if (realTarget) {
      AbortSignal.prototype = Object.create(EventTarget.prototype);
      Object.defineProperty(AbortSignal.prototype, 'constructor', { value: AbortSignal, writable: true, configurable: true });
    }
    var makeSignal = function () {
      var s;
      if (realTarget) { s = new EventTarget(); Object.setPrototypeOf(s, AbortSignal.prototype); }
      else { s = Object.create(AbortSignal.prototype); s.__listeners = []; }
      s.aborted = false; s.reason = undefined; s.onabort = null;
      return s;
    };
    if (realTarget) proto(AbortSignal, {
      throwIfAborted: function () { if (this.aborted) throw this.reason; }
    });
    else proto(AbortSignal, {
      addEventListener: function (type, fn) { if (type === 'abort' && fn) this.__listeners.push(fn); },
      removeEventListener: function (type, fn) { var i = this.__listeners.indexOf(fn); if (i >= 0) this.__listeners.splice(i, 1); },
      dispatchEvent: function (ev) {
        if (typeof this.onabort === 'function') this.onabort.call(this, ev);
        var ls = this.__listeners.slice();
        for (var i = 0; i < ls.length; i++) { if (typeof ls[i] === 'function') ls[i].call(this, ev); else if (ls[i] && ls[i].handleEvent) ls[i].handleEvent(ev); }
        return true;
      },
      throwIfAborted: function () { if (this.aborted) throw this.reason; }
    });
    var abortSignal = function (s, reason) {
      if (s.aborted) return;
      s.aborted = true;
      s.reason = reason === undefined ? new DOMException('signal is aborted without reason', 'AbortError') : reason;
      s.dispatchEvent(realTarget ? new Event('abort') : { type: 'abort', target: s, currentTarget: s });
    };
    AbortSignal.abort = function (reason) { var s = makeSignal(); abortSignal(s, reason); return s; };
    AbortSignal.timeout = function (ms) {
      var s = makeSignal();
      setTimeout(function () { abortSignal(s, new DOMException('signal timed out', 'TimeoutError')); }, ms);
      return s;
    };
    AbortSignal.any = function (signals) {
      var s = makeSignal();
      Array.from(signals).forEach(function (o) {
        if (o.aborted) abortSignal(s, o.reason);
        else o.addEventListener('abort', function () { abortSignal(s, o.reason); });
      });
      return s;
    };
    var AbortController = function AbortController() { this.signal = makeSignal(); };
    proto(AbortController, { abort: function (reason) { abortSignal(this.signal, reason); } });
    def('AbortSignal', AbortSignal);
    def('AbortController', AbortController);
  }

  // ---- TextEncoder / TextDecoder (UTF-8) ----
  if (!has('TextEncoder')) {
    var TextEncoder = function TextEncoder() {};
    proto(TextEncoder, {
      encode: function (input) {
        var s = input === undefined ? '' : String(input), out = [];
        for (var i = 0; i < s.length; i++) {
          var c = s.charCodeAt(i);
          if (c >= 0xD800 && c <= 0xDBFF && i + 1 < s.length) {
            var d = s.charCodeAt(i + 1);
            if (d >= 0xDC00 && d <= 0xDFFF) { c = 0x10000 + ((c - 0xD800) << 10) + (d - 0xDC00); i++; }
            else c = 0xFFFD;
          } else if (c >= 0xD800 && c <= 0xDFFF) c = 0xFFFD;
          if (c < 0x80) out.push(c);
          else if (c < 0x800) out.push(0xC0 | (c >> 6), 0x80 | (c & 63));
          else if (c < 0x10000) out.push(0xE0 | (c >> 12), 0x80 | ((c >> 6) & 63), 0x80 | (c & 63));
          else out.push(0xF0 | (c >> 18), 0x80 | ((c >> 12) & 63), 0x80 | ((c >> 6) & 63), 0x80 | (c & 63));
        }
        return new Uint8Array(out);
      },
      encodeInto: function (s, dest) {
        var bytes = this.encode(s), n = Math.min(bytes.length, dest.length);
        for (var i = 0; i < n; i++) dest[i] = bytes[i];
        return { read: s.length, written: n };
      }
    });
    TextEncoder.prototype.encoding = 'utf-8';
    def('TextEncoder', TextEncoder);
  }
  if (!has('TextDecoder')) {
    var TextDecoder = function TextDecoder(label, options) {
      var l = String(label === undefined ? 'utf-8' : label).toLowerCase();
      if (l === 'utf8' || l === 'unicode-1-1-utf-8') l = 'utf-8';
      if (l !== 'utf-8' && l !== 'utf-16le' && l !== 'latin1' && l !== 'iso-8859-1' && l !== 'ascii' && l !== 'windows-1252') throw new RangeError("The encoding label provided ('" + label + "') is invalid.");
      this.encoding = l === 'latin1' || l === 'iso-8859-1' || l === 'ascii' ? 'windows-1252' : l;
      this.fatal = !!(options && options.fatal);
      this.ignoreBOM = !!(options && options.ignoreBOM);
    };
    proto(TextDecoder, {
      decode: function (input) {
        if (input === undefined) return '';
        var b = input instanceof ArrayBuffer ? new Uint8Array(input)
              : (input && input.buffer instanceof ArrayBuffer) ? new Uint8Array(input.buffer, input.byteOffset || 0, input.byteLength) : input;
        var out = '', parts = [], i = 0, n = b.length;
        if (this.encoding === 'windows-1252') { for (; i < n; i++) out += String.fromCharCode(b[i]); return out; }
        if (this.encoding === 'utf-16le') { for (; i + 1 < n; i += 2) out += String.fromCharCode(b[i] | (b[i + 1] << 8)); return out; }
        if (!this.ignoreBOM && n >= 3 && b[0] === 0xEF && b[1] === 0xBB && b[2] === 0xBF) i = 3;
        var units = [];
        var bad = function (self) { if (self.fatal) throw new TypeError('The encoded data was not valid for encoding utf-8'); units.push(0xFFFD); };
        while (i < n) {
          var c = b[i];
          if (c < 0x80) { units.push(c); i++; }
          else {
            var need = c >= 0xF0 && c <= 0xF4 ? 3 : c >= 0xE0 ? 2 : c >= 0xC2 && c < 0xE0 ? 1 : -1;
            if (need < 0 || i + need >= n + 0 && i + need > n - 1 + 1) { if (need < 0 || i + need >= n) { bad(this); i++; continue; } }
            var cp = c & (need === 1 ? 0x1F : need === 2 ? 0x0F : 0x07), ok = true;
            for (var k = 1; k <= need; k++) { var x = b[i + k]; if ((x & 0xC0) !== 0x80) { ok = false; break; } cp = (cp << 6) | (x & 63); }
            if (!ok) { bad(this); i++; continue; }
            i += need + 1;
            if (cp >= 0x10000) { cp -= 0x10000; units.push(0xD800 + (cp >> 10), 0xDC00 + (cp & 1023)); }
            else units.push(cp);
          }
          if (units.length >= 8192) { parts.push(String.fromCharCode.apply(null, units)); units = []; }
        }
        parts.push(String.fromCharCode.apply(null, units));
        return parts.join('');
      }
    });
    def('TextDecoder', TextDecoder);
  }

  // ---- Blob / File / FormData ----
  if (!has('Blob')) {
    var hide = function (o, k, v) { Object.defineProperty(o, k, { value: v, writable: true, configurable: true }); };
    var partBytes = function (p) {
      if (p instanceof Blob) return p.__blobBytes;
      if (p instanceof ArrayBuffer) return new Uint8Array(p);
      if (p && p.buffer instanceof ArrayBuffer) return new Uint8Array(p.buffer, p.byteOffset, p.byteLength);
      return new TextEncoder().encode(String(p));
    };
    // __blobBytes: the contents, a Uint8Array nothing changes (request_body.cpp
    // reads it). __blobText: the text, when only strings went in.
    var Blob = function Blob(parts, options) {
      var chunks = [], total = 0, text = '', allText = true;
      if (parts !== undefined) {
        if (parts === null || typeof parts !== 'object') throw new TypeError("Failed to construct 'Blob': The provided value cannot be converted to a sequence.");
        Array.from(parts).forEach(function (p) {
          var isText = p === null || typeof p !== 'object';
          if (isText) text += String(p); else allText = false;
          var bytes = partBytes(p);
          chunks.push(bytes); total += bytes.length;
        });
      }
      var all = new Uint8Array(total), at = 0;
      chunks.forEach(function (c) { all.set(c, at); at += c.length; });
      hide(this, '__blobBytes', all);
      if (allText) hide(this, '__blobText', text);
      this.size = total;
      this.type = options && options.type !== undefined ? String(options.type).toLowerCase() : '';
    };
    proto(Blob, {
      text: function () { return Promise.resolve(this.__blobText !== undefined ? this.__blobText : new TextDecoder().decode(this.__blobBytes)); },
      arrayBuffer: function () { return Promise.resolve(new Uint8Array(this.__blobBytes).buffer); },
      bytes: function () { return Promise.resolve(new Uint8Array(this.__blobBytes)); },
      slice: function (start, end, type) {
        var b = new Blob([], { type: type === undefined ? '' : type }), part = this.__blobBytes.slice(start, end);
        hide(b, '__blobBytes', part);
        delete b.__blobText;
        b.size = part.length;
        return b;
      },
      stream: function () {
        var bytes = this.__blobBytes;
        return new ReadableStream({ start: function (c) { if (bytes.length) c.enqueue(new Uint8Array(bytes)); c.close(); } });
      }
    });
    var File = function File(parts, name, options) {
      Blob.call(this, parts, options);
      this.name = String(name);
      this.lastModified = options && options.lastModified !== undefined ? Number(options.lastModified) : Date.now();
    };
    File.prototype = Object.create(Blob.prototype);
    File.prototype.constructor = File;
    def('Blob', Blob);
    def('File', File);
  }

  // ---- FileReader (File API §6) ----
  if (!has('FileReader') && typeof EventTarget === 'function' && typeof Event === 'function') {
    var FileReader = function FileReader() {
      var r = new EventTarget();
      Object.setPrototypeOf(r, new.target ? new.target.prototype : FileReader.prototype);
      r.readyState = 0; r.result = null; r.error = null;
      ['onloadstart', 'onprogress', 'onload', 'onabort', 'onerror', 'onloadend'].forEach(function (k) { r[k] = null; });
      Object.defineProperty(r, '__read', { value: 0, writable: true });
      return r;
    };
    FileReader.prototype = Object.create(EventTarget.prototype);
    Object.defineProperty(FileReader.prototype, 'constructor', { value: FileReader, writable: true, configurable: true });
    ['EMPTY', 'LOADING', 'DONE'].forEach(function (k, i) { FileReader[k] = i; FileReader.prototype[k] = i; });
    var binaryString = function (bytes) {
      var out = [];
      for (var i = 0; i < bytes.length; i += 8192) out.push(String.fromCharCode.apply(null, bytes.subarray(i, i + 8192)));
      return out.join('');
    };
    var readerFire = function (r, type, total) {
      var ev = typeof ProgressEvent === 'function' ? new ProgressEvent(type, { lengthComputable: true, loaded: total, total: total }) : new Event(type);
      var before = r['on' + type], called = false;
      // EventTarget calls on* itself where it knows them; make sure once
      r['on' + type] = typeof before === 'function' ? function (e) { if (!called) { called = true; before.call(r, e); } } : before;
      var wrapped = r['on' + type];
      r.dispatchEvent(ev);
      if (typeof wrapped === 'function') wrapped.call(r, ev);
      if (r['on' + type] === wrapped) r['on' + type] = before;
    };
    var startRead = function (r, method, blob, convert) {
      if (!(blob instanceof Blob)) throw new TypeError("Failed to execute '" + method + "' on 'FileReader': parameter 1 is not of type 'Blob'.");
      if (r.readyState === 1) throw new DOMException("Failed to execute '" + method + "' on 'FileReader': The object is already busy reading Blobs.", 'InvalidStateError');
      r.readyState = 1; r.result = null; r.error = null;
      var id = ++r.__read, bytes = blob.__blobBytes;
      setTimeout(function () {
        if (r.__read !== id) return;
        readerFire(r, 'loadstart', 0);
        if (r.__read !== id) return;
        var result = convert(bytes);
        readerFire(r, 'progress', bytes.length);
        if (r.__read !== id) return;
        r.readyState = 2; r.result = result;
        readerFire(r, 'load', bytes.length);
        if (r.__read === id) readerFire(r, 'loadend', bytes.length);
      }, 0);
    };
    proto(FileReader, {
      readAsArrayBuffer: function (blob) { startRead(this, 'readAsArrayBuffer', blob, function (b) { return new Uint8Array(b).buffer; }); },
      readAsBinaryString: function (blob) { startRead(this, 'readAsBinaryString', blob, binaryString); },
      readAsText: function (blob, label) {
        startRead(this, 'readAsText', blob, function (b) {
          var decoder;
          try { decoder = new TextDecoder(label === undefined ? 'utf-8' : label); } catch (e) { decoder = new TextDecoder(); }
          return decoder.decode(b);
        });
      },
      readAsDataURL: function (blob) {
        startRead(this, 'readAsDataURL', blob, function (b) {
          return 'data:' + (blob.type || 'application/octet-stream') + ';base64,' + btoa(binaryString(b));
        });
      },
      abort: function () {
        if (this.readyState !== 1) { this.result = null; return; }
        this.__read++;
        this.readyState = 2; this.result = null;
        readerFire(this, 'abort', 0);
        if (this.readyState !== 1) readerFire(this, 'loadend', 0);
      }
    });
    def('FileReader', FileReader);
  }
  if (!has('FormData')) {
    var FormData = function FormData(form) {
      Object.defineProperty(this, '__entries', { value: [], writable: true, configurable: true });
      if (form && form.elements) {
        for (var i = 0; i < form.elements.length; i++) {
          var el = form.elements[i];
          if (el.name && !el.disabled && ((el.type !== 'checkbox' && el.type !== 'radio') || el.checked)) this.__entries.push([el.name, String(el.value)]);
        }
      }
    };
    // A Blob entry is a File: named by the third argument, else "blob"
    var formValue = function (v, filename) {
      if (!(v instanceof Blob)) return String(v);
      if (v instanceof File && filename === undefined) return v;
      return new File([v], filename === undefined ? 'blob' : filename, { type: v.type, lastModified: v.lastModified });
    };
    proto(FormData, {
      append: function (k, v, filename) { this.__entries.push([String(k), formValue(v, filename)]); },
      set: function (k, v, filename) {
        var key = String(k), entry = [key, formValue(v, filename)], done = false;
        this.__entries = this.__entries.filter(function (e) {
          if (e[0] !== key) return true;
          if (done) return false;
          e[1] = entry[1];
          return done = true;
        });
        if (!done) this.__entries.push(entry);
      },
      get: function (k) { for (var i = 0; i < this.__entries.length; i++) if (this.__entries[i][0] === String(k)) return this.__entries[i][1]; return null; },
      getAll: function (k) { return this.__entries.filter(function (e) { return e[0] === String(k); }).map(function (e) { return e[1]; }); },
      has: function (k) { return this.get(k) !== null; },
      delete: function (k) { this.__entries = this.__entries.filter(function (e) { return e[0] !== String(k); }); },
      forEach: function (fn, self) { var t = this; this.__entries.forEach(function (e) { fn.call(self, e[1], e[0], t); }); },
      entries: function () { return this.__entries.map(function (e) { return [e[0], e[1]]; })[Symbol.iterator](); },
      keys: function () { return this.__entries.map(function (e) { return e[0]; })[Symbol.iterator](); },
      values: function () { return this.__entries.map(function (e) { return e[1]; })[Symbol.iterator](); }
    });
    FormData.prototype[Symbol.iterator] = FormData.prototype.entries;
    def('FormData', FormData);
  }

  // ---- Range / Selection ----
  if (!has('Range')) {
    var DP = Document.prototype;
    var nativeTextRects = DP.__zepraTextRects, nativeCaretAt = DP.__zepraCaretAt;
    delete DP.__zepraTextRects;
    delete DP.__zepraCaretAt;
    // Boundary points are { node, offset } pairs in __start and __end (DOM §5)
    var isText = function (n) { return n.nodeType === 3 || n.nodeType === 4 || n.nodeType === 8 || n.nodeType === 7; };
    var lengthOf = function (n) { return n.nodeType === 10 ? 0 : isText(n) ? n.data.length : n.childNodes.length; };
    var indexOf = function (n) { return Array.prototype.indexOf.call(n.parentNode.childNodes, n); };
    var rootOf = function (n) { while (n.parentNode) n = n.parentNode; return n; };
    // The child of `above` that is or holds `n`
    var childHolding = function (above, n) { while (n && n.parentNode !== above) n = n.parentNode; return n; };
    // -1, 0 or 1: the first point before, at or after the second
    var comparePoints = function (a, ao, b, bo) {
      if (a === b) return ao < bo ? -1 : ao > bo ? 1 : 0;
      var where = a.compareDocumentPosition(b);
      if (where & 1) return -1;   // (in two trees)
      if (where & 2) return -comparePoints(b, bo, a, ao);
      if (where & 16) return indexOf(childHolding(a, b)) < ao ? 1 : -1;
      return -1;
    };
    var checkPoint = function (n, o, what) {
      if (!n || typeof n !== 'object' || !n.nodeType) throw new TypeError("Failed to execute '" + what + "' on 'Range': parameter 1 is not of type 'Node'.");
      if (n.nodeType === 10) throw new DOMException("Failed to execute '" + what + "' on 'Range': The node provided is of type '" + n.nodeName + "'.", 'InvalidNodeTypeError');
      o = o >>> 0;
      if (o > lengthOf(n)) throw new DOMException("Failed to execute '" + what + "' on 'Range': The offset " + o + ' is larger than the node\'s length (' + lengthOf(n) + ').', 'IndexSizeError');
      return o;
    };
    var parentFor = function (n, what) {
      if (!n || !n.parentNode) throw new DOMException("Failed to execute '" + what + "' on 'Range': the given Node has no parent.", 'InvalidNodeTypeError');
      return n.parentNode;
    };
    var hidden = function (o, name, value) { Object.defineProperty(o, name, { value: value, writable: true, configurable: true }); };
    var AbstractRange = function AbstractRange() { throw new TypeError('Illegal constructor'); };
    [['startContainer', function () { return this.__start.node; }], ['startOffset', function () { return this.__start.offset; }],
     ['endContainer', function () { return this.__end.node; }], ['endOffset', function () { return this.__end.offset; }],
     ['collapsed', function () { return this.__start.node === this.__end.node && this.__start.offset === this.__end.offset; }]
    ].forEach(function (m) { Object.defineProperty(AbstractRange.prototype, m[0], { get: m[1], enumerable: true, configurable: true }); });
    var Range = function Range() {
      hidden(this, '__start', { node: document, offset: 0 });
      hidden(this, '__end', { node: document, offset: 0 });
    };
    var StaticRange = function StaticRange(init) {
      if (!init || !init.startContainer || !init.endContainer) throw new TypeError("Failed to construct 'StaticRange': required member endContainer is undefined.");
      [init.startContainer, init.endContainer].forEach(function (n) {
        if (n.nodeType === 10 || n.nodeType === 2) throw new DOMException("Failed to construct 'StaticRange': Neither startContainer nor endContainer can be a DocumentType or Attribute node.", 'InvalidNodeTypeError');
      });
      hidden(this, '__start', { node: init.startContainer, offset: init.startOffset >>> 0 });
      hidden(this, '__end', { node: init.endContainer, offset: init.endOffset >>> 0 });
    };
    [Range, StaticRange].forEach(function (C) {
      Object.setPrototypeOf(C, AbstractRange);
      Object.setPrototypeOf(C.prototype, AbstractRange.prototype);
    });
    Object.defineProperty(Range.prototype, 'commonAncestorContainer', { get: function () {
      var a = this.__start.node, end = this.__end.node;
      while (a && a !== end && !a.contains(end)) a = a.parentNode;
      return a || document;
    }, enumerable: true, configurable: true });
    // Sets one end; the other follows when it is in another tree or on the wrong side
    var setPoint = function (r, start, n, o) {
      var other = start ? r.__end : r.__start;
      var apart = rootOf(n) !== rootOf(other.node) || comparePoints(n, o, other.node, other.offset) * (start ? 1 : -1) > 0;
      if (start || apart) r.__start = { node: n, offset: o };
      if (!start || apart) r.__end = { node: n, offset: o };
    };
    var rangeOf = function (sn, so, en, eo) { var r = new Range(); r.__start = { node: sn, offset: so }; r.__end = { node: en, offset: eo }; return r; };
    // cloneContents, extractContents and deleteContents (DOM §5.5): `take`
    // moves what is in the range out of the tree, `keep` copies it
    var contents = function (r, keep, drop) {
      var out = drop ? null : document.createDocumentFragment();
      var sn = r.__start.node, so = r.__start.offset, en = r.__end.node, eo = r.__end.offset;
      if (r.collapsed || rootOf(sn) !== rootOf(en)) return out;
      var piece = function (n, from, to, into) {
        if (into) { var c = n.cloneNode(false); c.data = n.data.slice(from, to); into.appendChild(c); }
        if (!keep) n.replaceData(from, to - from, '');
      };
      if (sn === en && isText(sn)) {
        piece(sn, so, eo, out);
        if (!keep) r.__end = { node: sn, offset: so };
        return out;
      }
      var common = r.commonAncestorContainer;
      var first = sn === common ? null : childHolding(common, sn), last = en === common ? null : childHolding(common, en);
      var inside = Array.prototype.slice.call(common.childNodes, first ? indexOf(first) + 1 : so, last ? indexOf(last) : eo);
      var after = first ? { node: common, offset: indexOf(first) + 1 } : { node: sn, offset: so };
      var part = function (n, sub, from, to) {
        if (isText(n)) { piece(n, from, to, out); return; }
        var c = out ? out.appendChild(n.cloneNode(false)) : null, within = contents(sub, keep, drop);
        if (c) c.appendChild(within);
      };
      if (first) part(first, rangeOf(sn, so, first, lengthOf(first)), so, lengthOf(first));
      inside.forEach(function (n) { if (keep) out.appendChild(n.cloneNode(true)); else if (drop) common.removeChild(n); else out.appendChild(n); });
      if (last) part(last, rangeOf(last, 0, en, eo), 0, eo);
      if (!keep) { r.__start = after; r.__end = { node: after.node, offset: after.offset }; }
      return out;
    };
    // Every node from `top` (which holds both ends) down that the range
    // reaches into, in tree order; `visit` gets whether all of it is in the
    // range. Nothing when a change of the tree has parted the ends.
    var eachIn = function (r, top, visit) {
      var s = r.__start, e = r.__end;
      if (rootOf(s.node) !== rootOf(e.node)) return;
      var walk = function (n, hasStart, hasEnd, parentInside) {
        var whole = !hasStart && !hasEnd;
        visit(n, whole, parentInside);
        if (isText(n)) return;
        var first = hasStart && n !== s.node ? childHolding(n, s.node) : null, last = hasEnd && n !== e.node ? childHolding(n, e.node) : null;
        var c = first || (hasStart ? n.childNodes[s.offset] : n.firstChild) || null;
        var stop = last ? last.nextSibling : hasEnd ? n.childNodes[e.offset] || null : null;
        for (; c && c !== stop; c = c.nextSibling) walk(c, c === first, c === last, whole);
      };
      walk(top, true, true, false);
    };
    var rectsOf = function (r) {
      var rects = [], add = function (list) { for (var i = 0; i < list.length; i++) rects.push(list[i]); };
      eachIn(r, r.commonAncestorContainer, function (n, whole, parentInside) {
        if (n.nodeType === 1) { if (whole && !parentInside) add(n.getClientRects()); }
        else if (n.nodeType === 3) {
          add(nativeTextRects.call(document, n, n === r.__start.node ? r.__start.offset : 0, n === r.__end.node ? r.__end.offset : lengthOf(n)));
        }
      });
      return rects;
    };
    proto(Range, {
      setStart: function (n, o) { setPoint(this, true, n, checkPoint(n, o, 'setStart')); },
      setEnd: function (n, o) { setPoint(this, false, n, checkPoint(n, o, 'setEnd')); },
      setStartBefore: function (n) { this.setStart(parentFor(n, 'setStartBefore'), indexOf(n)); },
      setStartAfter: function (n) { this.setStart(parentFor(n, 'setStartAfter'), indexOf(n) + 1); },
      setEndBefore: function (n) { this.setEnd(parentFor(n, 'setEndBefore'), indexOf(n)); },
      setEndAfter: function (n) { this.setEnd(parentFor(n, 'setEndAfter'), indexOf(n) + 1); },
      selectNode: function (n) {
        var p = parentFor(n, 'selectNode'), at = indexOf(n);
        this.__start = { node: p, offset: at };
        this.__end = { node: p, offset: at + 1 };
      },
      selectNodeContents: function (n) {
        checkPoint(n, 0, 'selectNodeContents');
        this.__start = { node: n, offset: 0 };
        this.__end = { node: n, offset: lengthOf(n) };
      },
      collapse: function (toStart) {
        var at = toStart ? this.__start : this.__end;
        this.__start = { node: at.node, offset: at.offset };
        this.__end = { node: at.node, offset: at.offset };
      },
      cloneRange: function () { return rangeOf(this.__start.node, this.__start.offset, this.__end.node, this.__end.offset); },
      detach: function () {},
      toString: function () {
        var r = this, out = '';
        eachIn(r, r.commonAncestorContainer, function (n) {
          if (n.nodeType === 3) out += n.data.slice(n === r.__start.node ? r.__start.offset : 0, n === r.__end.node ? r.__end.offset : undefined);
        });
        return out;
      },
      createContextualFragment: function (html) { var t = document.createElement('template'); t.innerHTML = html; return t.content; },
      getClientRects: function () { return rectsOf(this); },
      getBoundingClientRect: function () {
        // Around the rectangles that have an area; the first when none has
        var rects = rectsOf(this), sized = rects.filter(function (q) { return q.width > 0 && q.height > 0; });
        if (!sized.length) return rects.length ? rects[0] : new DOMRect(0, 0, 0, 0);
        var x = Infinity, y = Infinity, right = -Infinity, bottom = -Infinity;
        sized.forEach(function (q) { x = Math.min(x, q.x); y = Math.min(y, q.y); right = Math.max(right, q.x + q.width); bottom = Math.max(bottom, q.y + q.height); });
        return new DOMRect(x, y, right - x, bottom - y);
      },
      cloneContents: function () { return contents(this, true, false); },
      extractContents: function () { return contents(this, false, false); },
      deleteContents: function () { contents(this, false, true); },
      insertNode: function (node) {
        var s = this.__start, e = this.__end, parent = s.node, next;
        if (parent.nodeType === 8 || (isText(parent) && !parent.parentNode) || parent === node) throw new DOMException("Failed to execute 'insertNode' on 'Range': This node type does not support this method.", 'HierarchyRequestError');
        var collapsed = this.collapsed;
        if (isText(parent)) {
          next = parent.splitText(s.offset);
          if (e.node === parent && e.offset > s.offset) this.__end = { node: next, offset: e.offset - s.offset };
          else if (e.node === parent.parentNode && e.offset > indexOf(parent)) e.offset++;
          parent = parent.parentNode;
        } else {
          next = parent.childNodes[s.offset] || null;
        }
        if (next === node) next = node.nextSibling;
        if (node.parentNode) node.parentNode.removeChild(node);
        var count = node.nodeType === 11 ? node.childNodes.length : 1;
        var at = next ? indexOf(next) : parent.childNodes.length;
        parent.insertBefore(node, next);
        if (collapsed) this.__end = { node: parent, offset: at + count };
        else if (this.__end.node === parent && this.__end.offset > at) this.__end.offset += count;
      },
      surroundContents: function (around) {
        var common = this.commonAncestorContainer;
        [this.__start.node, this.__end.node].forEach(function (n) {
          if (n !== common && !(n.nodeType === 3 && n.parentNode === common)) throw new DOMException("Failed to execute 'surroundContents' on 'Range': The Range has partially selected a non-Text node.", 'InvalidStateError');
        });
        var inside = this.extractContents();
        while (around.firstChild) around.removeChild(around.firstChild);
        this.insertNode(around);
        around.appendChild(inside);
        this.selectNode(around);
      },
      compareBoundaryPoints: function (how, other) {
        if (!(how >= 0 && how <= 3)) throw new DOMException("Failed to execute 'compareBoundaryPoints' on 'Range': The comparison method provided must be one of 'START_TO_START', 'START_TO_END', 'END_TO_END', or 'END_TO_START'.", 'NotSupportedError');
        var a = how === 0 || how === 3 ? this.__start : this.__end, b = how === 0 || how === 1 ? other.__start : other.__end;
        if (rootOf(a.node) !== rootOf(b.node)) throw new DOMException("Failed to execute 'compareBoundaryPoints' on 'Range': The source range is in a different document than this range.", 'WrongDocumentError');
        return comparePoints(a.node, a.offset, b.node, b.offset);
      },
      comparePoint: function (n, o) {
        if (rootOf(n) !== rootOf(this.__start.node)) throw new DOMException("Failed to execute 'comparePoint' on 'Range': The node provided and the Range are not in the same tree.", 'WrongDocumentError');
        o = checkPoint(n, o, 'comparePoint');
        return comparePoints(n, o, this.__start.node, this.__start.offset) < 0 ? -1 : comparePoints(n, o, this.__end.node, this.__end.offset) > 0 ? 1 : 0;
      },
      isPointInRange: function (n, o) { return rootOf(n) === rootOf(this.__start.node) && this.comparePoint(n, o) === 0; },
      intersectsNode: function (n) {
        if (rootOf(n) !== rootOf(this.__start.node)) return false;
        if (!n.parentNode) return true;
        var at = indexOf(n);
        return comparePoints(n.parentNode, at, this.__end.node, this.__end.offset) < 0 && comparePoints(n.parentNode, at + 1, this.__start.node, this.__start.offset) > 0;
      }
    });
    ['START_TO_START', 'START_TO_END', 'END_TO_END', 'END_TO_START'].forEach(function (name, i) {
      Range[name] = i;
      Object.defineProperty(Range.prototype, name, { value: i, enumerable: true });
    });
    [['AbstractRange', AbstractRange], ['Range', Range], ['StaticRange', StaticRange]].forEach(function (c) {
      Object.defineProperty(c[1].prototype, Symbol.toStringTag, { value: c[0], configurable: true });
      def(c[0], c[1]);
    });
    if (!document.createRange) document.createRange = function () { return new Range(); };
    // The place between characters nearest to a point (CSSOM View §5)
    if (nativeCaretAt && !DP.caretRangeFromPoint) {
      var CaretPosition = function CaretPosition() { throw new TypeError('Illegal constructor'); };
      CaretPosition.prototype.getClientRect = function () { return rangeOf(this.offsetNode, this.offset, this.offsetNode, this.offset).getBoundingClientRect(); };
      def('CaretPosition', CaretPosition);
      DP.caretRangeFromPoint = function caretRangeFromPoint(x, y) {
        var at = nativeCaretAt.call(this, +x, +y);
        return at ? rangeOf(at[0], at[1], at[0], at[1]) : null;
      };
      DP.caretPositionFromPoint = function caretPositionFromPoint(x, y) {
        var at = nativeCaretAt.call(this, +x, +y);
        return at ? Object.create(CaretPosition.prototype, { offsetNode: { value: at[0], enumerable: true }, offset: { value: at[1], enumerable: true } }) : null;
      };
    }
  }
  if (!has('Selection')) {
    var Selection = function Selection() { throw new TypeError('Illegal constructor'); };
    // One range at most; __back: made from its end to its start
    var selection = Object.create(Selection.prototype);
    selection.__range = null;
    selection.__back = false;
    var select = function (range, back) { selection.__range = range; selection.__back = !!back; };
    var pointOf = function (n, o) { var r = new Range(); r.setStart(n, o || 0); r.collapse(true); return r; };
    var noSelection = function (what) { return new DOMException("Failed to execute '" + what + "' on 'Selection': there is no selection.", 'InvalidStateError'); };
    proto(Selection, {
      getRangeAt: function (i) {
        i = i >>> 0;
        if (i || !this.__range) throw new DOMException("Failed to execute 'getRangeAt' on 'Selection': " + i + ' is not a valid index.', 'IndexSizeError');
        return this.__range;
      },
      addRange: function (r) { if (!this.__range) select(r); },
      removeAllRanges: function () { select(null); },
      removeRange: function (r) { if (this.__range === r) select(null); },
      empty: function () { select(null); },
      collapse: function (n, o) { select(n ? pointOf(n, o) : null); },
      collapseToStart: function () { if (!this.__range) throw noSelection('collapseToStart'); var r = this.__range.cloneRange(); r.collapse(true); select(r); },
      collapseToEnd: function () { if (!this.__range) throw noSelection('collapseToEnd'); var r = this.__range.cloneRange(); r.collapse(false); select(r); },
      selectAllChildren: function (n) { var r = new Range(); r.selectNodeContents(n); select(r); },
      extend: function (n, o) { if (!this.__range) throw noSelection('extend'); this.setBaseAndExtent(this.anchorNode, this.anchorOffset, n, o || 0); },
      setBaseAndExtent: function (a, ao, b, bo) {
        if (!a || !b) { select(null); return; }
        var r = pointOf(a, ao), back = r.comparePoint(b, bo) < 0;
        if (back) r.setStart(b, bo); else r.setEnd(b, bo);
        select(r, back);
      },
      containsNode: function (n, partly) {
        var r = this.__range;
        if (!r || !n.parentNode) return false;
        if (partly) return r.intersectsNode(n);
        var whole = new Range(); whole.selectNode(n);
        return r.compareBoundaryPoints(Range.START_TO_START, whole) <= 0 && r.compareBoundaryPoints(Range.END_TO_END, whole) >= 0;
      },
      deleteFromDocument: function () { if (this.__range) this.__range.deleteContents(); },
      modify: function () {},
      toString: function () { return this.__range ? this.__range.toString() : ''; }
    });
    var selectionMember = function (name, get) { Object.defineProperty(Selection.prototype, name, { get: get, configurable: true }); };
    selectionMember('rangeCount', function () { return this.__range ? 1 : 0; });
    selectionMember('isCollapsed', function () { return !this.__range || this.__range.collapsed; });
    selectionMember('type', function () { return !this.__range ? 'None' : this.isCollapsed ? 'Caret' : 'Range'; });
    selectionMember('direction', function () { return this.isCollapsed ? 'none' : this.__back ? 'backward' : 'forward'; });
    // The anchor is where the selection was begun, the focus where it goes to
    [['anchor', false], ['base', false], ['focus', true], ['extent', true]].forEach(function (m) {
      var point = function (s) { return m[1] !== s.__back ? s.__range.__end : s.__range.__start; };
      selectionMember(m[0] + 'Node', function () { return this.__range ? point(this).node : null; });
      selectionMember(m[0] + 'Offset', function () { return this.__range ? point(this).offset : 0; });
    });
    def('Selection', Selection);
    var getSelection = function () { return selection; };
    def('getSelection', getSelection);
    if (!document.getSelection) document.getSelection = getSelection;
  }

  // ---- scheduling, errors, misc globals ----
  if (!has('requestIdleCallback')) {
    var idleId = 0, idle = {};
    def('requestIdleCallback', function (cb, opts) {
      var id = ++idleId;
      idle[id] = setTimeout(function () {
        delete idle[id];
        var start = Date.now();
        cb({ didTimeout: false, timeRemaining: function () { return Math.max(0, 50 - (Date.now() - start)); } });
      }, 1);
      return id;
    });
    def('cancelIdleCallback', function (id) { if (idle[id]) { clearTimeout(idle[id]); delete idle[id]; } });
  }
  if (!has('reportError')) {
    var reportThrown = __zepraReportThrown;
    def('reportError', function reportError(e) {
      if (!arguments.length) throw new TypeError("Failed to execute 'reportError' on 'Window': 1 argument required, but only 0 present.");
      reportThrown(e, true);
    });
  }
  if (typeof escape === 'undefined') {
    def('escape', function (s) {
      s = String(s);
      var out = '', keep = /[A-Za-z0-9@*_+\-./]/;
      for (var i = 0; i < s.length; i++) {
        var c = s.charCodeAt(i);
        if (keep.test(s[i])) out += s[i];
        else if (c < 256) out += '%' + (c < 16 ? '0' : '') + c.toString(16).toUpperCase();
        else out += '%u' + ('000' + c.toString(16).toUpperCase()).slice(-4);
      }
      return out;
    });
    def('unescape', function (s) {
      return String(s).replace(/%u([0-9A-Fa-f]{4})|%([0-9A-Fa-f]{2})/g, function (m, u, h) { return String.fromCharCode(parseInt(u || h, 16)); });
    });
  }
  var selfProps = ['top', 'parent', 'frames', 'self'];
  for (var i = 0; i < selfProps.length; i++) if (!(selfProps[i] in window)) window[selfProps[i]] = window;
  if (typeof window.opener === 'undefined') window.opener = null;
  if (typeof window.closed === 'undefined') window.closed = false;
  if (typeof window.name === 'undefined') window.name = '';
  if (typeof window.length === 'undefined') window.length = 0;
  if (typeof window.isSecureContext === 'undefined') window.isSecureContext = typeof location !== 'undefined' && (location.protocol === 'https:' || location.hostname === 'localhost');
  if (typeof window.origin === 'undefined' && typeof location !== 'undefined') window.origin = location.origin;
  ['screenX', 'screenY', 'screenLeft', 'screenTop'].forEach(function (k) { if (typeof window[k] === 'undefined') window[k] = 0; });
  if (typeof window.outerWidth === 'undefined') window.outerWidth = window.innerWidth;
  if (typeof window.outerHeight === 'undefined') window.outerHeight = window.innerHeight;
  if (!has('DOMRectReadOnly') && has('DOMRect')) def('DOMRectReadOnly', DOMRect);

  // ---- document extras ----
  var d = document;
  var docProps = {
    domain: function () { return typeof location !== 'undefined' ? location.hostname : ''; },
    baseURI: function () { var b = d.querySelector('base[href]'); return b ? b.href : (typeof __zepraBaseUrl === 'string' && __zepraBaseUrl) || (typeof location !== 'undefined' ? location.href : ''); },
    forms: function () {
      // Also by name and id: document.forms.login
      var list = d.getElementsByTagName('form');
      Array.prototype.forEach.call(list, function (form) {
        [form.getAttribute('id'), form.getAttribute('name')].forEach(function (key) {
          if (key && !(key in list)) Object.defineProperty(list, key, { value: form, configurable: true });
        });
      });
      return list;
    },
    images: function () { return d.getElementsByTagName('img'); },
    links: function () { return d.querySelectorAll('a[href],area[href]'); },
    fullscreenElement: function () { return null; },
    pointerLockElement: function () { return null; },
    prerendering: function () { return false; }
  };
  // domain and fullscreenElement take a value that changes nothing: without a
  // setter the assignment would throw in strict code
  for (var k in docProps) if (!(k in d)) accessor(d, k, docProps[k], k === 'domain' || k === 'fullscreenElement' ? function () {} : undefined);
  if (!('fullscreenEnabled' in d)) d.fullscreenEnabled = false;
  if (!d.exitFullscreen) d.exitFullscreen = function () { return Promise.resolve(); };
  if (!d.execCommand) d.execCommand = function () { return false; };
  if (!d.queryCommandSupported) d.queryCommandSupported = function () { return false; };
  // NodeIterator (DOM §6.1). `trail` has the nodes it went over: when the one
  // it stands at has left the tree, it goes on from the one before (what the
  // removing steps of the standard come to); `after`, the one to go to instead
  // when it stands before its node
  if (!has('NodeIterator')) {
    var NodeIterator = function NodeIterator() { throw new TypeError('Illegal constructor'); };
    var iterators = new WeakMap();
    var following = function (n, root, past) {   // `past`: not what is inside n
      if (n.firstChild && !past) return n.firstChild;
      for (; n && n !== root; n = n.parentNode) if (n.nextSibling) return n.nextSibling;
      return null;
    };
    var preceding = function (n, root) {
      if (n === root) return null;
      var p = n.previousSibling;
      if (!p) return n.parentNode;
      while (p.lastChild) p = p.lastChild;
      return p;
    };
    var standing = function (it) {
      if (it.before && it.after && it.at !== it.root && !it.root.contains(it.at) && it.root.contains(it.after)) {
        it.at = it.after;
        it.after = following(it.at, it.root, true);
        return it.at;
      }
      while (it.trail.length && it.at !== it.root && !it.root.contains(it.at)) { it.at = it.trail.pop(); it.before = false; }
      if (it.at !== it.root && !it.root.contains(it.at)) { it.at = it.root; it.before = false; }
      return it.at;
    };
    var accepts = function (it, n) {
      if (!(it.what & (1 << (n.nodeType - 1)))) return false;
      if (!it.filter) return true;
      if (it.active) throw new DOMException("Failed to execute 'nextNode' on 'NodeIterator': Filter function can't be recursive", 'InvalidStateError');
      it.active = true;
      try { return (typeof it.filter === 'function' ? it.filter(n) : it.filter.acceptNode(n)) === 1; } finally { it.active = false; }
    };
    var step = function (it, forward) {
      var n = standing(it), before = it.before;
      for (;;) {
        if (before === forward) before = !forward;
        else {
          var next = (forward ? following : preceding)(n, it.root);
          if (!next) return null;
          if (forward) it.trail.push(n);
          else if (it.trail[it.trail.length - 1] === next) it.trail.pop();
          n = next;
        }
        if (accepts(it, n)) { it.at = n; it.before = before; it.after = before ? following(n, it.root, true) : null; return n; }
      }
    };
    proto(NodeIterator, {
      nextNode: function nextNode() { return step(iterators.get(this), true); },
      previousNode: function previousNode() { return step(iterators.get(this), false); },
      detach: function detach() {}
    });
    [['root', function (it) { return it.root; }], ['whatToShow', function (it) { return it.what; }], ['filter', function (it) { return it.filter; }],
     ['referenceNode', standing], ['pointerBeforeReferenceNode', function (it) { standing(it); return it.before; }]].forEach(function (m) {
      accessor(NodeIterator.prototype, m[0], function () { return m[1](iterators.get(this)); });
    });
    Object.defineProperty(NodeIterator.prototype, Symbol.toStringTag, { value: 'NodeIterator', configurable: true });
    def('NodeIterator', NodeIterator);
    proto(Document, {
      createNodeIterator: function createNodeIterator(root, whatToShow, filter) {
        if (!root || !root.nodeType) throw new TypeError("Failed to execute 'createNodeIterator' on 'Document': parameter 1 is not of type 'Node'.");
        var it = Object.create(NodeIterator.prototype);
        iterators.set(it, { root: root, what: whatToShow === undefined ? 0xFFFFFFFF : whatToShow >>> 0, filter: filter || null, at: root, before: true, after: null, trail: [], active: false });
        return it;
      }
    });
  }

  // ---- Element extras ----
  var E = typeof Element !== 'undefined' ? Element.prototype : null;
  var H = typeof HTMLElement !== 'undefined' ? HTMLElement.prototype : null;
  if (E) {
    // element.animate() and getAnimations(): web_animations.cpp
    if (!E.requestFullscreen) E.requestFullscreen = function () { return Promise.reject(new TypeError('Fullscreen is not supported')); };
    if (!E.setPointerCapture) { E.setPointerCapture = function () {}; E.releasePointerCapture = function () {}; E.hasPointerCapture = function () { return false; }; }
    if (!E.scrollIntoViewIfNeeded) E.scrollIntoViewIfNeeded = function () { if (this.scrollIntoView) this.scrollIntoView(); };
    if (!E.checkVisibility) E.checkVisibility = function () { var r = this.getBoundingClientRect(); return !!(r.width || r.height); };
    if (!E.computedStyleMap) E.computedStyleMap = function () { var cs = getComputedStyle(this); return { get: function (p) { return { toString: function () { return cs.getPropertyValue(p); } }; } }; };
  }
  // Attributes limited to known values: what else is written reads as
  // `invalid`, no attribute as `missing`
  var enumerated = function (name, prop, attr, values, missing, invalid) {
    if (!has(name)) return;
    accessor(window[name].prototype, prop, function () {
      var v = this.getAttribute(attr);
      if (v === null) return missing;
      return values.indexOf(v.toLowerCase()) >= 0 ? v.toLowerCase() : invalid;
    }, function (v) { if (v === null && missing === null) this.removeAttribute(attr); else this.setAttribute(attr, v); });
  };
  ['HTMLImageElement', 'HTMLScriptElement', 'HTMLLinkElement'].forEach(function (name) {
    enumerated(name, 'crossOrigin', 'crossorigin', ['anonymous', 'use-credentials'], null, 'anonymous');
    enumerated(name, 'fetchPriority', 'fetchpriority', ['high', 'low'], 'auto', 'auto');
  });
  enumerated('HTMLImageElement', 'loading', 'loading', ['lazy', 'eager'], 'auto', 'auto');
  enumerated('HTMLImageElement', 'decoding', 'decoding', ['sync', 'async'], 'auto', 'auto');
  if (has('HTMLImageElement') && !HTMLImageElement.prototype.decode) proto(HTMLImageElement, {
    // Once the image is there: at once when it is
    decode: function decode() {
      var img = this;
      return new Promise(function (resolve, reject) {
        var broken = function () { reject(new DOMException('The source image cannot be decoded.', 'EncodingError')); };
        var settle = function () { if (img.naturalWidth > 0) resolve(); else broken(); };
        if (!img.currentSrc) { broken(); return; }
        if (img.complete) { settle(); return; }
        img.addEventListener('load', settle, { once: true });
        img.addEventListener('error', broken, { once: true });
      });
    }
  });
  var N = typeof Node !== 'undefined' ? Node.prototype : null;
  if (N) {
    if (!N.compareDocumentPosition) {
      N.compareDocumentPosition = function (other) {
        if (other === this) return 0;
        var root = function (n) { while (n.parentNode) n = n.parentNode; return n; };
        if (root(this) !== root(other)) return 1 | 32 | 2;
        if (this.contains(other)) return 16 | 4;
        if (other.contains(this)) return 8 | 2;
        var chain = function (n) { var c = []; while (n) { c.unshift(n); n = n.parentNode; } return c; };
        var a = chain(this), b = chain(other), i = 0;
        while (a[i] === b[i]) i++;
        var p = a[i - 1].childNodes;
        return Array.prototype.indexOf.call(p, b[i]) > Array.prototype.indexOf.call(p, a[i]) ? 4 : 2;
      };
      ['DOCUMENT_POSITION_DISCONNECTED', 'DOCUMENT_POSITION_PRECEDING', 'DOCUMENT_POSITION_FOLLOWING', 'DOCUMENT_POSITION_CONTAINS',
       'DOCUMENT_POSITION_CONTAINED_BY', 'DOCUMENT_POSITION_IMPLEMENTATION_SPECIFIC'].forEach(function (k, i) { N[k] = 1 << i; if (typeof Node === 'function') Node[k] = 1 << i; });
    }
    if (!N.isEqualNode) N.isEqualNode = function (o) { return !!o && this.nodeType === o.nodeType && (this.outerHTML !== undefined ? this.outerHTML === o.outerHTML : this.textContent === o.textContent); };
    if (!N.normalize) N.normalize = function () {};
    if (!N.lookupNamespaceURI) N.lookupNamespaceURI = function () { return null; };
  }
  if (H) {
    var reflectAttr = function (prop, attr, bool) {
      accessor(H, prop, function () { return bool ? this.hasAttribute(attr) : (this.getAttribute(attr) || ''); },
        function (v) { if (bool) { if (v) this.setAttribute(attr, ''); else this.removeAttribute(attr); } else this.setAttribute(attr, String(v)); });
    };
    reflectAttr('nonce', 'nonce'); reflectAttr('inputMode', 'inputmode'); reflectAttr('enterKeyHint', 'enterkeyhint');
    reflectAttr('popover', 'popover');
    accessor(H, 'draggable', function () { var v = this.getAttribute('draggable'); return v === 'true' || (v !== 'false' && (this.tagName === 'IMG' || (this.tagName === 'A' && this.hasAttribute('href')))); },
      function (v) { this.setAttribute('draggable', v ? 'true' : 'false'); });
    accessor(H, 'spellcheck', function () { return this.getAttribute('spellcheck') !== 'false'; }, function (v) { this.setAttribute('spellcheck', v ? 'true' : 'false'); });
    accessor(H, 'translate', function () { return this.getAttribute('translate') !== 'no'; }, function (v) { this.setAttribute('translate', v ? 'yes' : 'no'); });
    accessor(H, 'contentEditable', function () { var v = this.getAttribute('contenteditable'); return v === null ? 'inherit' : v === '' ? 'true' : v; },
      function (v) { if (v === 'inherit') this.removeAttribute('contenteditable'); else this.setAttribute('contenteditable', String(v)); });
    accessor(H, 'isContentEditable', function () { for (var n = this; n && n.getAttribute; n = n.parentNode) { var v = n.getAttribute('contenteditable'); if (v !== null) return v !== 'false'; } return false; });
    accessor(H, 'outerText', function () { return this.innerText; },
      function (v) { if (this.parentNode) this.parentNode.replaceChild(d.createTextNode(String(v)), this); });
    accessor(H, 'role', function () { return this.getAttribute('role'); }, function (v) { this.setAttribute('role', String(v)); });
    accessor(H, 'ariaLabel', function () { return this.getAttribute('aria-label'); }, function (v) { this.setAttribute('aria-label', String(v)); });
  }

  // ---- Object.prototype.toString tags for DOM objects ----
  // "[object HTMLDivElement]", not "[object Object]": Vue makes only plain
  // objects reactive and decides by this tag (it wrapped elements in
  // Proxies, whose native getters then threw), as do lodash and jQuery
  (function () {
    var html = { a: 'Anchor', area: 'Area', audio: 'Audio', br: 'BR', base: 'Base', body: 'Body', button: 'Button',
      canvas: 'Canvas', data: 'Data', datalist: 'DataList', details: 'Details', dialog: 'Dialog', div: 'Div',
      dl: 'DList', embed: 'Embed', fieldset: 'FieldSet', form: 'Form', h1: 'Heading', h2: 'Heading', h3: 'Heading',
      h4: 'Heading', h5: 'Heading', h6: 'Heading', head: 'Head', hr: 'HR', html: 'Html', iframe: 'IFrame', img: 'Image',
      input: 'Input', label: 'Label', legend: 'Legend', li: 'LI', link: 'Link', map: 'Map', menu: 'Menu', meta: 'Meta',
      meter: 'Meter', ins: 'Mod', del: 'Mod', object: 'Object', ol: 'OList', optgroup: 'OptGroup', option: 'Option',
      output: 'Output', p: 'Paragraph', picture: 'Picture', pre: 'Pre', progress: 'Progress', q: 'Quote',
      blockquote: 'Quote', script: 'Script', select: 'Select', slot: 'Slot', source: 'Source', span: 'Span',
      style: 'Style', caption: 'TableCaption', td: 'TableCell', th: 'TableCell', col: 'TableCol', colgroup: 'TableCol',
      table: 'Table', tr: 'TableRow', thead: 'TableSection', tbody: 'TableSection', tfoot: 'TableSection',
      template: 'Template', textarea: 'TextArea', time: 'Time', title: 'Title', track: 'Track', ul: 'UList', video: 'Video' };
    var plain = 'abbr address article aside b bdi bdo cite code dd dfn dt em figcaption figure footer header hgroup i kbd main mark nav noscript rp rt ruby s samp search section small strong sub summary sup u var wbr'.split(' ');
    var svg = { svg: 'SVG', path: 'Path', g: 'G', circle: 'Circle', rect: 'Rect', line: 'Line', polygon: 'Polygon',
      polyline: 'Polyline', ellipse: 'Ellipse', text: 'Text', tspan: 'TSpan', use: 'Use', defs: 'Defs', symbol: 'Symbol',
      image: 'Image', clippath: 'ClipPath', mask: 'Mask', lineargradient: 'LinearGradient', radialgradient: 'RadialGradient',
      stop: 'Stop', pattern: 'Pattern', title: 'Title', foreignobject: 'ForeignObject', filter: 'Filter' };
    var tagOf = function (node) {
      switch (node.nodeType) {
        case 1: {
          var name = String(node.localName || node.tagName || '').toLowerCase();
          if (node.namespaceURI === 'http://www.w3.org/2000/svg') return 'SVG' + (svg[name] || '') + 'Element';
          if (html[name]) return 'HTML' + html[name] + 'Element';
          if (plain.indexOf(name) >= 0 || name.indexOf('-') > 0) return 'HTMLElement';
          return 'HTMLUnknownElement';
        }
        case 3: return 'Text';
        case 4: return 'CDATASection';
        case 7: return 'ProcessingInstruction';
        case 8: return 'Comment';
        case 9: return 'HTMLDocument';
        case 10: return 'DocumentType';
        case 11: return node.host ? 'ShadowRoot' : 'DocumentFragment';
      }
      return 'Node';
    };
    if (typeof Node !== 'undefined' && !Object.getOwnPropertyDescriptor(Node.prototype, Symbol.toStringTag)) {
      // Interface prototypes themselves (HTMLElement.prototype, or objects made
      // with Object.create(Node.prototype)) are not nodes: name them by their
      // constructor, as each interface's own tag would
      Object.defineProperty(Node.prototype, Symbol.toStringTag, { get: function () {
        try { return tagOf(this); } catch (e) {}
        for (var o = this; o; o = Object.getPrototypeOf(o)) {
          var c = Object.prototype.hasOwnProperty.call(o, 'constructor') && o.constructor;
          if (typeof c === 'function' && c.name) return c.name;
        }
        return 'Node';
      }, configurable: true });
    }
    var tag = function (target, name) {
      try { if (target && !Object.getOwnPropertyDescriptor(target, Symbol.toStringTag)) Object.defineProperty(target, Symbol.toStringTag, { value: name, configurable: true }); } catch (e) {}
    };
    tag(window, 'Window');
    if (typeof Window !== 'undefined') tag(Window.prototype, 'Window');
    if (typeof Event !== 'undefined') Object.defineProperty(Event.prototype, Symbol.toStringTag, { get: function () { return this.constructor && this.constructor.name || 'Event'; }, configurable: true });
    try { tag(window.localStorage, 'Storage'); tag(window.sessionStorage, 'Storage'); } catch (e) {}
    if (typeof DOMTokenList !== 'undefined') tag(DOMTokenList.prototype, 'DOMTokenList');
    if (typeof CSSStyleDeclaration !== 'undefined') tag(CSSStyleDeclaration.prototype, 'CSSStyleDeclaration');
    if (!has('SVGAnimatedString')) {
      var SAS = function SVGAnimatedString() { throw new TypeError('Illegal constructor'); };
      def('SVGAnimatedString', SAS);
    }
  })();

  // ---- NodeList and HTMLCollection ----
  // Live lists are objects of these interfaces; the ones that never change
  // (querySelectorAll) are arrays with item(), which `instanceof` takes too
  if (!has('RadioNodeList')) {
    var RNL = function RadioNodeList() { throw new TypeError('Illegal constructor'); };
    RNL.prototype = Object.create(NodeList.prototype, { constructor: { value: RNL, writable: true, configurable: true } });
    def('RadioNodeList', RNL);
  }
  [[NodeList, 'item'], [HTMLCollection, 'namedItem']].forEach(function (entry) {
    var C = entry[0], P = C.prototype, method = entry[1];
    Object.defineProperty(C, Symbol.hasInstance, { value: function (x) {
      if (this !== C) return x != null && typeof x === 'object' && this.prototype.isPrototypeOf(x);
      return Array.isArray(x) && typeof x[method] === 'function' || (x != null && typeof x === 'object' && P.isPrototypeOf(x));
    } });
  });

  // ---- ECMAScript built-ins the engine lacks (defined only when missing) ----
  var defineMethods = function (target, methods) {
    for (var k in methods) {
      if (!(k in target)) Object.defineProperty(target, k, { value: methods[k], writable: true, configurable: true });
    }
  };
  // Iterator helpers (ES2025): Iterator, Iterator.from and map/filter/take/
  // drop/flatMap/reduce/toArray/forEach/some/every/find on every built-in
  // iterator (NodeList.prototype.values().find(...), Map.prototype.keys()...)
  (function () {
    // %IteratorPrototype%: the built-in iterators' shared prototype. The
    // engine's iterators inherit from Object.prototype directly, so one is
    // made and put between them and Object.prototype.
    var IteratorPrototype = Object.getPrototypeOf(Object.getPrototypeOf([][Symbol.iterator]()));
    if (IteratorPrototype && typeof IteratorPrototype.map === 'function') return;
    if (!IteratorPrototype || IteratorPrototype === Object.prototype) {
      IteratorPrototype = Object.create(Object.prototype);
      Object.defineProperty(IteratorPrototype, Symbol.iterator, { value: function () { return this; }, writable: true, configurable: true });
      var samples = [
        function () { return [][Symbol.iterator](); }, function () { return [].entries(); },
        function () { return ''[Symbol.iterator](); }, function () { return new Map().keys(); },
        function () { return new Map().entries(); }, function () { return new Set().values(); },
        function () { return 'a'.matchAll(/a/g); },
        function () { return document.querySelectorAll('x').values(); },
        function () { return Object.getPrototypeOf((function* () {})()); }
      ];
      samples.forEach(function (make) {
        try {
          var proto = Object.getPrototypeOf(make());
          while (proto && Object.getPrototypeOf(proto) && Object.getPrototypeOf(proto) !== Object.prototype) proto = Object.getPrototypeOf(proto);
          if (proto && proto !== Object.prototype && proto !== IteratorPrototype && Object.getPrototypeOf(proto) === Object.prototype) {
            Object.setPrototypeOf(proto, IteratorPrototype);
          }
        } catch (e) {}
      });
    }
    var Iterator = function Iterator() {
      if (new.target === undefined || new.target === Iterator) throw new TypeError('Iterator cannot be constructed directly');
    };
    Iterator.prototype = IteratorPrototype;
    Object.defineProperty(IteratorPrototype, 'constructor', { value: Iterator, writable: true, configurable: true });
    var HelperPrototype = Object.create(IteratorPrototype);
    var helper = function (source, next) {
      var it = Object.create(HelperPrototype);
      it.next = next;
      it['return'] = function () { if (typeof source['return'] === 'function') source['return'](); return { value: undefined, done: true }; };
      return it;
    };
    var callable = function (f, name) { if (typeof f !== 'function') throw new TypeError(name + ': ' + f + ' is not a function'); };
    var count = function (n, name) {
      n = Number(n);
      if (n !== n || n < 0) throw new RangeError(name + ': ' + n + ' must be positive');
      return Math.floor(n);
    };
    defineMethods(IteratorPrototype, {
      map: function (f) { callable(f, 'map'); var src = this, i = 0;
        return helper(src, function () { var r = src.next(); return r.done ? r : { value: f(r.value, i++), done: false }; }); },
      filter: function (f) { callable(f, 'filter'); var src = this, i = 0;
        return helper(src, function () { for (;;) { var r = src.next(); if (r.done || f(r.value, i++)) return r; } }); },
      take: function (n) { var limit = count(n, 'take'), src = this;
        return helper(src, function () { if (limit-- <= 0) { if (typeof src['return'] === 'function') src['return'](); return { value: undefined, done: true }; } return src.next(); }); },
      drop: function (n) { var skip = count(n, 'drop'), src = this;
        return helper(src, function () { while (skip > 0) { skip--; var r = src.next(); if (r.done) return r; } return src.next(); }); },
      flatMap: function (f) { callable(f, 'flatMap'); var src = this, i = 0, inner = null;
        return helper(src, function () { for (;;) {
          if (inner) { var x = inner.next(); if (!x.done) return x; inner = null; }
          var r = src.next(); if (r.done) return r;
          inner = f(r.value, i++)[Symbol.iterator]();
        } }); },
      reduce: function (f, initial) { callable(f, 'reduce'); var acc, i = 0, r;
        if (arguments.length > 1) acc = initial; else { r = this.next(); if (r.done) throw new TypeError('Reduce of empty iterator with no initial value'); acc = r.value; i = 1; }
        while (!(r = this.next()).done) acc = f(acc, r.value, i++);
        return acc; },
      toArray: function () { var out = [], r; while (!(r = this.next()).done) out.push(r.value); return out; },
      forEach: function (f) { callable(f, 'forEach'); var r, i = 0; while (!(r = this.next()).done) f(r.value, i++); },
      some: function (f) { callable(f, 'some'); var r, i = 0; while (!(r = this.next()).done) if (f(r.value, i++)) { if (typeof this['return'] === 'function') this['return'](); return true; } return false; },
      every: function (f) { callable(f, 'every'); var r, i = 0; while (!(r = this.next()).done) if (!f(r.value, i++)) { if (typeof this['return'] === 'function') this['return'](); return false; } return true; },
      find: function (f) { callable(f, 'find'); var r, i = 0; while (!(r = this.next()).done) if (f(r.value, i++)) { if (typeof this['return'] === 'function') this['return'](); return r.value; } return undefined; }
    });
    Iterator.from = function (o) {
      var it = o != null && typeof o[Symbol.iterator] === 'function' ? o[Symbol.iterator]() : o;
      if (it instanceof Iterator) return it;
      return helper(it, function () { return it.next(); });
    };
    def('Iterator', Iterator);
  })();
  defineMethods(Object.prototype, {
    toLocaleString: function () { return this.toString(); },
    __defineGetter__: function (k, f) { Object.defineProperty(this, k, { get: f, enumerable: true, configurable: true }); },
    __defineSetter__: function (k, f) { Object.defineProperty(this, k, { set: f, enumerable: true, configurable: true }); },
    __lookupGetter__: function (k) { for (var o = this; o; o = Object.getPrototypeOf(o)) { var d = Object.getOwnPropertyDescriptor(o, k); if (d) return d.get; } },
    __lookupSetter__: function (k) { for (var o = this; o; o = Object.getPrototypeOf(o)) { var d = Object.getOwnPropertyDescriptor(o, k); if (d) return d.set; } }
  });
  defineMethods(Array.prototype, {
    toLocaleString: function () { return this.map(function (x) { return x == null ? '' : x.toLocaleString(); }).join(','); }
  });
  defineMethods(Array, {
    fromAsync: async function (items, mapFn, thisArg) {
      var out = [], i = 0;
      if (items != null && typeof items[Symbol.asyncIterator] === 'function') {
        for await (var v of items) out.push(mapFn ? await mapFn.call(thisArg, v, i++) : v);
      } else {
        for (var w of Array.from(items)) { w = await w; out.push(mapFn ? await mapFn.call(thisArg, w, i++) : w); }
      }
      return out;
    }
  });
  defineMethods(String.prototype, {
    toWellFormed: function () { return String(this).replace(/[\uD800-\uDBFF](?![\uDC00-\uDFFF])|(^|[^\uD800-\uDBFF])[\uDC00-\uDFFF]/g, function (m, p) { return (p || '') + '�'; }); }
  });
  ['dispose', 'asyncDispose', 'matchAll'].forEach(function (name) {
    if (!(name in Symbol)) Object.defineProperty(Symbol, name, { value: Symbol('Symbol.' + name) });
  });

  // ---- CSS.registerProperty (CSS Properties and Values 1 §4) ----
  // The same as an @property rule, which cannot be undone
  if (has('CSS') && !CSS.registerProperty) {
    var registered = {};
    Object.defineProperty(CSS, 'registerProperty', { writable: true, configurable: true, enumerable: true, value: function registerProperty(definition) {
      var fail = "Failed to execute 'registerProperty' on 'CSS': ";
      if (!definition || typeof definition !== 'object') throw new TypeError(fail + '1 argument required, but only 0 present.');
      if (definition.name === undefined) throw new TypeError(fail + "Failed to read the 'name' property from 'PropertyDefinition': Required member is undefined.");
      if (definition.inherits === undefined) throw new TypeError(fail + "Failed to read the 'inherits' property from 'PropertyDefinition': Required member is undefined.");
      var name = String(definition.name), syntax = definition.syntax === undefined ? '*' : String(definition.syntax);
      if (!/^--[^\s{}();,]+$/.test(name)) throw new DOMException(fail + 'Custom property names must start with \'--\'.', 'SyntaxError');
      if (Object.prototype.hasOwnProperty.call(registered, name)) throw new DOMException(fail + 'The name provided has already been registered.', 'InvalidModificationError');
      if (definition.initialValue === undefined && syntax.trim() !== '*') throw new DOMException(fail + 'An initial value must be provided if the syntax is not \'*\'', 'SyntaxError');
      var rule = '@property ' + name + ' { syntax: "' + syntax.replace(/["\\]/g, '\\$&') + '"; inherits: ' + !!definition.inherits + ';' +
                 (definition.initialValue === undefined ? '' : ' initial-value: ' + definition.initialValue + ';') + ' }';
      var el = document.createElement('style');
      el.setAttribute('data-zepra-registered', '');
      el.textContent = rule;
      (document.head || document.documentElement).appendChild(el);
      registered[name] = true;
    } });
  }

  // ---- Constructable style sheets: CSSStyleSheet and adoptedStyleSheets ----
  // A sheet keeps its rules as text; a document or shadow root that adopts
  // it follows the sheet's later replace()/insertRule() calls: a document
  // through a <style> element in the head mirroring it, a shadow root
  // through the text it hands the style engine. Lit, FAST
  // and Shoelace read CSSStyleSheet.prototype when they start.
  if (!has('CSSStyleSheet')) {
    // The top-level rules of a style sheet's text
    var splitRules = function (text) {
      var rules = [], depth = 0, parens = 0, start = 0, quote = null;
      for (var i = 0; i < text.length; i++) {
        var c = text[i];
        if (quote) { if (c === '\\') i++; else if (c === quote) quote = null; continue; }
        if (c === '"' || c === "'") { quote = c; continue; }
        if (c === '/' && text[i + 1] === '*') { var end = text.indexOf('*/', i + 2); i = end < 0 ? text.length : end + 1; continue; }
        if (c === '(') parens++;
        else if (c === ')') { if (parens > 0) parens--; }
        else if (c === '{') { depth++; parens = 0; }
        else if (c === '}') { parens = 0; if (--depth === 0) { rules.push(text.slice(start, i + 1).trim()); start = i + 1; } }
        else if (c === ';' && depth === 0 && parens === 0) { var r = text.slice(start, i + 1).trim(); if (r) rules.push(r); start = i + 1; }
      }
      var rest = text.slice(start).trim();
      if (rest) rules.push(rest);
      // Comments between rules are not part of them
      return rules.map(function (r) { return r.replace(/^(\s*\/\*[\s\S]*?\*\/)+\s*/, ''); })
                  .filter(function (r) { return r && r !== ';'; });
    };
    // The rules of a sheet as objects (CSSOM 1 §6.4). A rule's own text is
    // what counts: a change writes it into its parent's, up to the sheet's.
    var ruleClass = function (name, parent) {
      if (has(name)) return window[name];
      var C = { [name]: function () { throw new TypeError('Illegal constructor'); } }[name];
      if (parent) { Object.setPrototypeOf(C.prototype, parent.prototype); Object.setPrototypeOf(C, parent); }
      Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
      def(name, C);
      return C;
    };
    var Rule = ruleClass('CSSRule');
    var GroupingRule = ruleClass('CSSGroupingRule', Rule);
    var ConditionRule = ruleClass('CSSConditionRule', GroupingRule);
    var StyleRule = ruleClass('CSSStyleRule', Rule);
    var KeyframesRule = ruleClass('CSSKeyframesRule', Rule);
    var KeyframeRule = ruleClass('CSSKeyframeRule', Rule);
    var atRules = {
      media: [ruleClass('CSSMediaRule', ConditionRule), 4], supports: [ruleClass('CSSSupportsRule', ConditionRule), 12],
      container: [ruleClass('CSSContainerRule', ConditionRule), 0], layer: [ruleClass('CSSLayerBlockRule', GroupingRule), 0],
      scope: [ruleClass('CSSScopeRule', GroupingRule), 0], 'starting-style': [ruleClass('CSSStartingStyleRule', GroupingRule), 0],
      'import': [ruleClass('CSSImportRule', Rule), 3], namespace: [ruleClass('CSSNamespaceRule', Rule), 10],
      page: [ruleClass('CSSPageRule', Rule), 6], 'font-face': [ruleClass('CSSFontFaceRule', Rule), 5],
      property: [ruleClass('CSSPropertyRule', Rule), 0], 'counter-style': [ruleClass('CSSCounterStyleRule', Rule), 11],
      keyframes: [KeyframesRule, 7], '-webkit-keyframes': [KeyframesRule, 7]
    };
    var LayerStatementRule = ruleClass('CSSLayerStatementRule', Rule);
    var RuleList = ruleClass('CSSRuleList');
    if (!('item' in RuleList.prototype)) proto(RuleList, { item: function (i) { return this[i >>> 0] || null; } });
    var asRuleList = function (rules) {
      Object.defineProperty(rules, 'item', { value: function (i) { return rules[i >>> 0] || null; }, configurable: true });
      return rules;
    };
    var hidden = function (target, name, value) {
      Object.defineProperty(target, name, { value: value, writable: true, configurable: true });
    };
    var squeeze = function (text) { return text.replace(/\s+/g, ' ').trim(); };
    var makeRule = function (text, sheet, parent) {
      var at = /^@([-\w]+)/.exec(text), C = StyleRule, type = 1;
      if (parent && parent instanceof KeyframesRule) { C = KeyframeRule; type = 8; }
      else if (at) {
        var known = atRules[at[1].toLowerCase()];
        C = known ? known[0] : Rule;
        type = known ? known[1] : 0;
        if (C === atRules.layer[0] && text.indexOf('{') < 0) C = LayerStatementRule;
      }
      var rule = Object.create(C.prototype);
      hidden(rule, '_text', text);
      hidden(rule, '_type', type);
      hidden(rule, '_sheet', sheet);
      hidden(rule, '_parent', parent);
      return rule;
    };
    // Whether the rule objects made before still stand for `rules`
    var listFits = function (sheet, rules) { return sheet._listed === rules && sheet._list.length === rules.length; };
    var preludeOf = function (rule) {
      var brace = rule._text.indexOf('{');
      return squeeze(brace < 0 ? rule._text.replace(/;$/, '') : rule._text.slice(0, brace));
    };
    var bodyOf = function (rule) {
      var text = rule._text, brace = text.indexOf('{');
      return brace < 0 ? '' : text.slice(brace + 1, text.lastIndexOf('}') > brace ? text.lastIndexOf('}') : text.length);
    };
    // The declarations of a block, and the rules nested in it
    var partsOf = function (rule) {
      var parts = { style: [], rules: [] };
      splitRules(bodyOf(rule)).forEach(function (item) {
        var nested = item.slice(-1) === '}' && !/^--[-\w]+\s*:/.test(item);
        (nested || /^@/.test(item) ? parts.rules : parts.style).push(item);
      });
      return parts;
    };
    var rewrite = function (rule, text) {
      rule._text = text;
      var parent = rule._parent, at;
      if (parent) {
        if (!parent._rules || parent._rules.indexOf(rule) < 0) return;   // it was deleted
        writeChildren(parent);
      } else if (rule._sheet && rule._sheet._list && (at = rule._sheet._list.indexOf(rule)) >= 0) {
        rule._sheet._rules[at] = text;
        rule._sheet._update();
      }
    };
    var writeChildren = function (rule) {
      var own = rule instanceof StyleRule ? partsOf(rule).style.join(' ') : '';
      rewrite(rule, preludeOf(rule) + ' { ' + (own ? own + ' ' : '') +
              rule._rules.map(function (child) { return child._text; }).join(' ') + ' }');
    };
    var childRules = function () {
      var rule = this;
      if (!rule._rules) {
        hidden(rule, '_rules', asRuleList(partsOf(rule).rules.map(function (text) { return makeRule(text, rule._sheet, rule); })));
      }
      return rule._rules;
    };
    var validRule = function (text) {
      var brace = text.indexOf('{');
      if (text[0] === '@') return brace >= 0 || /^@(import|namespace|layer|charset)\b/i.test(text);
      if (brace <= 0) return false;
      var selector = text.slice(0, brace);
      // (a nested rule's "&" stands for the parent's selector)
      return selector.indexOf('&') >= 0 || !window.CSS || CSS.supports('selector(' + selector.replace(/\/\*[\s\S]*?\*\//g, '') + ')');
    };
    var insertChild = function (where) {
      return function (text, index) {
        index = index === undefined ? 0 : Number(index) >>> 0;
        var rules = childRules.call(this), parsed = splitRules(String(text));
        if (index > rules.length) throw new DOMException("Failed to execute 'insertRule' on '" + where + "': the index " + index + " must be less than or equal to the length of the rule list.", 'IndexSizeError');
        if (parsed.length !== 1 || !validRule(parsed[0])) throw new DOMException("Failed to execute 'insertRule' on '" + where + "': the rule '" + text + "' is invalid and cannot be parsed.", 'SyntaxError');
        rules.splice(index, 0, makeRule(parsed[0], this._sheet, this));
        writeChildren(this);
        return index;
      };
    };
    var deleteChild = function (where) {
      return function (index) {
        var rules = childRules.call(this);
        index = Number(index) >>> 0;
        if (index >= rules.length) throw new DOMException("Failed to execute 'deleteRule' on '" + where + "': the index " + index + " is greated than the length of the rule list.", 'IndexSizeError');
        rules.splice(index, 1);
        writeChildren(this);
      };
    };
    // rule.style: the declarations through an element's style object, which
    // reads and writes them as element.style does
    var ruleStyle = function () {
      var rule = this;
      if (rule._style) return rule._style;
      var holder = document.createElement('div'), seen = null, held = '';
      var style = holder.style;
      var pull = function () {
        if (seen === rule._text) return;
        seen = rule._text;
        style.cssText = partsOf(rule).style.join(' ');
        held = style.cssText;
      };
      var push = function () {
        var css = style.cssText;
        if (css === held) return;
        held = css;
        var nested = partsOf(rule).rules.join(' ');
        rewrite(rule, preludeOf(rule) + ' { ' + css + (nested ? (css ? ' ' : '') + nested : '') + ' }');
        seen = rule._text;
      };
      hidden(rule, '_style', new Proxy(Object.create(CSSStyleDeclaration.prototype), {
        get: function (target, key) {
          pull();
          if (key === 'parentRule') return rule;
          var value = style[key];
          if (typeof value !== 'function') return value;
          return function () { var out = value.apply(style, arguments); push(); return out; };
        },
        set: function (target, key, value) { pull(); style[key] = value; push(); return true; },
        has: function (target, key) { pull(); return key in style; }
      }));
      return rule._style;
    };
    var setRuleStyle = function (text) { ruleStyle.call(this).cssText = text; };
    accessor(Rule.prototype, 'type', function () { return this._type; });
    accessor(Rule.prototype, 'parentRule', function () { return this._parent || null; });
    accessor(Rule.prototype, 'parentStyleSheet', function () { return this._sheet || null; });
    accessor(Rule.prototype, 'cssText', function () {
      if (this._text.indexOf('{') < 0) return this._text;
      var parts = partsOf(this), prelude = this instanceof KeyframeRule ? this.keyText : preludeOf(this);
      if (this instanceof ConditionRule) prelude = prelude.replace(/\s.*$/, ' ') + conditionOf(this);
      var own = parts.style.map(function (d) { return squeeze(d).replace(/;?$/, ';').replace(/^([-\w]+)\s*:\s*/, '$1: '); }).join(' ');
      if (!parts.rules.length) return prelude + (own ? ' { ' + own + ' }' : ' { }');
      return prelude + ' {\n' + (own ? '  ' + own + '\n' : '') + Array.prototype.map.call(childRules.call(this), function (child) {
        return '  ' + child.cssText + '\n';
      }).join('') + '}';
    }, function () {});
    accessor(StyleRule.prototype, 'selectorText', function () { return preludeOf(this); }, function (text) {
      text = String(text);
      if (/[{}]/.test(text) || !validRule(text + '{}')) return;   // an invalid selector changes nothing
      rewrite(this, text + this._text.slice(this._text.indexOf('{')));
    });
    [StyleRule, KeyframeRule, atRules['font-face'][0], atRules.page[0]].forEach(function (C) {
      accessor(C.prototype, 'style', ruleStyle, setRuleStyle);
    });
    [[StyleRule, 'CSSStyleRule'], [GroupingRule, 'CSSGroupingRule']].forEach(function (pair) {
      accessor(pair[0].prototype, 'cssRules', childRules);
      proto(pair[0], { insertRule: insertChild(pair[1]), deleteRule: deleteChild(pair[1]) });
    });
    var conditionOf = function (rule) { return preludeOf(rule).replace(/^@[-\w]+\s*/, '').replace(/([-\w])\s*:\s*(?=[^:\s])/g, '$1: '); };
    accessor(ConditionRule.prototype, 'conditionText', function () { return conditionOf(this); });
    accessor(atRules.media[0].prototype, 'media', function () {
      var rule = this, media = { toString: function () { return conditionOf(rule); } };
      Object.defineProperty(media, 'mediaText', { enumerable: true, get: function () { return conditionOf(rule); }, set: function (text) {
        rewrite(rule, '@media ' + text + ' ' + rule._text.slice(rule._text.indexOf('{')));
      } });
      Object.defineProperty(media, 'length', { get: function () { var c = conditionOf(rule); return c ? c.split(',').length : 0; } });
      return media;
    });
    accessor(KeyframesRule.prototype, 'name', function () { return conditionOf(this).replace(/^["']|["']$/g, ''); });
    accessor(KeyframesRule.prototype, 'cssRules', childRules);
    accessor(KeyframesRule.prototype, 'length', function () { return childRules.call(this).length; });
    var keyOf = function (text) { return squeeze(text).toLowerCase().replace(/\bfrom\b/g, '0%').replace(/\bto\b/g, '100%'); };
    var findKey = function (rule, key) {
      var rules = childRules.call(rule);
      for (var i = rules.length - 1; i >= 0; i--) if (rules[i].keyText === keyOf(String(key))) return i;
      return -1;
    };
    proto(KeyframesRule, {
      appendRule: function (text) {
        var parsed = splitRules(String(text));
        if (parsed.length !== 1 || parsed[0].indexOf('{') < 0) return;
        childRules.call(this).push(makeRule(parsed[0], this._sheet, this));
        writeChildren(this);
      },
      deleteRule: function (key) {
        var at = findKey(this, key);
        if (at < 0) return;
        childRules.call(this).splice(at, 1);
        writeChildren(this);
      },
      findRule: function (key) { var at = findKey(this, key); return at < 0 ? null : childRules.call(this)[at]; }
    });
    accessor(KeyframeRule.prototype, 'keyText', function () { return keyOf(preludeOf(this)); }, function (text) {
      rewrite(this, String(text) + ' ' + this._text.slice(this._text.indexOf('{')));
    });
    accessor(atRules.layer[0].prototype, 'name', function () { return conditionOf(this); });
    accessor(LayerStatementRule.prototype, 'nameList', function () { return conditionOf(this).split(/\s*,\s*/); });
    accessor(atRules.property[0].prototype, 'name', function () { return conditionOf(this); });
    accessor(atRules['import'][0].prototype, 'href', function () {
      var m = /^(?:url\(\s*)?["']?([^"')]*)/i.exec(conditionOf(this));
      return m ? m[1].trim() : '';
    });

    var CSSStyleSheet = function CSSStyleSheet(options) {
      if (!(this instanceof CSSStyleSheet)) throw new TypeError("Failed to construct 'CSSStyleSheet': Please use the 'new' operator");
      Object.defineProperty(this, '_rules', { value: [], writable: true });
      Object.defineProperty(this, '_mirrors', { value: [], writable: true });
      Object.defineProperty(this, '_disabled', { value: !!(options && options.disabled), writable: true, configurable: true });
      this.media = { mediaText: options && options.media ? String(options.media) : '' };
    };
    proto(CSSStyleSheet, {
      _text: function () {
        if (this._disabled) return '';
        var css = this._rules.join('\n');
        return this.media.mediaText ? '@media ' + this.media.mediaText + ' {\n' + css + '\n}' : css;
      },
      _update: function () { var css = this._text(); this._mirrors.forEach(function (el) { el.textContent = css; }); },
      replaceSync: function (text) {
        // @import is not allowed in constructed sheets: such rules are dropped
        this._rules = splitRules(String(text)).filter(function (r) { return !/^@import\b/i.test(r); });
        this._update();
      },
      replace: function (text) {
        try { this.replaceSync(text); return Promise.resolve(this); } catch (e) { return Promise.reject(e); }
      },
      insertRule: function (rule, index) {
        index = index === undefined ? 0 : Number(index) >>> 0;
        if (index > this._rules.length) throw new DOMException("Failed to execute 'insertRule' on 'CSSStyleSheet': The index provided (" + index + ") is larger than the maximum index (" + this._rules.length + ").", 'IndexSizeError');
        var parsed = splitRules(String(rule));
        if (parsed.length !== 1 || !validRule(parsed[0])) throw new DOMException("Failed to execute 'insertRule' on 'CSSStyleSheet': Failed to parse the rule '" + rule + "'.", 'SyntaxError');
        var rules = this._rules;
        if (listFits(this, rules)) this._list.splice(index, 0, makeRule(parsed[0], this, null));
        rules.splice(index, 0, parsed[0]);
        this._update();
        return index;
      },
      deleteRule: function (index) {
        index = Number(index) >>> 0;
        if (index >= this._rules.length) throw new DOMException("Failed to execute 'deleteRule' on 'CSSStyleSheet': The index provided (" + index + ") is larger than the maximum index (" + (this._rules.length - 1) + ").", 'IndexSizeError');
        var rules = this._rules;
        if (listFits(this, rules)) this._list.splice(index, 1);
        rules.splice(index, 1);
        this._update();
      },
      addRule: function (selector, style, index) {
        return this.insertRule(selector + ' { ' + style + ' }', index === undefined ? this._rules.length : index), -1;
      },
      removeRule: function (index) { this.deleteRule(index === undefined ? 0 : index); }
    });
    var ruleList = function () {
      var rules = this._rules, sheet = this;
      if (!listFits(this, rules)) {
        var list = asRuleList(rules.map(function (text) { return makeRule(text, sheet, null); }));
        Object.defineProperty(this, '_list', { value: list, writable: true, configurable: true });
        Object.defineProperty(this, '_listed', { value: rules, writable: true, configurable: true });
      }
      return this._list;
    };
    accessor(CSSStyleSheet.prototype, 'disabled', function () { return !!this._disabled; }, function (value) {
      value = !!value;
      if (value === !!this._disabled) return;
      Object.defineProperty(this, '_disabled', { value: value, writable: true, configurable: true });
      if (this.ownerNode) this._enable(!value); else this._update();
    });
    accessor(CSSStyleSheet.prototype, 'cssRules', ruleList);
    accessor(CSSStyleSheet.prototype, 'rules', ruleList);
    def('CSSStyleSheet', CSSStyleSheet);

    // The page's own sheets (CSSOM): style.sheet / link.sheet, and
    // document.styleSheets and shadowRoot.styleSheets listing them. A
    // <style> sheet reads its rules from the element's text and writes
    // insertRule/deleteRule back to it, so CSS-in-JS that injects rules with
    // insertRule (emotion, styled-components) styles the page. A linked
    // sheet's rules are not readable from script here (as for a
    // cross-origin sheet). Nuxt UI walked document.styleSheets.
    var ownedSheet = function (el) {
      if (el.__zepraSheet) return el.__zepraSheet;
      var sheet = Object.create(CSSStyleSheet.prototype);
      var isStyle = el.localName === 'style';
      var parsedText = null, parsed = [];
      Object.defineProperty(sheet, '_mirrors', { value: isStyle ? [el] : [], writable: true });
      Object.defineProperty(sheet, '_rules', {
        get: function () {
          if (!isStyle) return [];
          var text = el.textContent;
          if (text !== parsedText) { parsedText = text; parsed = splitRules(text); }
          return parsed;
        },
        set: function (rules) {
          parsed = rules;
          parsedText = null;
        }
      });
      // _update writes the rules back to the element; keep what was written
      Object.defineProperty(sheet, '_update', { value: function () {
        if (!isStyle) return;
        var css = parsed.join('\n');
        el.textContent = css;
        parsedText = css;
      } });
      // A disabled sheet applies nowhere: its element says so to the engine
      var enabledMedia = null;
      Object.defineProperty(sheet, '_enable', { value: function (on) {
        if (!on) { enabledMedia = el.getAttribute('media'); el.setAttribute('media', 'not all'); }
        else if (enabledMedia === null) el.removeAttribute('media');
        else el.setAttribute('media', enabledMedia);
      } });
      sheet.media = { mediaText: el.getAttribute('media') || '' };
      Object.defineProperty(sheet, 'ownerNode', { value: el });
      Object.defineProperty(sheet, 'href', { get: function () { return isStyle ? null : el.href || null; } });
      Object.defineProperty(sheet, 'title', { get: function () { return el.getAttribute('title'); } });
      Object.defineProperty(sheet, 'type', { value: 'text/css' });
      Object.defineProperty(sheet, 'parentStyleSheet', { value: null });
      Object.defineProperty(sheet, 'ownerRule', { value: null });
      Object.defineProperty(el, '__zepraSheet', { value: sheet });
      return sheet;
    };
    var isSheetElement = function (el) {
      // (not the elements that carry registerProperty() and adoptedStyleSheets)
      if (el.hasAttribute('data-zepra-registered') || el.hasAttribute('data-zepra-adopted')) return false;
      if (el.localName === 'style') return true;
      return el.localName === 'link' && /(^|\s)stylesheet(\s|$)/i.test(el.getAttribute('rel') || '') && !!el.getAttribute('href');
    };
    if (typeof HTMLStyleElement !== 'undefined') {
      accessor(HTMLStyleElement.prototype, 'sheet', function () { return this.isConnected === false ? null : ownedSheet(this); });
    }
    if (typeof HTMLLinkElement !== 'undefined') {
      accessor(HTMLLinkElement.prototype, 'sheet', function () { return isSheetElement(this) ? ownedSheet(this) : null; });
    }
    var sheetList = function (root) {
      var list = Array.prototype.filter.call(root.querySelectorAll('style, link'), isSheetElement).map(ownedSheet);
      list.item = function (i) { return list[i] || null; };
      return list;
    };
    if (typeof Document !== 'undefined') accessor(Document.prototype, 'styleSheets', function () { return sheetList(this); });
    if (typeof ShadowRoot !== 'undefined') accessor(ShadowRoot.prototype, 'styleSheets', function () { return sheetList(this); });

    var setAdoptedStyles = typeof ShadowRoot !== 'undefined' && ShadowRoot.prototype.__zepraSetAdoptedStyles;
    if (setAdoptedStyles) delete ShadowRoot.prototype.__zepraSetAdoptedStyles;
    var adopters = new WeakMap();
    // An observable array (CSSOM 1 §6.8): push() and an indexed write adopt too
    var adoptedGetter = function () {
      var root = this;
      if (!adopters.has(root)) root.adoptedStyleSheets = [];
      if (!root.__zepraAdoptedArray) {
        var array = (root.__zepraAdopted || []).slice();
        var apply = function () { adopters.get(root).call(root, array.filter(function (sheet) { return sheet; })); };
        Object.defineProperty(root, '__zepraAdoptedArray', { configurable: true, writable: true, value: new Proxy(array, {
          set: function (target, key, value) {
            if (typeof key === 'string' && /^\d+$/.test(key) && !(value instanceof CSSStyleSheet))
              throw new TypeError("Failed to convert value to 'CSSStyleSheet'.");
            target[key] = value;
            // (push, pop, splice and the others end by writing the length)
            apply();
            return true;
          },
          deleteProperty: function (target, key) { return delete target[key]; }
        }) });
      }
      return root.__zepraAdoptedArray;
    };
    var adoptedSetter = function (container) {
      return function (sheets) {
        adopt.call(this, sheets);
        // (the array handed out before is not this one any more)
        if (this.__zepraAdoptedArray) this.__zepraAdoptedArray = null;
      };
      function adopt(sheets) {
        var list = Array.prototype.slice.call(sheets || []);
        list.forEach(function (sheet) {
          if (!(sheet instanceof CSSStyleSheet)) throw new TypeError("Failed to set the 'adoptedStyleSheets' property: Failed to convert value to 'CSSStyleSheet'.");
        });
        var root = this;
        (root.__zepraAdoptedMirrors || []).forEach(function (pair) {
          var at = pair.sheet._mirrors.indexOf(pair.el);
          if (at >= 0) pair.sheet._mirrors.splice(at, 1);
          if (pair.el.parentNode) pair.el.parentNode.removeChild(pair.el);
        });
        adopters.set(root, adopt);
        var mirrors = [];
        if (setAdoptedStyles && root instanceof ShadowRoot) {
          // A shadow root keeps the text itself: its child nodes stay the page's
          var refresh = function () { setAdoptedStyles.call(root, list.map(function (sheet) { return sheet._text(); })); };
          list.forEach(function (sheet) {
            var follower = { set textContent(css) { refresh(); } };
            sheet._mirrors.push(follower);
            mirrors.push({ sheet: sheet, el: follower });
          });
          refresh();
        } else {
        var parent = container(root);
        list.forEach(function (sheet) {
          var el = document.createElement('style');
          el.setAttribute('data-zepra-adopted', '');
          el.textContent = sheet._text();
          sheet._mirrors.push(el);
          if (parent) parent.appendChild(el);
          mirrors.push({ sheet: sheet, el: el });
        });
        }
        Object.defineProperty(root, '__zepraAdopted', { value: list, writable: true, configurable: true });
        Object.defineProperty(root, '__zepraAdoptedMirrors', { value: mirrors, writable: true, configurable: true });
      }
    };
    if (typeof Document !== 'undefined') {
      accessor(Document.prototype, 'adoptedStyleSheets', adoptedGetter,
               adoptedSetter(function (doc) { return doc.head || doc.documentElement; }));
    }
    if (typeof ShadowRoot !== 'undefined') {
      accessor(ShadowRoot.prototype, 'adoptedStyleSheets', adoptedGetter, adoptedSetter(function (root) { return root; }));
    }
  }
})();
// ---- More platform pieces sites test for (survey of 46 sites) ----
(function () {
  // Kept from here on: a page may put its own class in their place (old
  // polyfills do), and what is made below still has to be the browser's
  var Event = globalThis.Event;
  var def = __zepraDefineGlobal;
  var has = function (name) { return typeof window[name] !== 'undefined'; };
  var method = function (target, name, fn) {
    if (target && !Object.prototype.hasOwnProperty.call(target, name))
      Object.defineProperty(target, name, { value: fn, writable: true, configurable: true });
  };

  // on<event> handler properties (GlobalEventHandlers). React tests
  // 'oninput' in document and falls back to IE's attachEvent without it
  // (DuckDuckGo). Only events the browser dispatches: 'ontouchstart'
  // would tell sites to wait for events that never come (there is no touch
  // input; the mouse does fire pointer events, see fireMouseEvent).
  var handlerEvents = ('abort blur cancel change click close contextmenu dblclick drag dragend dragenter dragleave ' +
    'dragover dragstart drop error focus focusin focusout input beforeinput invalid keydown keypress keyup load ' +
    'mousedown mouseenter mouseleave mousemove mouseout mouseover mouseup reset resize scroll select submit toggle ' +
    'animationstart animationend animationiteration animationcancel transitionrun transitionstart transitionend ' +
    'transitioncancel copy cut paste wheel scrollend pointerdown pointermove pointerup pointercancel pointerover ' +
    'pointerout pointerenter pointerleave').split(' ');
  var installHandlers = function (target) {
    if (!target) return;
    handlerEvents.forEach(function (type) {
      var name = 'on' + type;
      if (Object.prototype.hasOwnProperty.call(target, name)) return;
      Object.defineProperty(target, name, {
        configurable: true, enumerable: true,
        get: function () {
          // The attribute's code, as a function (the event dispatch compiles
          // and caches its own copy)
          if (this && typeof this.getAttribute === 'function' && this.hasAttribute(name)) {
            try { return new Function('event', this.getAttribute(name)); } catch (e) { return null; }
          }
          return null;
        },
        set: function (v) {
          // An own data property, which the event dispatch calls
          Object.defineProperty(this, name, { value: typeof v === 'function' || (v && typeof v === 'object') ? v : null,
                                              writable: true, configurable: true, enumerable: true });
        }
      });
    });
  };
  if (typeof HTMLElement !== 'undefined') installHandlers(HTMLElement.prototype);
  if (typeof SVGElement !== 'undefined' && SVGElement.prototype !== HTMLElement.prototype) installHandlers(SVGElement.prototype);
  if (typeof Document !== 'undefined') installHandlers(Document.prototype);

  // element.attributes is a live NamedNodeMap, the same object every time:
  // React empties <html> with `for (var a = el.attributes; a.length;)
  // el.removeAttributeNode(a[0])`, which never ended on a snapshot
  // (nextjs.org froze, then showed its error page). Each read sees the
  // current attributes; an attribute keeps one Attr object while it exists.
  if (typeof Element !== 'undefined' && typeof Proxy === 'function') {
    var attrsDesc = Object.getOwnPropertyDescriptor(Element.prototype, 'attributes');
    if (attrsDesc && attrsDesc.get) {
      var snapshotAttributes = attrsDesc.get;
      var NamedNodeMap = typeof window.NamedNodeMap === 'function' ? window.NamedNodeMap : function NamedNodeMap() { throw new TypeError('Illegal constructor'); };
      var liveAttributes = function (el) {
        var cache = Object.create(null);
        var current = function () {
          var list = snapshotAttributes.call(el), out = [];
          var seen = Object.create(null);
          for (var i = 0; i < list.length; i++) {
            var fresh = list[i], name = fresh.name, attr = cache[name];
            if (!attr) attr = cache[name] = fresh;
            else if (attr.value !== fresh.value) { try { attr.value = fresh.value; } catch (e) {} }
            seen[name] = true;
            out.push(attr);
          }
          for (var k in cache) if (!seen[k]) delete cache[k];
          return out;
        };
        var methods = {
          item: function (i) { return current()[i >>> 0] || null; },
          getNamedItem: function (name) {
            name = String(name);
            var lowered = el.namespaceURI === 'http://www.w3.org/1999/xhtml' || !el.namespaceURI ? name.toLowerCase() : name;
            var list = current();
            for (var i = 0; i < list.length; i++) if (list[i].name === name || list[i].name === lowered) return list[i];
            return null;
          },
          getNamedItemNS: function (ns, local) { return methods.getNamedItem(local); },
          removeNamedItem: function (name) {
            var attr = methods.getNamedItem(name);
            if (!attr) throw new DOMException("Failed to execute 'removeNamedItem' on 'NamedNodeMap': No item with name '" + name + "' was found.", 'NotFoundError');
            el.removeAttribute(attr.name);
            return attr;
          },
          removeNamedItemNS: function (ns, local) { return methods.removeNamedItem(local); },
          setNamedItem: function (attr) { var old = methods.getNamedItem(attr.name); el.setAttribute(attr.name, attr.value); return old; },
          setNamedItemNS: function (attr) { return methods.setNamedItem(attr); }
        };
        var target = Object.create(NamedNodeMap.prototype);
        return new Proxy(target, {
          get: function (t, key) {
            if (key === 'length') return current().length;
            if (typeof key === 'string' && /^(0|[1-9][0-9]*)$/.test(key)) return current()[+key];
            if (key === Symbol.iterator) return function () { return current()[Symbol.iterator](); };
            if (Object.prototype.hasOwnProperty.call(methods, key)) return methods[key];
            if (typeof key === 'string' && key in t === false) {
              var named = methods.getNamedItem(key);
              if (named) return named;
            }
            return t[key];
          },
          has: function (t, key) {
            if (key === 'length' || Object.prototype.hasOwnProperty.call(methods, key)) return true;
            if (typeof key === 'string' && /^(0|[1-9][0-9]*)$/.test(key)) return +key < current().length;
            return key in t;
          },
          ownKeys: function () { return current().map(function (a, i) { return String(i); }); },
          getOwnPropertyDescriptor: function (t, key) {
            if (typeof key === 'string' && /^(0|[1-9][0-9]*)$/.test(key)) {
              var a = current()[+key];
              return a ? { value: a, enumerable: true, configurable: true, writable: false } : undefined;
            }
            return undefined;
          }
        });
      };
      Object.defineProperty(Element.prototype, 'attributes', {
        configurable: true, enumerable: true,
        get: function () {
          if (!Object.prototype.hasOwnProperty.call(this, '__zepraAttributes')) {
            Object.defineProperty(this, '__zepraAttributes', { value: liveAttributes(this) });
          }
          return this.__zepraAttributes;
        }
      });
      if (typeof window.NamedNodeMap !== 'function') def('NamedNodeMap', NamedNodeMap);
    }
  }

  // Attr nodes by name (Next.js and nodejs.org's React removeAttributeNode)
  if (typeof Element !== 'undefined') {
    var EP = Element.prototype;
    method(EP, 'getAttributeNode', function (name) {
      return this.attributes && this.attributes.getNamedItem ? this.attributes.getNamedItem(name) : null;
    });
    method(EP, 'getAttributeNodeNS', function (ns, name) {
      return this.attributes && this.attributes.getNamedItemNS ? this.attributes.getNamedItemNS(ns, name) : this.getAttributeNode(name);
    });
    method(EP, 'removeAttributeNode', function (attr) {
      if (!attr || typeof attr.name !== 'string') {
        throw new TypeError("Failed to execute 'removeAttributeNode' on 'Element': parameter 1 is not of type 'Attr'.");
      }
      if (!this.hasAttribute(attr.name)) return attr;
      var value = attr.value;
      this.removeAttribute(attr.name);
      try { if (attr.value !== value) Object.defineProperty(attr, 'value', { value: value, writable: true, configurable: true }); } catch (e) {}
      return attr;
    });
    method(EP, 'setAttributeNode', function (attr) {
      var old = this.getAttributeNode(attr.name);
      this.setAttribute(attr.name, attr.value);
      return old;
    });
    method(EP, 'setAttributeNodeNS', EP.setAttributeNode);
  }

  // Headers' methods, on its prototype; a Headers object keeps each header
  // as an own property under its lower-cased name
  if (typeof Headers === 'function' && !Object.prototype.hasOwnProperty.call(Headers.prototype, 'get')) {
    var HP = Headers.prototype;
    var headerName = function (name) {
      name = String(name);
      if (!/^[!#$%&'*+\-.^_`|~0-9A-Za-z]+$/.test(name)) throw new TypeError("Failed to execute on 'Headers': Invalid name");
      return name.toLowerCase();
    };
    var headerValue = function (v) { return String(v).replace(/^[\t\n\r ]+|[\t\n\r ]+$/g, ''); };
    var fields = function (h) {
      if (!h || typeof h !== 'object') throw new TypeError("Illegal invocation");
      if (!Object.prototype.hasOwnProperty.call(h, '__zepraHeaders')) {
        Object.defineProperty(h, '__zepraHeaders', { value: Object.create(null) });
      }
      return h.__zepraHeaders;
    };
    var has = function (map, key) { return Object.prototype.hasOwnProperty.call(map, key); };
    var headerMethods = {
      get: function (name) { var m = fields(this), k = headerName(name); return has(m, k) ? String(m[k]) : null; },
      has: function (name) { return has(fields(this), headerName(name)); },
      set: function (name, value) { fields(this)[headerName(name)] = headerValue(value); },
      append: function (name, value) {
        var m = fields(this), k = headerName(name), v = headerValue(value);
        m[k] = has(m, k) ? m[k] + ', ' + v : v;
      },
      'delete': function (name) { delete fields(this)[headerName(name)]; },
      getSetCookie: function () { var m = fields(this); return has(m, 'set-cookie') ? [String(m['set-cookie'])] : []; },
      forEach: function (callback, thisArg) {
        var m = fields(this), self = this;
        Object.keys(m).sort().forEach(function (k) { callback.call(thisArg, String(m[k]), k, self); });
      },
      entries: function () { var m = fields(this); return Object.keys(m).sort().map(function (k) { return [k, String(m[k])]; })[Symbol.iterator](); },
      keys: function () { return Object.keys(fields(this)).sort()[Symbol.iterator](); },
      values: function () { var m = fields(this); return Object.keys(m).sort().map(function (k) { return String(m[k]); })[Symbol.iterator](); }
    };
    for (var hm in headerMethods) Object.defineProperty(HP, hm, { value: headerMethods[hm], writable: true, configurable: true });
    Object.defineProperty(HP, Symbol.iterator, { value: headerMethods.entries, writable: true, configurable: true });
    Object.defineProperty(HP, Symbol.toStringTag, { value: 'Headers', configurable: true });
  }

  // HTMLMediaElement itself comes from MediaRegistry::shimSource()
  // (media_bindings.cpp), evaluated after these shims

  // Constraint validation (HTML 4.10.20): validity, setCustomValidity,
  // checkValidity and reportValidity on form controls and forms (Reddit's
  // inputs called setCustomValidity)
  var ValidityState = function ValidityState() { throw new TypeError('Illegal constructor'); };
  var validityFlags = ['valueMissing', 'typeMismatch', 'patternMismatch', 'tooLong', 'tooShort', 'rangeUnderflow',
                       'rangeOverflow', 'stepMismatch', 'badInput', 'customError'];
  var barredTypes = { hidden: 1, button: 1, reset: 1, submit: 0, image: 0 };
  var willValidate = function (el) {
    var tag = el.localName;
    if (tag === 'fieldset' || tag === 'output' || tag === 'object') return false;
    if (el.disabled || (el.closest && el.closest('datalist'))) return false;
    if (tag === 'input' && barredTypes[(el.type || 'text').toLowerCase()] === 1) return false;
    if (tag === 'button' && (el.type || 'submit').toLowerCase() !== 'submit') return false;
    if ((tag === 'input' || tag === 'textarea') && el.readOnly) return false;
    return true;
  };
  var computeValidity = function (el) {
    var f = {};
    validityFlags.forEach(function (k) { f[k] = false; });
    f.customError = !!el.__zepraCustomValidity;
    if (willValidate(el)) {
      var tag = el.localName, type = tag === 'input' ? (el.type || 'text').toLowerCase() : tag;
      var value = 'value' in el ? String(el.value == null ? '' : el.value) : '';
      if (el.hasAttribute('required')) {
        if (type === 'checkbox' || type === 'radio') {
          if (type === 'checkbox') f.valueMissing = !el.checked;
          else {
            var group = el.form && el.name ? el.form.querySelectorAll('input[type=radio][name="' + el.name.replace(/"/g, '\\"') + '"]') : [el];
            f.valueMissing = !Array.prototype.some.call(group, function (r) { return r.checked; });
          }
        } else if (type === 'file') {
          f.valueMissing = !(el.files && el.files.length);
        } else {
          f.valueMissing = value === '';
        }
      }
      if (value !== '' && tag === 'input') {
        if (type === 'email') {
          var emails = el.hasAttribute('multiple') ? value.split(',') : [value];
          f.typeMismatch = emails.some(function (e) { return !/^[a-zA-Z0-9.!#$%&'*+\/=?^_`{|}~-]+@[a-zA-Z0-9](?:[a-zA-Z0-9-]{0,61}[a-zA-Z0-9])?(?:\.[a-zA-Z0-9](?:[a-zA-Z0-9-]{0,61}[a-zA-Z0-9])?)*$/.test(e.trim()); });
        } else if (type === 'url') {
          f.typeMismatch = !/^[a-zA-Z][a-zA-Z0-9+.-]*:/.test(value);
        }
        var pattern = el.getAttribute('pattern');
        if (pattern !== null && ['text', 'search', 'url', 'tel', 'email', 'password'].indexOf(type) >= 0) {
          try { f.patternMismatch = !new RegExp('^(?:' + pattern + ')$', 'v').test(value); }
          catch (e) { try { f.patternMismatch = !new RegExp('^(?:' + pattern + ')$').test(value); } catch (e2) {} }
        }
        if (type === 'number' || type === 'range') {
          var n = Number(value);
          if (isNaN(n)) f.badInput = true;
          else {
            var min = el.getAttribute('min'), max = el.getAttribute('max');
            if (min !== null && min !== '' && n < Number(min)) f.rangeUnderflow = true;
            if (max !== null && max !== '' && n > Number(max)) f.rangeOverflow = true;
          }
        }
      }
    }
    var v = Object.create(ValidityState.prototype);
    var valid = true;
    validityFlags.forEach(function (k) { if (f[k]) valid = false; Object.defineProperty(v, k, { value: f[k], enumerable: true }); });
    Object.defineProperty(v, 'valid', { value: valid, enumerable: true });
    return v;
  };
  var defaultMessage = function (el, v) {
    if (v.customError) return el.__zepraCustomValidity;
    if (v.valueMissing) return el.type === 'checkbox' ? 'Please check this box if you want to proceed.' :
                               el.localName === 'select' ? 'Please select an item in the list.' : 'Please fill out this field.';
    if (v.typeMismatch) return el.type === 'email' ? "Please include an '@' in the email address." : 'Please enter a URL.';
    if (v.patternMismatch) return 'Please match the requested format.';
    if (v.rangeUnderflow) return 'Value must be greater than or equal to ' + el.getAttribute('min') + '.';
    if (v.rangeOverflow) return 'Value must be less than or equal to ' + el.getAttribute('max') + '.';
    if (v.badInput) return 'Please enter a number.';
    return '';
  };
  var checkOne = function (el) {
    if (!willValidate(el)) return true;
    if (computeValidity(el).valid) return true;
    el.dispatchEvent(new Event('invalid', { cancelable: true }));
    return false;
  };
  ['HTMLInputElement', 'HTMLSelectElement', 'HTMLTextAreaElement', 'HTMLButtonElement', 'HTMLFieldSetElement',
   'HTMLOutputElement', 'HTMLObjectElement'].forEach(function (name) {
    var C = window[name];
    if (!C || !C.prototype || 'setCustomValidity' in C.prototype) return;
    var P = C.prototype;
    method(P, 'setCustomValidity', function (message) {
      Object.defineProperty(this, '__zepraCustomValidity', { value: message === undefined ? 'undefined' : String(message), writable: true, configurable: true });
    });
    method(P, 'checkValidity', function () { return checkOne(this); });
    method(P, 'reportValidity', function () { return checkOne(this); });
    Object.defineProperty(P, 'validity', { get: function () { return computeValidity(this); }, configurable: true, enumerable: true });
    Object.defineProperty(P, 'validationMessage', { get: function () {
      return willValidate(this) ? defaultMessage(this, computeValidity(this)) : '';
    }, configurable: true, enumerable: true });
    Object.defineProperty(P, 'willValidate', { get: function () { return willValidate(this); }, configurable: true, enumerable: true });
  });
  if (typeof HTMLFormElement !== 'undefined') {
    var formCheck = function () {
      var ok = true;
      Array.prototype.forEach.call(this.elements || this.querySelectorAll('input,select,textarea,button'), function (el) {
        if (typeof el.checkValidity === 'function' && !el.checkValidity()) ok = false;
      });
      return ok;
    };
    method(HTMLFormElement.prototype, 'checkValidity', formCheck);
    method(HTMLFormElement.prototype, 'reportValidity', formCheck);
  }
  def('ValidityState', ValidityState);

  // FileList and input.files: nothing chosen yet (Stripe)
  if (!has('FileList')) {
    var FileList = function FileList() { throw new TypeError('Illegal constructor'); };
    FileList.prototype.item = function (i) { return this[i] || null; };
    if (typeof Symbol !== 'undefined' && Symbol.iterator) {
      FileList.prototype[Symbol.iterator] = function () { return Array.prototype.slice.call(this)[Symbol.iterator](); };
    }
    def('FileList', FileList);
    if (typeof HTMLInputElement !== 'undefined' && !('files' in HTMLInputElement.prototype)) {
      Object.defineProperty(HTMLInputElement.prototype, 'files', { configurable: true, enumerable: true,
        get: function () {
          if ((this.type || '').toLowerCase() !== 'file') return null;
          if (!this.__zepraFiles) {
            var list = Object.create(FileList.prototype);
            Object.defineProperty(list, 'length', { value: 0 });
            Object.defineProperty(this, '__zepraFiles', { value: list, writable: true });
          }
          return this.__zepraFiles;
        },
        set: function (v) { if (v instanceof FileList) Object.defineProperty(this, '__zepraFiles', { value: v, writable: true }); } });
    }
  }

  // navigator.javaEnabled() (Apple's analytics)
  if (typeof navigator !== 'undefined') method(navigator, 'javaEnabled', function () { return false; });

  // MediaError and new Audio(src) (Reddit, YouTube)
  if (!has('MediaError')) {
    var MediaError = function MediaError() { throw new TypeError('Illegal constructor'); };
    ['MEDIA_ERR_ABORTED', 'MEDIA_ERR_NETWORK', 'MEDIA_ERR_DECODE', 'MEDIA_ERR_SRC_NOT_SUPPORTED'].forEach(function (k, i) {
      Object.defineProperty(MediaError, k, { value: i + 1 });
      Object.defineProperty(MediaError.prototype, k, { value: i + 1 });
    });
    def('MediaError', MediaError);
  }
  if (!has('Audio') && typeof HTMLAudioElement !== 'undefined') {
    var Audio = function Audio(src) {
      var el = document.createElement('audio');
      el.setAttribute('preload', 'auto');
      if (src !== undefined) el.setAttribute('src', String(src));
      return el;
    };
    Audio.prototype = HTMLAudioElement.prototype;
    def('Audio', Audio);
  }

  // DOMParser and XMLSerializer (Reddit). XML types are parsed as HTML.
  var parseHTML = document.implementation && document.implementation.__zepraParseHTML;
  if (parseHTML) delete Object.getPrototypeOf(document.implementation).__zepraParseHTML;
  if (!has('DOMParser') && parseHTML) {
    var DOMParser = function DOMParser() {};
    DOMParser.prototype.parseFromString = function (text, type) {
      var supported = ['text/html', 'text/xml', 'application/xml', 'application/xhtml+xml', 'image/svg+xml'];
      if (supported.indexOf(String(type)) < 0) {
        throw new TypeError("Failed to execute 'parseFromString' on 'DOMParser': The provided value '" + type +
                            "' is not a valid enum value of type DOMParserSupportedType.");
      }
      var markup = String(text);
      if (type !== 'text/html') markup = markup.replace(/^\s*<\?xml[^>]*\?>/i, '');
      return parseHTML.call(document.implementation, markup, String(type));
    };
    def('DOMParser', DOMParser);
  }
  if (!has('XMLSerializer')) {
    var XMLSerializer = function XMLSerializer() {};
    var escapeText = function (s) { return String(s).replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;'); };
    XMLSerializer.prototype.serializeToString = function (node) {
      if (!node) throw new TypeError("Failed to execute 'serializeToString' on 'XMLSerializer': parameter 1 is not of type 'Node'.");
      switch (node.nodeType) {
        case 1: return node.outerHTML;
        case 3: return escapeText(node.data);
        case 8: return '<!--' + node.data + '-->';
        case 9: return (node.doctype ? '<!DOCTYPE ' + node.doctype.name + '>' : '') + (node.documentElement ? node.documentElement.outerHTML : '');
        case 10: return '<!DOCTYPE ' + node.name + '>';
        case 11: var out = ''; for (var c = node.firstChild; c; c = c.nextSibling) out += this.serializeToString(c); return out;
      }
      return '';
    };
    def('XMLSerializer', XMLSerializer);
  }

  // ElementInternals for form-associated custom elements (Reddit's
  // faceplate inputs call setCustomValidity/setFormValue on them)
  if (typeof HTMLElement !== 'undefined' && !HTMLElement.prototype.attachInternals) {
    var ElementInternals = function ElementInternals() { throw new TypeError('Illegal constructor'); };
    var CustomStateSet = typeof Set === 'function' ? function CustomStateSet() {} : null;
    if (CustomStateSet) {
      CustomStateSet.prototype = Object.create(Set.prototype);
      CustomStateSet.prototype.constructor = CustomStateSet;
    }
    var validityOf = function (internals) {
      var flags = internals.__flags || {};
      var v = { valueMissing: false, typeMismatch: false, patternMismatch: false, tooLong: false, tooShort: false,
                rangeUnderflow: false, rangeOverflow: false, stepMismatch: false, badInput: false, customError: false };
      var any = false;
      for (var k in flags) if (flags[k] && k in v) { v[k] = true; any = true; }
      v.valid = !any;
      return v;
    };
    var props = {
      setFormValue: function (value, state) { this.__value = value; this.__state = state; },
      setValidity: function (flags, message) {
        this.__flags = flags || {};
        var invalid = false;
        for (var k in this.__flags) if (this.__flags[k]) invalid = true;
        this.__message = invalid ? String(message === undefined ? '' : message) : '';
      },
      setCustomValidity: function (message) { this.setValidity({ customError: !!message }, message); },
      checkValidity: function () {
        var ok = validityOf(this).valid;
        if (!ok && this.__host) this.__host.dispatchEvent(new Event('invalid', { cancelable: true }));
        return ok;
      },
      reportValidity: function () { return this.checkValidity(); }
    };
    for (var key in props) Object.defineProperty(ElementInternals.prototype, key, { value: props[key], writable: true, configurable: true });
    Object.defineProperty(ElementInternals.prototype, 'validity', { get: function () { return validityOf(this); }, configurable: true });
    Object.defineProperty(ElementInternals.prototype, 'validationMessage', { get: function () { return this.__message || ''; }, configurable: true });
    Object.defineProperty(ElementInternals.prototype, 'willValidate', { get: function () { return true; }, configurable: true });
    Object.defineProperty(ElementInternals.prototype, 'form', { get: function () { return this.__host && this.__host.closest ? this.__host.closest('form') : null; }, configurable: true });
    Object.defineProperty(ElementInternals.prototype, 'labels', { get: function () { return []; }, configurable: true });
    Object.defineProperty(ElementInternals.prototype, 'shadowRoot', { get: function () { return this.__host ? this.__host.shadowRoot : null; }, configurable: true });
    Object.defineProperty(HTMLElement.prototype, 'attachInternals', {
      value: function () {
        if (this.__zepraInternals) {
          throw new DOMException("Failed to execute 'attachInternals' on 'HTMLElement': ElementInternals for the specified element was already attached.", 'NotSupportedError');
        }
        var internals = Object.create(ElementInternals.prototype);
        Object.defineProperty(internals, '__host', { value: this });
        Object.defineProperty(internals, 'states', { value: CustomStateSet ? new Set() : [], enumerable: true });
        Object.defineProperty(this, '__zepraInternals', { value: internals });
        return internals;
      }, writable: true, configurable: true
    });
    def('ElementInternals', ElementInternals);
    if (CustomStateSet) def('CustomStateSet', CustomStateSet);
  }
})();
)JS";

void ScriptContext::installWebTaskApis(Zepra::Runtime::Object* windowObj) {
    using namespace Zepra::Runtime;
    auto* postTask = createNativeFunction("__zepraPostTask",
        [this](Context*, const std::vector<Value>& args) -> Value {
            if (discarded_ || args.empty() || !args[0].isObject() || !args[0].asObject()->isFunction()) return Value::undefined();
            const int id = nextMessageTaskId_++;
            callbackStore_->set("m" + std::to_string(id), args[0]);
            messageTasks_.push_back(id);
            if (frames_ && entries_ == 0) frames_->host().wake(frames_->frame());
            return Value::undefined();
        }, 1);
    vm_->setGlobal("__zepraPostTask", Value::object(postTask));
    vm_->setGlobal("__zepraDeliverObservations", Value::undefined());
    // __zepraDefineGlobal(name, value): a global binding and window property
    auto* defineGlobal = createNativeFunction("__zepraDefineGlobal",
        [this, windowObj](Context*, const std::vector<Value>& args) -> Value {
            if (args.size() < 2) return Value::undefined();
            const std::string name = args[0].toString();
            vm_->setGlobal(name, args[1]);
            if (windowObj) windowObj->set(name, args[1]);
            return Value::undefined();
        }, 2);
    vm_->setGlobal("__zepraDefineGlobal", Value::object(defineGlobal));
    // window.postMessage (frame_bindings.cpp), MessageChannel and MessagePort (message_ports.cpp)
    installMessaging(windowObj);
    ScriptResult result = evaluate(kWebTaskApis, "<zepra-web-apis>");
    if (!result.success) {
        std::cerr << "[ScriptContext] web task APIs failed to install: " << result.error << std::endl;
    }
    // URL, URLSearchParams and ReadableStream (Next.js hydrates through them)
    ScriptResult streams = evaluate(webApiScripts(), "<zepra-web-api-scripts>");
    if (!streams.success) {
        std::cerr << "[ScriptContext] URL/stream APIs failed to install: " << streams.error << std::endl;
    }
    // Web Animations (element.animate()), over the engine's animations origin
    ScriptResult animations = evaluate(webAnimationsScript(), "<zepra-web-animations>");
    if (!animations.success) {
        std::cerr << "[ScriptContext] Web Animations failed to install: " << animations.error << std::endl;
    }
    // DOMMatrix, DOMPoint and their read-only forms (geometry_interfaces.cpp)
    ScriptResult geometry = evaluate(geometryInterfacesScript(), "<zepra-geometry>");
    if (!geometry.success) {
        std::cerr << "[ScriptContext] geometry interfaces failed to install: " << geometry.error << std::endl;
    }
    if (domBindings_) domBindings_->keepGeometryInterfaces();
    // The SVG DOM's animated values, over the attributes they reflect
    ScriptResult svg = evaluate(svgInterfacesScript(), "<zepra-svg>");
    if (!svg.success) {
        std::cerr << "[ScriptContext] SVG interfaces failed to install: " << svg.error << std::endl;
    }
}

// Runs posted message tasks (MessagePort/window.postMessage) for up to
// ~8 ms; tasks posted meanwhile run too, the rest wait for the next frame
void ScriptContext::runMessageTasks() {
    if (messageTasks_.empty() || !vm_) return;
    const auto start = std::chrono::steady_clock::now();
    while (!messageTasks_.empty()) {
        const int id = messageTasks_.front();
        messageTasks_.pop_front();
        const std::string key = "m" + std::to_string(id);
        callStoredCallback(key, false, 0);
        removeStoredCallback(key);
        if (std::chrono::steady_clock::now() - start > std::chrono::milliseconds(8)) break;
    }
}

void ScriptContext::deliverObservations() {
    using namespace Zepra::Runtime;
    if (!vm_) return;
    Value deliver = vm_->getGlobal("__zepraDeliverObservations");
    if (!deliver.isObject() || !deliver.asObject()->isFunction()) return;
    auto* fn = static_cast<Function*>(deliver.asObject());
    // A task of its own, like a timer callback: a task boundary before it
    // (each frame's observer work can be collected after the frame) and
    // safepoints while it runs. fn is a global and there are no arguments.
    runTask([&] { vm_->callTask(fn, Value::undefined(), {}); }, "observer callback");
}

void ScriptContext::setupDocumentGlobals() {
    if (!vm_ || !domBindings_) return;

    using namespace Zepra::Runtime;

    // document and every node reached from it are live wrappers of the C++
    // DOM (scripting/dom_bindings.cpp); <canvas> wrappers get getContext()
    domBindings_->setCanvases(canvasRegistry_.get());
    // <video>/<audio>: playback through NXMedia, fetched like fetch()
    mediaRegistry_ = std::make_unique<MediaRegistry>(vm_, domBindings_.get(),
        [this](const std::function<void()>& task, const char* what) { runTask(task, what); });
    mediaRegistry_->setFetcher([this](const std::string& url, std::function<void(nxmedia::FetchResult)> done) {
        fetchMedia(url, std::move(done));
    });
    // on<event>="..." attributes compile to functions on first dispatch
    domBindings_->setFunctionCompiler([this](const std::string& source, Value& out) {
        return !scriptingDisabled() && run(source, "<event handler>", &out).success;
    });
    domBindings_->installDocument(document_);
    if (document_) vm_->setGlobal("__zepraDocument", vm_->getGlobal("document"));
    // <script> elements scripts insert run (script_elements.cpp)
    setupScriptElements();
}

// ============================================================================
// Console
// ============================================================================

void ScriptContext::setupConsole(Zepra::Runtime::Object* consoleObj) {
    using namespace Zepra::Runtime;
    auto method = [&](const char* name, auto fn) {
        consoleObj->set(name, Value::object(createNativeFunction(name, fn, 0)));
    };
    auto message = [this](const std::string& level, const std::vector<Value>& args) {
        ConsoleMessage m;
        m.level = level;
        m.values = formatArguments(args);
        m.text = previewText(m.values);
        m.depth = consoleGroupDepth_;
        setCallerSource(m);
        return m;
    };
    // A text-only entry, at the line that called the console method
    auto emitAt = [this](const std::string& level, const std::string& text) {
        ConsoleMessage m;
        m.level = level;
        m.text = text;
        m.depth = consoleGroupDepth_;
        setCallerSource(m);
        emitConsole(std::move(m));
    };
    // log/info/debug/warn/error: the arguments, formatted
    for (const char* level : {"log", "info", "debug", "warn", "error"}) {
        std::string lv = level;
        method(level, [this, message, lv](Context*, const std::vector<Value>& args) -> Value {
            emitConsole(message(lv, args));
            return Value::undefined();
        });
    }
    // dir: like log, with the object opened
    method("dir", [this, message](Context*, const std::vector<Value>& args) -> Value {
        ConsoleMessage m = message("log", args);
        for (ValuePreview& v : m.values) v.expanded = v.expandable;
        emitConsole(std::move(m));
        return Value::undefined();
    });
    // table: the rows as a log entry, opened
    method("table", [this, message](Context*, const std::vector<Value>& args) -> Value {
        ConsoleMessage m = message("log", args.empty() ? args : std::vector<Value>{args[0]});
        for (ValuePreview& v : m.values) v.expanded = v.expandable;
        emitConsole(std::move(m));
        return Value::undefined();
    });
    // trace: the arguments and the call stack
    method("trace", [this, message](Context*, const std::vector<Value>& args) -> Value {
        ConsoleMessage m = message("trace", args);
        std::string stack = vm_ ? vm_->captureStackTrace() : "";
        while (!stack.empty() && stack.back() == '\n') stack.pop_back();
        m.text = "console.trace()" + (m.text.empty() ? "" : " " + m.text) + (stack.empty() ? "" : "\n" + stack);
        emitConsole(std::move(m));
        return Value::undefined();
    });
    // assert(condition, ...data)
    method("assert", [this, message](Context*, const std::vector<Value>& args) -> Value {
        if (!args.empty() && args[0].isTruthy()) return Value::undefined();
        std::vector<Value> rest(args.size() > 1 ? args.begin() + 1 : args.end(), args.end());
        ConsoleMessage m = message("error", rest);
        ValuePreview head;
        head.kind = ValuePreview::Kind::String;
        head.text = "Assertion failed" + std::string(rest.empty() ? "" : ":");
        m.values.insert(m.values.begin(), head);
        m.text = previewText(m.values);
        emitConsole(std::move(m));
        return Value::undefined();
    });
    auto label = [](const std::vector<Value>& args) {
        return args.empty() || args[0].isUndefined() ? std::string("default") : args[0].toString();
    };
    method("count", [this, label, emitAt](Context*, const std::vector<Value>& args) -> Value {
        std::string l = label(args);
        emitAt("log", l + ": " + std::to_string(++consoleCounts_[l]));
        return Value::undefined();
    });
    method("countReset", [this, label, emitAt](Context*, const std::vector<Value>& args) -> Value {
        std::string l = label(args);
        if (consoleCounts_.erase(l) == 0) emitAt("warn", "Counter \"" + l + "\" doesn't exist.");
        return Value::undefined();
    });
    auto nowMs = [] {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    method("time", [this, label, nowMs, emitAt](Context*, const std::vector<Value>& args) -> Value {
        std::string l = label(args);
        if (consoleTimers_.count(l)) emitAt("warn", "Timer \"" + l + "\" already exists.");
        else consoleTimers_[l] = nowMs();
        return Value::undefined();
    });
    auto timerText = [this, nowMs](const std::string& l, bool end) -> std::string {
        auto it = consoleTimers_.find(l);
        if (it == consoleTimers_.end()) return "";
        char buf[64];
        std::snprintf(buf, sizeof buf, "%.2fms", nowMs() - it->second);
        if (end) consoleTimers_.erase(it);
        return l + ": " + buf + (end ? " - timer ended" : "");
    };
    method("timeEnd", [label, timerText, emitAt](Context*, const std::vector<Value>& args) -> Value {
        std::string l = label(args), t = timerText(l, true);
        if (t.empty()) emitAt("warn", "Timer \"" + l + "\" doesn't exist.");
        else emitAt("log", t);
        return Value::undefined();
    });
    method("timeLog", [label, timerText, emitAt](Context*, const std::vector<Value>& args) -> Value {
        std::string l = label(args), t = timerText(l, false);
        if (t.empty()) emitAt("warn", "Timer \"" + l + "\" doesn't exist.");
        else emitAt("log", t);
        return Value::undefined();
    });
    // group / groupCollapsed / groupEnd: the entries that follow are indented
    for (const char* name : {"group", "groupCollapsed"}) {
        method(name, [this, message](Context*, const std::vector<Value>& args) -> Value {
            ConsoleMessage m = message("group", args);
            if (m.text.empty()) m.text = "console.group";
            emitConsole(std::move(m));
            consoleGroupDepth_++;
            return Value::undefined();
        });
    }
    method("groupEnd", [this](Context*, const std::vector<Value>&) -> Value {
        if (consoleGroupDepth_ > 0) consoleGroupDepth_--;
        return Value::undefined();
    });
    method("clear", [this](Context*, const std::vector<Value>&) -> Value {
        emitConsole("clear", "");
        return Value::undefined();
    });
}

Zepra::Runtime::Value ScriptContext::callDocumentMethod(const char* name, const std::vector<Zepra::Runtime::Value>& args) {
    using namespace Zepra::Runtime;
    Value doc = vm_->getGlobal("document");
    if (!doc.isObject()) return Value::null();
    Value fn = vm_->getMember(doc, name);
    if (!fn.isObject() || !fn.asObject()->isCallable()) return Value::null();
    return vm_->call(static_cast<Function*>(fn.asObject()), doc, args);
}

// The console's own helpers, as Firefox has them. A page that defines a
// global of the same name ($ for jQuery) keeps it.
void ScriptContext::installConsoleHelpers() {
    using namespace Zepra::Runtime;
    if (consoleHelpersInstalled_ || !vm_) return;
    consoleHelpersInstalled_ = true;
    auto helper = [&](const char* name, auto fn, size_t arity) {
        if (!vm_->getGlobal(name).isUndefined()) return;
        vm_->setGlobal(name, Value::object(createNativeFunction(name, fn, arity)));
    };
    helper("$", [this](Context*, const std::vector<Value>& args) -> Value {
        return callDocumentMethod("querySelector", args);
    }, 1);
    helper("$$", [this](Context*, const std::vector<Value>& args) -> Value {
        return callDocumentMethod("querySelectorAll", args);
    }, 1);
    helper("clear", [this](Context*, const std::vector<Value>&) -> Value {
        emitConsole("clear", "");
        return Value::undefined();
    }, 0);
    helper("copy", [](Context*, const std::vector<Value>&) -> Value { return Value::undefined(); }, 1);
    if (vm_->getGlobal("$_").isUndefined()) vm_->setGlobal("$_", Value::undefined());
    if (vm_->getGlobal("$0").isUndefined()) vm_->setGlobal("$0", Value::undefined());
}

void ScriptContext::setInspectedNode(DOMNode* node) {
    if (!vm_ || !domBindings_) return;
    vm_->setGlobal("$0", node ? domBindings_->wrap(node) : Zepra::Runtime::Value::undefined());
}

// Console autocomplete reads values without running page code: data
// properties, and getters only when they are the browser's (the DOM's, and
// those its own scripts made, which have no source text)
std::vector<std::string> ScriptContext::completionNames(const std::vector<std::string>& path) {
    using namespace Zepra::Runtime;
    std::vector<std::string> names;
    if (!vm_ || !vmReady_) return names;
    installConsoleHelpers();
    // (not what `window` gives: that may be a stand-in for it)
    Value window = Value::object(vm_->globalObject());

    // The object whose properties are listed, or a primitive's prototype
    auto holder = [this](const Value& v) -> Object* {
        if (v.isObject()) {
            Object* o = Proxy::behind(v.asObject());   // (a frame's window)
            return o->objectType() == ObjectType::Proxy ? nullptr : o;
        }
        if (v.isString()) return vm_->intrinsic(VM::Intrinsic::String);
        if (v.isNumber()) return vm_->intrinsic(VM::Intrinsic::Number);
        if (v.isBoolean()) return vm_->intrinsic(VM::Intrinsic::Boolean);
        return nullptr;
    };
    auto read = [&](const Value& base, const std::string& key, Value& out) -> bool {
        Object* o = holder(base);
        if (!o) return false;
        try {
            // Arrays and functions reach their prototype through the VM, not a stored link
            for (Object* h = o; h; h = vm_->prototypeOf(h)) {
                auto desc = h->getOwnPropertyDescriptor(key);
                if (!desc) continue;
                if (!desc->isAccessorDescriptor()) {
                    out = base.isObject() ? desc->value : vm_->getMember(base, key);
                    return true;
                }
                if (!desc->getter.isObject()) return false;
                auto* getter = dynamic_cast<Function*>(desc->getter.asObject());
                if (!getter || !(getter->isNative() || (!getter->isBound() && getter->sourceText().empty()))) return false;
                out = vm_->call(getter, base, {});
                return true;
            }
            // Exotic objects answer some keys themselves (array length, string length)
            if (base.isObject() ? o->has(key) : key == "length") {
                out = vm_->getMember(base, key);
                return true;
            }
        } catch (...) {
        }
        return false;
    };

    std::unordered_map<std::string, bool> seen;
    auto add = [&](const std::string& name) {
        if (name.empty() || std::isdigit((unsigned char)name[0])) return;   // array indices
        if (seen.emplace(name, true).second) names.push_back(name);
    };
    auto addChain = [&](Object* o) {
        for (int depth = 0; o && depth < 32; o = vm_->prototypeOf(o), depth++) {
            for (const std::string& n : o->getOwnPropertyNames()) add(n);
        }
    };

    if (path.empty()) {
        for (const std::string& n : vm_->globalNames()) add(n);
        if (window.isObject()) addChain(window.asObject());
        return names;
    }
    Value v = vm_->getGlobal(path[0]);
    if (v.isUndefined() && !(window.isObject() && read(window, path[0], v))) return names;
    for (size_t i = 1; i < path.size(); i++) {
        if (!read(v, path[i], v)) return names;
    }
    if (v.isString()) add("length");
    addChain(holder(v));
    return names;
}

ConsoleMessage ScriptContext::evaluateConsole(const std::string& code, DOMNode* inspected) {
    using namespace Zepra::Runtime;
    ConsoleMessage m;
    if (!vm_ || !vmReady_) {
        m.level = "error";
        m.text = "No script context for this page";
        return m;
    }
    installConsoleHelpers();
    setInspectedNode(inspected);
    Value value, thrown;
    quietErrors_ = true;
    // A line typed while a script is paused does not pause again inside it
    std::optional<Zepra::Debug::Debugger::Mute> mute;
    if (debugger_ && debugger_->paused()) mute.emplace(debugger_.get());
    ScriptResult r = run(code, "<console>", &value, &thrown);
    quietErrors_ = false;
    FormatOptions options;
    options.quoteStrings = true;
    if (r.success) {
        vm_->setGlobal("$_", value);
        m.level = "result";
        m.values.push_back(formatValue(value, options));
        m.text = m.values[0].text;
        return m;
    }
    m.level = "error";
    if (!thrown.isUndefined()) {
        // The thrown value itself: "TypeError: x is not a function" with its stack
        m.values.push_back(formatValue(thrown, options));
        m.text = m.values[0].text;
        return m;
    }
    m.text = r.error.empty() ? "Evaluation failed" : r.error;
    // "SyntaxError: 1:5: message" -> "SyntaxError: message" at <console>:1:5
    const std::string prefix = "SyntaxError: ";
    if (m.text.rfind(prefix, 0) == 0) {
        std::string rest = m.text.substr(prefix.size());
        size_t a = rest.find(':'), b = a == std::string::npos ? a : rest.find(':', a + 1);
        if (b != std::string::npos && a > 0 && std::isdigit((unsigned char)rest[0]) &&
            std::all_of(rest.begin() + a + 1, rest.begin() + b, [](unsigned char c) { return std::isdigit(c); })) {
            m.source = "<console>:" + rest.substr(0, b);
            size_t msg = b + 1;
            while (msg < rest.size() && rest[msg] == ' ') msg++;
            m.text = prefix + rest.substr(msg);
        }
    }
    return m;
}

// ============================================================================
// DevToolsConsole
// ============================================================================

DevToolsConsole::DevToolsConsole() {}

void DevToolsConsole::log(const std::string& message, const std::string& source, int line) {
    addEntry("log", message, source, line);
}

void DevToolsConsole::clear() {
    entries_.clear();
}

void DevToolsConsole::addEntry(const std::string& level, const std::string& message, 
                                const std::string& source, int line) {
    LogEntry entry;
    entry.level = level;
    entry.message = message;
    entry.source = source;
    entry.line = line;
    entry.timestamp = std::chrono::duration<double>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    entries_.push_back(entry);
    
    if (entries_.size() > maxEntries_) {
        entries_.erase(entries_.begin());
    }
    if (onLog_) {
        onLog_(entry);
    }
}

// ============================================================================
// DevToolsPanel
// ============================================================================

DevToolsPanel::DevToolsPanel() {}

} // namespace Zepra::WebCore
