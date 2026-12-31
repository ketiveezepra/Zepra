// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

/**
 * @file window_open.cpp
 * @brief window.open and its WindowProxy, navigator.userActivation, the
 *        permission APIs (which answer "denied"), and beforeunload
 *
 * window.open hands the request to the browser (WindowOpenHandler), which
 * opens a tab when the page has a user gesture and blocks the pop-up
 * otherwise. The page gets a small WindowProxy: `closed`, close(), focus(),
 * blur(), a `location` that navigates the other tab, and postMessage, which
 * delivers nothing yet. There is no access to the other window's document.
 *
 * Notification, navigator.permissions and navigator.geolocation are there
 * so pages that look for them work, but nothing is granted: this release has
 * no permission prompt, so every request is denied.
 */

#include "scripting/script_context.hpp"
#include "scripting/dom_bindings.hpp"
#include "scripting/frame_bindings.hpp"
#include "scripting/page_url.hpp"

#include "runtime/execution/js_error.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"

#include <algorithm>
#include <cctype>
#include <memory>
#include <unordered_map>

namespace Zepra::WebCore {

using namespace Zepra::Runtime;

namespace {

Value str(const std::string& text) { return Value::string(Zepra::Runtime::collectable(new String(text))); }

std::string argText(const std::vector<Value>& args, size_t index, const std::string& fallback = "") {
    if (index >= args.size() || args[index].isUndefined()) return fallback;
    return args[index].toString();
}

void defineAccessor(Object* target, const std::string& name, NativeFn getter, NativeFn setter) {
    PropertyDescriptor desc;
    desc.getter = Value::object(createNativeFunction("get " + name, std::move(getter), 0));
    if (setter) desc.setter = Value::object(createNativeFunction("set " + name, std::move(setter), 1));
    desc.attributes = PropertyAttribute::Enumerable | PropertyAttribute::Configurable;
    target->defineProperty(name, desc);
}

void defineMethod(Object* target, const std::string& name, size_t arity, NativeFn fn) {
    PropertyDescriptor desc;
    desc.value = Value::object(createNativeFunction(name, std::move(fn), arity));
    desc.attributes = PropertyAttribute::Writable | PropertyAttribute::Configurable;
    target->defineProperty(name, desc);
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    return s;
}

// Whether the features string ("width=400,noopener") names `feature` as a
// token (a bare name, or name=yes/1/true)
bool hasFeature(const std::string& features, const std::string& feature) {
    std::string f = lower(features);
    size_t i = 0;
    while (i < f.size()) {
        while (i < f.size() && (f[i] == ',' || std::isspace((unsigned char)f[i]))) ++i;
        size_t start = i;
        while (i < f.size() && f[i] != ',' && f[i] != '=' && !std::isspace((unsigned char)f[i])) ++i;
        std::string name = f.substr(start, i - start);
        std::string value;
        while (i < f.size() && std::isspace((unsigned char)f[i])) ++i;
        if (i < f.size() && f[i] == '=') {
            ++i;
            while (i < f.size() && std::isspace((unsigned char)f[i])) ++i;
            size_t vs = i;
            while (i < f.size() && f[i] != ',' && !std::isspace((unsigned char)f[i])) ++i;
            value = f.substr(vs, i - vs);
        }
        if (name == feature) return value.empty() || value == "yes" || value == "1" || value == "true";
        if (name.empty() && i < f.size() && f[i] != ',') ++i;
    }
    return false;
}

}  // namespace

void ScriptContext::setupWindowOpenAndPermissions(Object* windowObj, Object* navObj) {
    if (!vm_ || !windowObj) return;

    // A WindowProxy for the window with `handle`
    auto control = [this](int handle, WindowControl what, const std::string& url) {
        return windowControlHandler_ ? windowControlHandler_(handle, what, url) : what == WindowControl::IsClosed;
    };
    auto makeProxy = [this, control](int handle) -> Value {
        auto* proxy = new Object();
        defineAccessor(proxy, "closed", [control, handle](Context*, const std::vector<Value>&) -> Value {
            return Value::boolean(control(handle, WindowControl::IsClosed, ""));
        }, nullptr);
        defineMethod(proxy, "close", 0, [control, handle](Context*, const std::vector<Value>&) -> Value {
            control(handle, WindowControl::Close, "");
            return Value::undefined();
        });
        defineMethod(proxy, "focus", 0, [control, handle](Context*, const std::vector<Value>&) -> Value {
            control(handle, WindowControl::Focus, "");
            return Value::undefined();
        });
        defineMethod(proxy, "blur", 0, [](Context*, const std::vector<Value>&) -> Value { return Value::undefined(); });
        // Messages to another window are not delivered yet
        defineMethod(proxy, "postMessage", 2, [](Context*, const std::vector<Value>&) -> Value {
            return Value::undefined();
        });
        // proxy.location = url, proxy.location.href = url, .assign(url), .replace(url)
        auto navigate = [this, control, handle](const std::vector<Value>& args) {
            const std::string text = argText(args, 0, "undefined");
            PageUrl target = PageUrl::resolve(baseUrl(), text);
            if (!target.valid) domBindings_->raise("SyntaxError", "'" + text + "' is not a valid URL.");
            control(handle, WindowControl::Navigate, target.href());
        };
        defineAccessor(proxy, "location", [navigate](Context*, const std::vector<Value>&) -> Value {
            auto* location = new Object();
            // Another origin's address cannot be read
            defineAccessor(location, "href", [](Context*, const std::vector<Value>&) -> Value { return str(""); },
                           [navigate](Context*, const std::vector<Value>& args) -> Value {
                               navigate(args);
                               return Value::undefined();
                           });
            for (const char* name : {"assign", "replace"}) {
                defineMethod(location, name, 1, [navigate](Context*, const std::vector<Value>& args) -> Value {
                    navigate(args);
                    return Value::undefined();
                });
            }
            return Value::object(location);
        }, [navigate](Context*, const std::vector<Value>& args) -> Value {
            navigate(args);
            return Value::undefined();
        });
        proxy->set("opener", Value::object(domBindings_->windowProxy()));
        proxy->set("self", Value::object(proxy));
        proxy->set("window", Value::object(proxy));
        return Value::object(proxy);
    };

    // window.open(url, target, features)
    auto named = std::make_shared<std::unordered_map<std::string, int>>();
    defineMethod(windowObj, "open", 0, [this, control, makeProxy, named](Context*, const std::vector<Value>& args) -> Value {
        const std::string text = argText(args, 0);
        std::string target = argText(args, 1, "_blank");
        if (target.empty()) target = "_blank";
        const std::string features = argText(args, 2);
        std::string url;
        if (!text.empty()) {
            PageUrl resolved = PageUrl::resolve(baseUrl(), text);
            if (!resolved.valid) domBindings_->raise("SyntaxError", "Failed to execute 'open' on 'Window': Unable to open a window with invalid URL '" + text + "'.");
            url = resolved.href();
        }
        const std::string targetName = lower(target);
        if (discarded_ || (frames_ && !frames_->active())) return Value::null();
        // A frame of this tab: _self, _parent, _top or its name
        if (const FrameId frame = frameNamed(target)) {
            if (!url.empty()) {
                if (frame == frameId()) navigateFromScript(url, NavigationKind::Assign);
                else frames_->navigate(frame, url, false);
            }
            if (hasFeature(features, "noopener") || hasFeature(features, "noreferrer")) return Value::null();
            return frames_->windowFor(frame);
        }
        if (frames_ && frames_->sandbox().popups) return Value::null();
        if (targetName == "_self" || targetName == "_top" || targetName == "_parent") {
            if (!url.empty()) navigateFromScript(url, NavigationKind::Assign);
            return Value::object(domBindings_->windowProxy());
        }
        const bool noOpener = hasFeature(features, "noopener") || hasFeature(features, "noreferrer");
        // A name opened before (and still open) is navigated, not opened again
        if (targetName != "_blank") {
            auto it = named->find(target);
            if (it != named->end() && !control(it->second, WindowControl::IsClosed, "")) {
                if (!url.empty()) control(it->second, WindowControl::Navigate, url);
                return noOpener ? Value::null() : makeProxy(it->second);
            }
        }
        if (!windowOpenHandler_) return Value::null();
        WindowOpenRequest request{url, target, features, noOpener};
        const int handle = windowOpenHandler_(request);
        if (handle <= 0) return Value::null();
        if (targetName != "_blank") {
            (*named)[target] = handle;
            if (named->size() > 64) named->erase(named->begin());
        }
        return noOpener ? Value::null() : makeProxy(handle);
    });

    // navigator.userActivation
    if (navObj) {
        auto* activation = new Object();
        defineAccessor(activation, "isActive", [this](Context*, const std::vector<Value>&) -> Value {
            return Value::boolean(activationQuery_ && activationQuery_(false));
        }, nullptr);
        defineAccessor(activation, "hasBeenActive", [this](Context*, const std::vector<Value>&) -> Value {
            return Value::boolean(activationQuery_ && activationQuery_(true));
        }, nullptr);
        navObj->set("userActivation", Value::object(activation));
    }
}

// Notification, navigator.permissions and navigator.geolocation: present,
// and every request is denied (there is no permission prompt yet)
extern const char* const kPermissionShims;
const char* const kPermissionShims = R"JS(
(function () {
  var w = window, n = navigator;
  var later = function (fn) { setTimeout(fn, 0); };
  var listenerStubs = { addEventListener: function () {}, removeEventListener: function () {}, dispatchEvent: function () { return true; } };
  if (typeof w.Notification === 'undefined') {
    var N = function Notification(title, options) {
      if (!(this instanceof N)) throw new TypeError("Failed to construct 'Notification': Please use the 'new' operator, this DOM object constructor cannot be called as a function.");
      if (arguments.length < 1) throw new TypeError("Failed to construct 'Notification': 1 argument required, but only 0 present.");
      var o = options || {};
      this.title = String(title);
      this.body = o.body === undefined ? '' : String(o.body);
      this.tag = o.tag === undefined ? '' : String(o.tag);
      this.icon = o.icon === undefined ? '' : String(o.icon);
      this.data = o.data === undefined ? null : o.data;
      this.onclick = this.onshow = this.onerror = this.onclose = null;
      var self = this;
      // Not allowed: the notification is never shown
      later(function () { if (typeof self.onerror === 'function') self.onerror({ type: 'error', target: self }); });
    };
    N.prototype.close = function () {};
    N.prototype.addEventListener = listenerStubs.addEventListener;
    N.prototype.removeEventListener = listenerStubs.removeEventListener;
    N.prototype.dispatchEvent = listenerStubs.dispatchEvent;
    Object.defineProperty(N, 'permission', { get: function () { return 'denied'; }, enumerable: true, configurable: true });
    N.maxActions = 0;
    N.requestPermission = function (callback) {
      if (typeof callback === 'function') later(function () { callback('denied'); });
      return Promise.resolve('denied');
    };
    w.Notification = N;
  }
  if (typeof n.permissions === 'undefined') {
    var Permissions = function Permissions() {};
    Permissions.prototype.query = function (descriptor) {
      if (!descriptor || typeof descriptor !== 'object' || descriptor.name === undefined) {
        return Promise.reject(new TypeError("Failed to execute 'query' on 'Permissions': Failed to read the 'name' property from 'PermissionDescriptor': Required member is undefined."));
      }
      var status = { name: String(descriptor.name), state: 'denied', onchange: null,
                     addEventListener: listenerStubs.addEventListener, removeEventListener: listenerStubs.removeEventListener,
                     dispatchEvent: listenerStubs.dispatchEvent };
      return Promise.resolve(status);
    };
    n.permissions = new Permissions();
    w.Permissions = Permissions;
  }
  if (typeof n.geolocation === 'undefined') {
    var PositionError = function GeolocationPositionError() { this.code = 1; this.message = 'User denied Geolocation'; };
    PositionError.PERMISSION_DENIED = PositionError.prototype.PERMISSION_DENIED = 1;
    PositionError.POSITION_UNAVAILABLE = PositionError.prototype.POSITION_UNAVAILABLE = 2;
    PositionError.TIMEOUT = PositionError.prototype.TIMEOUT = 3;
    var deny = function (error) { if (typeof error === 'function') later(function () { error(new PositionError()); }); };
    var watchId = 0;
    n.geolocation = {
      getCurrentPosition: function (success, error) { deny(error); },
      watchPosition: function (success, error) { deny(error); return ++watchId; },
      clearWatch: function () {}
    };
    w.GeolocationPositionError = PositionError;
  }
})();
)JS";

bool ScriptContext::beforeUnloadWantsConfirm() {
    if (scriptsHeld()) return false;
    if (!vm_) return false;
    // The page's own handler may return a string (the legacy way to ask);
    // it is wrapped for the dispatch so its answer can be seen
    static const char* const kFire = R"JS(
(function () {
  var w = window, own = w.onbeforeunload, said = false;
  if (typeof own === 'function') {
    w.onbeforeunload = function (e) {
      var r = own.call(this, e);
      if (r !== undefined && r !== null && r !== false) said = true;
      return r === false ? false : undefined;
    };
  }
  try {
    // (not new Event: the page may have put its own class there)
    var e;
    try { e = document.createEvent('Event'); e.initEvent('beforeunload', false, true); }
    catch (err) { e = new Event('beforeunload', { cancelable: true }); }
    // BeforeUnloadEvent.returnValue is a string: a non-empty one asks
    var rv = '';
    try {
      Object.defineProperty(e, 'returnValue', {
        configurable: true,
        get: function () { return rv; },
        set: function (v) { rv = v === undefined || v === null ? '' : String(v); }
      });
    } catch (err) {}
    var ok = w.dispatchEvent(e);
    return !ok || e.defaultPrevented === true || said || (typeof rv === 'string' && rv !== '');
  } finally {
    if (typeof own === 'function') w.onbeforeunload = own;
  }
})()
)JS";
    ScriptResult result = evaluate(kFire, "<beforeunload>");
    return result.success && result.value == "true";
}

}  // namespace Zepra::WebCore
