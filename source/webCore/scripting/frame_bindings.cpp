// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file frame_bindings.cpp
 * @brief Windows of other frames, messages between them, and sandbox flags
 *        (see frame_bindings.hpp)
 */

#include "scripting/frame_bindings.hpp"
#include "scripting/dom_bindings.hpp"
#include "scripting/media_bindings.hpp"
#include "scripting/page_url.hpp"
#include "scripting/platform_apis_realm.hpp"
#include "scripting/script_context.hpp"
#include "scripting/web_storage.hpp"

#include "browser/dom.hpp"
#include "html/html_parser.hpp"
#include "nxmedia/media_element.h"

#include "runtime/execution/js_error.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/objects/object_operations.hpp"
#include "runtime/objects/proxy.hpp"
#include "runtime/objects/well_known_symbols.hpp"

#include <algorithm>
#include <cctype>
#include <exception>
#include <functional>
#include <iterator>
#include <optional>
#include <unordered_map>
#include <utility>

namespace Zepra::WebCore {

using namespace Zepra::Runtime;

namespace {

Value str(const std::string& text) { return Value::string(collectable(new String(text))); }

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

using Args = std::vector<Value>;

std::string argText(const Args& args, size_t index) {
    return index < args.size() ? args[index].toString() : std::string("undefined");
}

/// An accessor scripts may define again
void defineAccessor(Object* target, const std::string& name, NativeFn getter, NativeFn setter = nullptr) {
    PropertyDescriptor desc;
    desc.getter = Value::object(createNativeFunction("get " + name, std::move(getter), 0));
    if (setter) desc.setter = Value::object(createNativeFunction("set " + name, std::move(setter), 1));
    desc.attributes = PropertyAttribute::Enumerable | PropertyAttribute::Configurable;
    target->defineProperty(name, desc);
}

/// WebIDL [Replaceable]: writing it makes it a plain property
void defineReplaceable(Object* target, const std::string& name, NativeFn getter) {
    defineAccessor(target, name, std::move(getter), [target, name](Context*, const Args& args) -> Value {
        PropertyDescriptor desc;
        desc.value = args.empty() ? Value::undefined() : args[0];
        target->defineProperty(name, desc);
        return Value::undefined();
    });
}

void defineMethod(Object* target, const std::string& name, size_t arity, NativeFn fn) {
    PropertyDescriptor desc;
    desc.value = Value::object(createNativeFunction(name, std::move(fn), arity));
    target->defineProperty(name, desc);
}

/// The page whose script called the native function that runs now
ScriptContext* callingPage(ScriptContext& home) {
    VM* vm = home.vm() ? home.vm()->incumbent() : nullptr;
    auto* page = vm ? static_cast<ScriptContext*>(vm->embedder()) : nullptr;
    return page ? page : &home;
}

/// A pipe end in script's hands: MessagePort keeps it, and can do nothing with it
class PortEndObject final : public Object {
public:
    explicit PortEndObject(PortRef r) : ref(std::move(r)) {}
    const PortRef ref;
};

PortEndObject* portEnd(const Args& args, size_t index) {
    return index < args.size() && args[index].isObject() ? dynamic_cast<PortEndObject*>(args[index].asObject()) : nullptr;
}

/// "a", "b" ... to a list of an array's elements
std::vector<Object*> objectsOf(const Value& list) {
    std::vector<Object*> out;
    if (!list.isObject()) return out;
    for (const Value& item : Ops::listFromArrayLike(list)) {
        if (item.isObject()) out.push_back(item.asObject());
    }
    return out;
}

bool isPortObject(Object* object) {
    // (what the shim's transfer list let through is a port or an ArrayBuffer)
    return object->objectType() != ObjectType::ArrayBuffer;
}

const char* const kWindowKeys[] = {"window", "self", "location", "close", "closed", "focus", "blur", "frames",
                                   "length", "top", "opener", "parent", "postMessage"};

bool isWindowMethod(const std::string& key) {
    return key == "close" || key == "focus" || key == "blur" || key == "postMessage";
}

/// The keys that read as undefined instead of throwing, so that a promise may
/// resolve with a WindowProxy and the like (HTML 7.2.1.3.3)
bool readsUndefined(const std::string& key) {
    return key == "then" || key == symbolPropertyKey(WellKnownSymbols::ToStringTag) ||
           key == symbolPropertyKey(WellKnownSymbols::HasInstance) ||
           key == symbolPropertyKey(WellKnownSymbols::IsConcatSpreadable);
}

std::optional<uint32_t> asIndex(const std::string& key) {
    if (key.empty() || key.size() > 9 || (key.size() > 1 && key[0] == '0')) return std::nullopt;
    uint32_t index = 0;
    for (char c : key) {
        if (c < '0' || c > '9') return std::nullopt;
        index = index * 10 + static_cast<uint32_t>(c - '0');
    }
    return index;
}

} // namespace

FrameSandbox parseFrameSandbox(const std::string& attribute, const FrameSandbox& around) {
    std::vector<std::string> tokens;
    std::string token;
    for (char c : attribute + " ") {
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r' && c != '\f') {
            token += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        } else if (!token.empty()) {
            tokens.push_back(std::move(token));
            token.clear();
        }
    }
    const auto allows = [&](const char* name) { return std::find(tokens.begin(), tokens.end(), name) != tokens.end(); };
    FrameSandbox flags;
    flags.active = true;
    flags.opaqueOrigin = around.opaqueOrigin || !allows("allow-same-origin");
    flags.scripts = around.scripts || !allows("allow-scripts");
    flags.forms = around.forms || !allows("allow-forms");
    flags.popups = around.popups || !allows("allow-popups");
    flags.modals = around.modals || !allows("allow-modals");
    // (allow-top-navigation allows it with a user's gesture too)
    flags.topNavigation = around.topNavigation || !allows("allow-top-navigation");
    flags.topNavigationByUser = around.topNavigationByUser ||
                                (!allows("allow-top-navigation") && !allows("allow-top-navigation-by-user-activation"));
    return flags;
}

// ============================================================================
// WindowProxy
// ============================================================================

/// The WindowProxy of a frame (HTML 7.2.3): see frame_bindings.hpp
class WindowProxy final : public Proxy {
public:
    explicit WindowProxy(FrameId frame) : frame(frame) {}

    const FrameId frame;
    Object* window = nullptr;     // the last one the frame showed, until its page is destroyed
    uint32_t windowRealm = 0;
    uint32_t shownRealm = 0;      // the same while the frame shows it, else 0
    std::string origin;           // the window's

    void trace(Tracer& tracer) const override {
        Proxy::trace(tracer);
        tracer.cell(window);
    }

protected:
    Object* destination() const override {
        VM* vm = VM::current();
        const uint32_t realm = vm ? vm->realm() : VM::realmOfNewFunctions();
        // The page's own scripts, and the browser itself
        if (window && (!realm || realm == shownRealm)) return window;
        if (!vm) vm = VM::ofRealm(realm);
        auto* page = vm ? static_cast<ScriptContext*>(vm->embedder()) : nullptr;
        FrameRealm* asking = page ? FrameRealm::of(*page) : nullptr;
        if (!asking) throw JSError("TypeError", "The window of a frame cannot be used here");
        return asking->behind(*this);
    }
};

/// The WindowProxies of one browser's frames: each lives as long as its frame
/// (and longer, while a script holds it)
struct FrameWindows {
    std::map<FrameId, WindowProxy*> proxies;
    RootTracer roots{[this](Tracer& tracer) { for (const auto& [_, proxy] : proxies) tracer.cell(proxy); }};
};

namespace {

/// Shared by the pages of a host, gone with the last of them
std::shared_ptr<FrameWindows> windowsOf(FrameHost* host) {
    static thread_local std::unordered_map<const FrameHost*, std::weak_ptr<FrameWindows>> known;
    std::weak_ptr<FrameWindows>& entry = known[host];
    std::shared_ptr<FrameWindows> windows = entry.lock();
    if (!windows) entry = windows = std::make_shared<FrameWindows>();
    return windows;
}

/// An iframe without srcdoc whose src is missing, empty or about:blank
bool startsBlank(const DOMElement& element, const std::string& baseUrl) {
    const bool inlineFrame = lower(element.tagName()) == "iframe";
    if (inlineFrame && element.hasAttribute("srcdoc")) return false;
    const std::string src = element.getAttribute("src");
    if (src.empty()) return true;
    const PageUrl url = PageUrl::resolve(baseUrl, src);
    return !url.valid || (url.protocol == "about:" && url.pathname == "blank");
}

} // namespace

// ============================================================================
// FrameRealm
// ============================================================================

FrameRealm::FrameRealm(ScriptContext& page, FrameHost* host, FrameId frame, const FrameSandbox& sandbox)
    : page_(page), host_(host), frame_(frame), sandbox_(sandbox), windows_(windowsOf(host)) {}

FrameRealm::~FrameRealm() = default;

void FrameRealm::release() {
    if (own_ && own_->windowRealm == realm_) {
        own_->window = nullptr;
        own_->windowRealm = own_->shownRealm = 0;
    }
    own_ = nullptr;
}

FrameRealm* FrameRealm::of(const ScriptContext& page) { return page.frames_.get(); }

WindowProxy* FrameRealm::proxyOf(FrameId target) {
    if (own_ && target == frame_) return own_;
    auto& proxies = windows_->proxies;
    if (auto found = proxies.find(target); found != proxies.end()) return found->second;
    for (auto it = proxies.begin(); it != proxies.end();) it = host_->alive(it->first) ? std::next(it) : proxies.erase(it);
    auto* proxy = new WindowProxy(target);
    proxies.emplace(target, proxy);
    return proxy;
}

void FrameRealm::showWindow() {
    DOMBindings* dom = page_.domBindings();
    if (!dom || !page_.vm() || discarded_ || own_ || !nested()) return;
    WindowProxy* proxy = proxyOf(frame_);
    own_ = proxy;
    proxy->window = dom->window();
    proxy->gcWrite(proxy->window);
    realm_ = proxy->windowRealm = proxy->shownRealm = page_.vm()->realm();
    noteOrigin();
    dom->setWindowProxy(proxy);
    page_.vm()->setGlobalThis(proxy);
}

void FrameRealm::noteOrigin() {
    if (!active()) return;
    lastOrigin_ = origin();
    if (own_ && own_->windowRealm == realm_) own_->origin = lastOrigin_;
}

Object* FrameRealm::behind(const WindowProxy& proxy) {
    const FrameId target = proxy.frame;
    if (host_->alive(target)) {
        if (!reaches(target)) return crossOriginWindow(target).asObject();
        ScriptContext* shown = host_->contextOf(target);
        if (shown && shown->domBindings() && !shown->discarded()) {
            if (shown != &page_) {
                shown->noteShared();
                page_.noteShared();
            }
            return shown->domBindings()->window();
        }
    }
    // The frame is gone: the last window stays for the scripts that could reach it
    if (proxy.window) {
        if ((realm_ && proxy.windowRealm == realm_) || (proxy.origin != "null" && proxy.origin == origin())) return proxy.window;
    }
    return crossOriginWindow(target).asObject();
}

void FrameRealm::trace(Tracer& tracer) const {
    tracer.cell(own_);
    for (const auto& [_, remote] : remotes_) {
        tracer.cell(remote.window);
        tracer.cell(remote.location);
        for (const auto& [name, fn] : remote.functions) tracer.cell(fn);
    }
}

void FrameRealm::discard() {
    // (the origin is the one noted last: the browser may already give the next document's)
    discarded_ = true;
    if (own_ && own_->shownRealm == realm_) own_->shownRealm = 0;
}

std::string FrameRealm::origin() const {
    if (!active()) return lastOrigin_;
    return sandbox_.opaqueOrigin ? "null" : host_->originOf(frame_);
}

bool FrameRealm::reaches(FrameId target) const {
    if (active()) return target == frame_ || host_->sameOrigin(frame_, target);
    // What the frame shows now may be of any origin: the old document's counts
    return lastOrigin_ != "null" && host_->originOf(target) == lastOrigin_;
}

void FrameRealm::inheritedUrls(std::string& originUrl, std::string& baseUrl) const {
    originUrl = host_->originUrlOf(frame_);
    baseUrl = host_->fallbackBaseOf(frame_);
    const bool known = !originUrl.empty();
    if (!known) {
        const FrameId parent = host_->parentOf(frame_);
        ScriptContext* around = parent ? host_->contextOf(parent) : nullptr;
        if (around && around != &page_) {
            originUrl = around->originUrl();
            baseUrl = around->baseUrl();
        }
    }
    // The page around may not be the one that made this document: the origin
    // the browser gave it decides
    const std::string own = origin();
    if (!sandbox_.opaqueOrigin && own != "null" && PageUrl::parse(originUrl).origin() != PageUrl::parse(own).origin()) {
        originUrl = own + "/";
        if (!known) baseUrl.clear();
    }
    if (baseUrl.empty()) baseUrl = originUrl;
}

Value FrameRealm::windowFor(FrameId target) {
    if (!target || !host_->alive(target)) return Value::null();
    if (target == frame_ && !discarded_) return Value::object(page_.domBindings()->windowProxy());
    if (host_->parentOf(target) || !reaches(target)) return Value::object(proxyOf(target));
    ScriptContext* other = host_->contextOf(target);
    if (!other || !other->domBindings()) return Value::null();
    if (other != &page_) {
        other->noteShared();
        page_.noteShared();
    }
    return Value::object(other->domBindings()->window());
}

Value FrameRealm::documentFor(FrameId target) {
    if (!target || !host_->alive(target) || !reaches(target)) return Value::null();
    ScriptContext* other = host_->contextOf(target);
    if (!other || !other->domBindings()) return Value::null();
    if (other != &page_) {
        other->noteShared();
        page_.noteShared();
    }
    return other->domBindings()->documentObject();
}

bool FrameRealm::frameAt(uint32_t index, Value& out) {
    if (!active()) return false;
    const std::vector<FrameId> children = host_->childrenOf(frame_);
    if (index >= children.size()) return false;
    out = windowFor(children[index]);
    return !out.isNull();
}

bool FrameRealm::frameByName(const std::string& name, Value& out) {
    if (name.empty() || !active()) return false;
    for (FrameId child : host_->childrenOf(frame_)) {
        if (host_->nameOf(child) != name) continue;
        // A name another origin's document gave itself is not told (HTML
        // 7.2.2.3); the element's own is the page's
        if (!reaches(child)) {
            const DOMElement* element = host_->elementOf(child);
            if (!element || element->getAttribute("name") != name) continue;
        }
        out = windowFor(child);
        return !out.isNull();
    }
    return false;
}

FrameId FrameRealm::frameNamed(const std::string& target) const {
    if (!active()) return 0;
    const std::string keyword = lower(target);
    if (keyword.empty() || keyword == "_self") return frame_;
    if (keyword == "_blank") return 0;
    if (keyword == "_top") return host_->topOf(frame_);
    if (keyword == "_parent") {
        const FrameId parent = host_->parentOf(frame_);
        return parent ? parent : frame_;
    }
    if (host_->nameOf(frame_) == target) return frame_;
    // This frame's own tree first, then the rest of the page. A frame is found
    // when it, or one around it, is of this origin, or this one is around it
    std::function<FrameId(FrameId, bool)> search = [&](FrameId at, bool familiar) -> FrameId {
        for (FrameId child : host_->childrenOf(at)) {
            const bool known = familiar || child == frame_ || reaches(child);
            if (known && host_->nameOf(child) == target) return child;
            if (FrameId found = search(child, known)) return found;
        }
        return 0;
    };
    if (FrameId found = search(frame_, true)) return found;
    const FrameId top = host_->topOf(frame_);
    if (!top || top == frame_) return 0;
    const bool known = reaches(top);
    if (known && host_->nameOf(top) == target) return top;
    return search(top, known);
}

void FrameRealm::navigate(FrameId target, const std::string& text, bool replace) {
    if (!active()) return;
    const PageUrl url = PageUrl::resolve(page_.baseUrl(), text);
    if (!url.valid) page_.domBindings()->raise("SyntaxError", "'" + text + "' is not a valid URL.");
    if (!target || !host_->alive(target)) return;
    // Script in the address would run as the target's own
    if (url.protocol == "javascript:" && !reaches(target)) return;
    // To another place in the document the frame shows: nothing loads
    if (url.hasFragment && !url.protocol.empty()) {
        bool within = false;
        for (FrameId f = target; f && !within; f = host_->parentOf(f)) within = f == frame_;
        // (what a sandbox forbids, or leaves to the user's clicks, the browser decides)
        const bool sandboxed = sandbox_.active && !within && (target != host_->topOf(frame_) || sandbox_.topNavigation);
        ScriptContext* shown = within || (reaches(target) && !sandboxed) ? host_->contextOf(target) : nullptr;
        if (shown && PageUrl::parse(shown->pageUrl()).withoutFragment() == url.withoutFragment()) {
            shown->navigateToFragment(url.href(), replace);
            return;
        }
    }
    if (host_->navigate(frame_, target, url.href(), replace) == NavigationAnswer::Sandboxed) {
        page_.domBindings()->raise("SecurityError", "The frame is sandboxed and may not navigate " +
                                                    std::string(target == host_->topOf(frame_) ? "the page around it."
                                                                                               : "this frame."));
    }
}

void FrameRealm::refuse() const {
    page_.domBindings()->raise("SecurityError", "Blocked a frame with origin \"" + origin() +
                                                "\" from accessing a cross-origin frame.");
}

void FrameRealm::install() {
    DOMBindings* dom = page_.domBindings();
    if (!dom) return;
    Object* window = dom->window();
    noteOrigin();

    defineReplaceable(window, "parent", [this](Context*, const Args&) -> Value {
        if (!active()) return Value::null();
        const FrameId parent = host_->parentOf(frame_);
        return windowFor(parent ? parent : frame_);
    });
    defineAccessor(window, "top", [this](Context*, const Args&) -> Value {
        return active() ? windowFor(host_->topOf(frame_)) : Value::null();
    });
    defineReplaceable(window, "frames", [dom](Context*, const Args&) -> Value { return Value::object(dom->windowProxy()); });
    defineReplaceable(window, "length", [this](Context*, const Args&) -> Value {
        return Value::number(active() ? static_cast<double>(host_->childrenOf(frame_).size()) : 0);
    });
    defineAccessor(window, "closed", [this](Context*, const Args&) -> Value { return Value::boolean(!host_->alive(frame_)); });
    defineAccessor(window, "name", [this](Context*, const Args&) -> Value {
        return str(active() ? host_->nameOf(frame_) : std::string());
    }, [this](Context*, const Args& args) -> Value {
        if (!active()) return Value::undefined();
        const std::string name = argText(args, 0);
        noteElementName(name);
        host_->setName(frame_, name);
        return Value::undefined();
    });
    defineAccessor(window, "frameElement", [this](Context*, const Args&) -> Value {
        const FrameId parent = host_->parentOf(frame_);
        if (!parent || !active() || !reaches(parent)) return Value::null();
        DOMElement* element = host_->elementOf(frame_);
        if (!element) return Value::null();
        ScriptContext* around = host_->contextOf(parent);
        if (!around || !around->domBindings()) return Value::null();
        around->noteShared();
        page_.noteShared();
        return around->domBindings()->wrap(element);
    });
    defineReplaceable(window, "origin", [this](Context*, const Args&) -> Value { return str(origin()); });
    defineMethod(window, "focus", 0, [this](Context*, const Args&) -> Value {
        if (active()) host_->focus(frame_);
        return Value::undefined();
    });
    // Refused to an opaque origin, else the areas there are
    for (const char* name : {"localStorage", "sessionStorage"}) {
        const Value area = window->get(name);
        auto* getter = createNativeFunction(std::string("get ") + name, [this, area](Context*, const Args&) -> Value {
            if (page_.opaqueOrigin()) {
                page_.domBindings()->raise("SecurityError", "Failed to read a storage property from 'Window': access is "
                                                            "denied for this document.");
            }
            return area;
        }, 0);
        if (area.isObject()) getter->retain(area.asObject());
        PropertyDescriptor desc;
        desc.getter = Value::object(getter);
        desc.attributes = PropertyAttribute::Enumerable | PropertyAttribute::Configurable;
        window->defineProperty(name, desc);
    }

    DOMBindings::FrameHooks hooks;
    hooks.window = [this](DOMElement* element) {
        return !active() ? Value::null() : windowFor(host_->frameOf(element));
    };
    hooks.document = [this](DOMElement* element) {
        return !active() ? Value::null() : documentFor(host_->frameOf(element));
    };
    hooks.at = [this](uint32_t index, Value& out) { return frameAt(index, out); };
    hooks.named = [this](const std::string& name, Value& out) { return frameByName(name, out); };
    hooks.inserted = [this](DOMElement* element) {
        if (!active()) return;
        if (const FrameId inner = host_->frameOf(element)) {
            host_->sourceSet(inner);
            fireInitialLoad(element, inner);
        }
    };
    hooks.sourceSet = [this](DOMElement* element) {
        if (!active()) return;
        if (const FrameId inner = host_->frameOf(element)) host_->sourceSet(inner);
    };
    hooks.placed = [this] { return !discarded_ && page_.isInPlace(); };
    hooks.place = [this](const std::function<void()>& work) {
        if (!discarded_) page_.inPlace(work);
    };
    hooks.focused = [this](DOMElement* element) {
        if (!active()) return;
        // Focus on a frame's element is focus for the page in it
        const std::string tag = lower(element->tagName());
        const FrameId inner = tag == "iframe" || tag == "frame" ? host_->frameOf(element) : 0;
        host_->focus(inner ? inner : frame_);
    };
    dom->setFrameHooks(std::move(hooks));
    dom->setCookieUrlSource([this]() -> std::string {
        if (discarded_) return {};   // (a document without a window has no cookies)
        if (page_.opaqueOrigin()) {
            page_.domBindings()->raise("SecurityError", "Failed to use the 'cookie' property of 'Document': The document "
                                                        "is sandboxed or has no origin.");
        }
        return page_.originUrl();
    });
    dom->setCookieInitiatorSource([this](const std::string& url) { return host_->cookieInitiatorOf(frame_, url); });
}

void FrameRealm::fireInitialLoad(DOMElement* element, FrameId inner) {
    if (!startsBlank(*element, page_.baseUrl()) || !host_->initialLoadFired(inner)) return;
    page_.domBindings()->fireEvent(element, "load", false, false);
}

// ----------------------------------------------------------------------------
// The WindowProxy and Location of a frame of another origin
// ----------------------------------------------------------------------------

Value FrameRealm::crossOriginWindow(FrameId target) {
    Remote& remote = remotes_[target];
    if (!remote.window) remote.window = makeProxy(target, false);
    return Value::object(remote.window);
}

Value FrameRealm::crossOriginLocation(FrameId target) {
    Remote& remote = remotes_[target];
    if (!remote.location) remote.location = makeProxy(target, true);
    return Value::object(remote.location);
}

Object* FrameRealm::function(FrameId target, bool location, const std::string& name) {
    Object*& fn = remotes_[target].functions[(location ? "location." : "") + name];
    if (fn) return fn;
    const auto make = [&](size_t arity, NativeFn body) { fn = createNativeFunction(name, std::move(body), arity); };
    if (location) {
        const bool replace = name == "replace";   // else "set href"
        make(1, [this, target, replace](Context*, const Args& args) -> Value {
            navigate(target, argText(args, 0), replace);
            return Value::undefined();
        });
    } else if (name == "postMessage") {
        make(1, [this, target](Context*, const Args& args) -> Value {
            callingPage(page_)->postMessageTo([this, target] {
                return host_->alive(target) ? host_->contextOf(target) : nullptr;
            }, args);
            return Value::undefined();
        });
    } else if (name == "focus") {
        make(0, [this, target](Context*, const Args&) -> Value {
            if (active() && host_->alive(target)) host_->focus(target);
            return Value::undefined();
        });
    } else if (name == "set location") {
        make(1, [this, target](Context*, const Args& args) -> Value {
            navigate(target, argText(args, 0), false);
            return Value::undefined();
        });
    } else if (name.compare(0, 4, "get ") == 0) {
        const std::string key = name.substr(4);
        make(0, [this, target, key](Context*, const Args&) -> Value {
            if (key == "location") return crossOriginLocation(target);
            if (key == "closed") return Value::boolean(!host_->alive(target));
            if (key == "opener") return Value::null();
            if (!host_->alive(target)) return key == "length" ? Value::number(0) : Value::null();
            if (key == "length") return Value::number(static_cast<double>(host_->childrenOf(target).size()));
            if (key == "top") return windowFor(host_->topOf(target));
            if (key == "parent") {
                const FrameId parent = host_->parentOf(target);
                return windowFor(parent ? parent : target);
            }
            return windowFor(target);   // window, self, frames
        });
    } else {
        make(0, [](Context*, const Args&) -> Value { return Value::undefined(); });   // close, blur
    }
    return fn;
}

bool FrameRealm::describe(FrameId target, bool location, const std::string& key, PropertyDescriptor& out) {
    out = PropertyDescriptor();
    out.attributes = PropertyAttribute::Configurable;
    if (location) {
        if (key == "href") {
            out.accessor = true;
            out.setter = Value::object(function(target, true, "set href"));
            return true;
        }
        if (key == "replace") {
            out.value = Value::object(function(target, true, "replace"));
            return true;
        }
        return readsUndefined(key);
    }
    if (const auto index = asIndex(key)) {
        if (!host_->alive(target)) return false;
        const std::vector<FrameId> children = host_->childrenOf(target);
        if (*index >= children.size()) return false;
        out.value = windowFor(children[*index]);
        out.attributes = PropertyAttribute::Configurable | PropertyAttribute::Enumerable;
        return true;
    }
    if (isWindowMethod(key)) {
        out.value = Value::object(function(target, false, key));
        return true;
    }
    if (std::find(std::begin(kWindowKeys), std::end(kWindowKeys), key) != std::end(kWindowKeys)) {
        out.accessor = true;
        out.getter = Value::object(function(target, false, "get " + key));
        if (key == "location") out.setter = Value::object(function(target, false, "set location"));
        return true;
    }
    if (readsUndefined(key)) return true;
    // Its child frames, by the names their documents share with it
    if (!Ops::isSymbolKey(key) && !key.empty() && host_->alive(target)) {
        for (FrameId child : host_->childrenOf(target)) {
            if (host_->nameOf(child) != key || !host_->sameOrigin(target, child)) continue;
            out.value = windowFor(child);
            return true;
        }
    }
    return false;
}

Object* FrameRealm::makeProxy(FrameId target, bool location) {
    // The empty target keeps the engine's checks on proxies satisfied: every
    // property told is configurable, and the object extensible
    auto* empty = new Object();
    empty->setNullPrototype();
    auto* handler = new Object();
    handler->setNullPrototype();
    const auto trap = [&](const char* name, size_t arity, NativeFn fn) {
        handler->set(name, Value::object(createNativeFunction(name, std::move(fn), arity)));
    };
    const auto keyOf = [](const Args& args) { return args.size() > 1 ? Ops::toPropertyKey(args[1]) : std::string(); };

    trap("get", 3, [this, target, location, keyOf](Context*, const Args& args) -> Value {
        PropertyDescriptor found;
        if (!describe(target, location, keyOf(args), found)) refuse();
        if (!found.isAccessorDescriptor()) return found.value;
        if (found.getter.isUndefined()) refuse();
        return page_.vm()->call(static_cast<Function*>(found.getter.asObject()), Value::undefined(), {});
    });
    trap("set", 4, [this, target, location, keyOf](Context*, const Args& args) -> Value {
        PropertyDescriptor found;
        if (!describe(target, location, keyOf(args), found) || found.setter.isUndefined()) refuse();
        page_.vm()->call(static_cast<Function*>(found.setter.asObject()), Value::undefined(),
                         {args.size() > 2 ? args[2] : Value::undefined()});
        return Value::boolean(true);
    });
    trap("has", 2, [this, target, location, keyOf](Context*, const Args& args) -> Value {
        PropertyDescriptor found;
        if (!describe(target, location, keyOf(args), found)) refuse();
        return Value::boolean(true);
    });
    trap("getOwnPropertyDescriptor", 2, [this, target, location, keyOf](Context*, const Args& args) -> Value {
        PropertyDescriptor found;
        if (!describe(target, location, keyOf(args), found)) refuse();
        return Ops::fromPropertyDescriptor(found);
    });
    for (const char* name : {"deleteProperty", "defineProperty"}) {
        trap(name, 2, [this](Context*, const Args&) -> Value { refuse(); });
    }
    trap("ownKeys", 1, [this, target, location](Context*, const Args&) -> Value {
        auto* keys = collectable(new Array());
        if (location) {
            keys->push(str("href"));
            keys->push(str("replace"));
        } else {
            const size_t children = host_->alive(target) ? host_->childrenOf(target).size() : 0;
            for (size_t i = 0; i < children; ++i) keys->push(str(std::to_string(i)));
            for (const char* key : kWindowKeys) keys->push(str(key));
        }
        keys->push(str("then"));
        for (uint32_t symbol : {WellKnownSymbols::ToStringTag, WellKnownSymbols::HasInstance,
                                WellKnownSymbols::IsConcatSpreadable}) {
            keys->push(Ops::keyToValue(symbolPropertyKey(symbol)));
        }
        return Value::object(keys);
    });
    trap("getPrototypeOf", 1, [](Context*, const Args&) -> Value { return Value::null(); });
    trap("setPrototypeOf", 2, [](Context*, const Args& args) -> Value {
        return Value::boolean(args.size() > 1 && args[1].isNull());
    });
    trap("isExtensible", 1, [](Context*, const Args&) -> Value { return Value::boolean(true); });
    trap("preventExtensions", 1, [](Context*, const Args&) -> Value { return Value::boolean(false); });
    return Proxy::create(empty, handler);
}

// ============================================================================
// ScriptContext: its frame
// ============================================================================

thread_local ScriptContext* ScriptContext::placed_ = nullptr;

void ScriptContext::setFrame(FrameHost* host, FrameId frame, const FrameSandbox& sandbox) {
    if (!host || !frame || frames_) return;
    frames_ = std::make_unique<FrameRealm>(*this, host, frame, sandbox);
    if (!vm_ || !domBindings_) return;   // initialize() installs them
    Entry entry(*this, true);
    frames_->showWindow();
    frames_->install();
    for (const char* name : {"window", "self", "globalThis"}) setWindowReference(name);
    updateOrigin();
}

FrameId ScriptContext::frameId() const { return frames_ ? frames_->frame() : 0; }

bool ScriptContext::scriptingDisabled() const { return frames_ && frames_->sandbox().scripts; }

const std::string& ScriptContext::originUrl() const { return originUrl_.empty() ? pageUrl_ : originUrl_; }

const std::string& ScriptContext::baseUrl() const { return fallbackBase_.empty() ? pageUrl_ : fallbackBase_; }

FrameId ScriptContext::frameNamed(const std::string& target) const { return frames_ ? frames_->frameNamed(target) : 0; }

std::string ScriptContext::originText() const {
    return frames_ ? frames_->origin() : PageUrl::parse(pageUrl_).origin();
}

// about:blank and about:srcdoc have the origin, and with it the storage, of
// the page that made them, and resolve addresses against that page's base URL
void ScriptContext::updateOrigin() {
    const bool hadFallback = !fallbackBase_.empty();
    const std::string before = storageOrigin_;
    fallbackBase_.clear();
    originUrl_.clear();
    opaqueOrigin_ = frames_ && frames_->sandbox().opaqueOrigin;
    if (frames_ && frames_->nested()) {
        if (pageUrl_.compare(0, 6, "about:") == 0) {
            frames_->inheritedUrls(originUrl_, fallbackBase_);
        } else if (pageUrl_.compare(0, 5, "blob:") == 0) {
            // Its origin comes from the page that made it, which the address
            // names; addresses in it do not resolve against that page
            std::string base;
            frames_->inheritedUrls(originUrl_, base);
        }
        // Storage only when it is that of the origin the browser gave the
        // frame (a local file has some without an origin others could name)
        const std::string own = PageUrl::parse(frames_->origin()).origin();
        if (PageUrl::parse(originUrl()).origin() != own || (own == "null" && storageOriginOf(originUrl()).empty())) {
            opaqueOrigin_ = true;
        }
    }
    if (frames_) frames_->noteOrigin();
    storageOrigin_ = opaqueOrigin_ ? std::string() : storageOriginOf(originUrl());
    if (sessionShared_ && storageOrigin_ != before) {
        sessionStorage_ = std::make_shared<StorageArea>();
        sessionShared_ = false;
    }
    // (document.baseURI reads it)
    if (vm_ && (hadFallback || !fallbackBase_.empty())) setGlobal("__baseUrl__", fallbackBase_);
    // The frames of one origin in a tab share its sessionStorage
    if (!frames_ || storageOrigin_.empty() || !frames_->nested()) return;
    FrameHost& host = frames_->host();
    for (FrameId f = host.parentOf(frames_->frame()); f; f = host.parentOf(f)) {
        ScriptContext* around = host.contextOf(f);
        if (!around || around == this || around->storageOrigin_ != storageOrigin_ || !around->sessionStorage_) continue;
        sessionStorage_ = around->sessionStorage_;
        sessionShared_ = true;
        break;
    }
}

void ScriptContext::inPlace(const std::function<void()>& work) {
    struct Placed {
        ScriptContext* const previous = placed_;
        explicit Placed(ScriptContext* page) { placed_ = page; }
        ~Placed() { placed_ = previous; }
    };
    if (isInPlace()) {
        work();
        return;
    }
    if (!placed_) {   // the browser called: it has the page in place
        Placed placed(this);
        work();
        return;
    }
    // Exceptions go round the browser's code
    std::exception_ptr failure;
    frames_->host().runIn(frames_->frame(), [&] {
        Placed placed(this);
        try {
            work();
        } catch (...) {
            failure = std::current_exception();
        }
    });
    if (failure) std::rethrow_exception(failure);
}

struct ScriptContext::Entry::Realm {
    explicit Realm(VM& vm) : scope(vm) {}
    VM::HostScope scope;
};

ScriptContext::Entry::Entry(ScriptContext& page, bool here) : page_(page), previous_(placed_) {
    if (page.vm_) realm_ = std::make_unique<Realm>(*page.vm_);
    ++page.entries_;
    if (page.frames_ && (here || !placed_)) placed_ = &page;
}

ScriptContext::Entry::~Entry() {
    placed_ = previous_;
    if (--page_.entries_ == 0 && page_.discarded_) page_.releaseServices();
}

void ScriptContext::setChildFramesLoading(std::function<bool()> loading) { childFramesLoading_ = std::move(loading); }

bool ScriptContext::loadEventBlocked() const {
    return pendingScriptCount() > 0 || !imageLoads_.empty() || (childFramesLoading_ && childFramesLoading_());
}

void ScriptContext::fireDelayedLoadEvent() {
    if (!loadEventDelayed_ || scriptsHeld() || loadEventBlocked()) return;
    loadEventDelayed_ = false;
    fireLoadEventNow();
}

void ScriptContext::fireFrameElementLoad(DOMElement* frameElement) {
    if (discarded_ || !domBindings_ || !domBindings_->isConnected(frameElement)) return;
    fireElementEvent(frameElement, "load");
    fireDelayedLoadEvent();
}

std::string ScriptContext::cookieInitiator() const {
    const std::string url = initiatorUrl();
    return frames_ && !discarded_ ? frames_->host().cookieInitiatorOf(frameId(), url) : url;
}

std::string ScriptContext::initiatorUrl() const {
    return opaqueOrigin_ ? "about:srcdoc" : originUrl();
}

void ScriptContext::setReferrer(const std::string& referrer) {
    referrer_ = referrer;
    if (domBindings_) domBindings_->setReferrer(referrer_);
}

void ScriptContext::holdScripts(bool hold) {
    held_ = hold || discarded_;
    if (vm_) vm_->holdJobs(held_);
}

void ScriptContext::releaseServices() {
    workerHost_.reset();
    eventSourceHost_.reset();
    webSocketRealm_.reset();
    platformRealm_.reset();
    indexedDbHost_.reset();
    if (mediaRegistry_) {
        for (const MediaRegistry::Entry& playing : mediaRegistry_->elements()) playing.media->pause();
    }
    parser_.reset();
    parserBlockingScript_.reset();
    parsePhase_ = ParsePhase::Idle;
    deferredScripts_.clear();
    orderedScripts_.clear();
    asyncScripts_.clear();
    fetchingScripts_.clear();
    xhrInFlight_.clear();
    pageFetches_.clear();
    imageLoads_.clear();
    pendingDynamicImports_.clear();
    for (Object* store : {callbackStore_, pendingScriptStore_}) {
        if (!store) continue;
        for (const std::string& key : store->getOwnPropertyNames()) store->deleteProperty(key);
    }
}

void ScriptContext::frameDiscarded() {
    if (discarded_) return;
    if (frames_) frames_->discard();
    discarded_ = true;
    held_ = true;
    if (vm_) vm_->closeJobs();
    timers_.clear();
    animationFrameQueue_.clear();
    messageTasks_.clear();
    domContentLoadedListeners_.clear();
    loadListeners_.clear();
    childFramesLoading_ = nullptr;
    loadEventDelayed_ = false;
    leavePipes();
    // The browser's side of the page is going: nothing of it is asked again
    scriptFetcher_ = nullptr;
    fetchHandler_ = nullptr;
    navigationHandler_ = nullptr;
    submitHandler_ = nullptr;
    linkHandler_ = nullptr;
    alertHandler_ = nullptr;
    confirmHandler_ = nullptr;
    promptHandler_ = nullptr;
    windowOpenHandler_ = nullptr;
    windowControlHandler_ = nullptr;
    activationQuery_ = nullptr;
    computedStyleSource_ = nullptr;
    pseudoStyleSource_ = nullptr;
    if (domBindings_) {
        domBindings_->setComputedStyleSource(nullptr);
        domBindings_->setPseudoElementStyleSource(nullptr);
        domBindings_->setPageGeometry(nullptr);
        domBindings_->setCssAnimations(nullptr, nullptr);
    }
    if (entries_ == 0) releaseServices();
}

// ============================================================================
// Navigation from another frame's script
// ============================================================================

bool ScriptContext::navigateForCaller(const std::string& url, NavigationKind kind) {
    if (!frames_) return false;
    // The Location of a document that is gone navigates nothing (HTML 7.2.4)
    if (!frames_->active()) return true;
    ScriptContext* caller = callingPage(*this);
    if (caller == this) return false;
    if (!caller->frames_ || !caller->frames_->active()) return true;
    if (kind == NavigationKind::Reload) {
        // (HTML has no sandbox check for reload(): the caller is not told)
        frames_->host().navigate(caller->frameId(), frameId(), pageUrl_, true);
        return true;
    }
    caller->frames_->navigate(frames_->frame(), url, kind != NavigationKind::Assign);
    return true;
}

void ScriptContext::navigateToFragment(const std::string& url, bool replace) {
    inPlace([&] {
        Entry entry(*this);
        navigateFromScript(url, replace ? NavigationKind::Replace : NavigationKind::Assign);
    });
    if (frames_) frames_->host().wake(frames_->frame());   // hashchange waits
}

// ============================================================================
// window.postMessage and MessagePorts between realms
// ============================================================================

void ScriptContext::postNativeTask(std::function<void()> task) {
    if (discarded_ || !vm_ || !callbackStore_) return;
    VM::HostScope realm(*vm_);
    const int id = nextMessageTaskId_++;
    callbackStore_->set("m" + std::to_string(id), Value::object(createNativeFunction("",
        [task = std::move(task)](Context*, const Args&) -> Value {
            task();
            return Value::undefined();
        }, 0)));
    messageTasks_.push_back(id);
    if (frames_) frames_->host().wake(frames_->frame());
}

void ScriptContext::leavePipes() {
    if (!messaging_) return;
    for (const auto& pipe : messaging_->pipes) {
        for (MessagePipe::Side& side : pipe->sides) {
            if (side.page != this) continue;
            side.page = nullptr;
            side.port = nullptr;
            side.closed = true;
            side.waiting.clear();
        }
    }
    messaging_->pipes.clear();
}

void ScriptContext::traceMessaging(Tracer& tracer) const {
    if (!messaging_) return;
    for (const Object* o : {messaging_->transferList, messaging_->detachPort, messaging_->receivePort, messaging_->fireMessage}) {
        tracer.cell(o);
    }
    for (const auto& pipe : messaging_->pipes) {
        for (const MessagePipe::Side& side : pipe->sides) if (side.page == this) tracer.cell(side.port);
    }
}

// A message for the port at one end of a pipe; it waits while the port is on
// its way to a realm
void ScriptContext::deliverToEnd(const PortRef& end, PortMessage message) {
    MessagePipe::Side& side = end.pipe->sides[end.side];
    if (side.closed) return;
    if (!side.page) {
        side.waiting.push_back(std::move(message));
        return;
    }
    side.page->postNativeTask([end, page = side.page, message = std::move(message)] {
        MessagePipe::Side& now = end.pipe->sides[end.side];
        if (now.page != page || !now.port) {   // moved on, or closed, meanwhile
            deliverToEnd(end, message);
            return;
        }
        Args args;
        Value deliver;
        const Value port = Value::object(now.port);
        {
            CellHeap::Hold hold;
            args = page->receive(message);
            deliver = page->vm_->getMember(port, "__deliver");
        }
        if (Ops::isCallable(deliver)) page->vm_->callTask(static_cast<Function*>(deliver.asObject()), port, args);
    });
}

// The message made in this realm: [data, ports]
std::vector<Value> ScriptContext::receive(const PortMessage& message) {
    std::vector<Value> ports;
    auto* list = collectable(new Array());
    for (const PortRef& end : message.ports) {
        const Value made = vm_->call(static_cast<Function*>(messaging_->receivePort), Value::undefined(),
                                     {Value::object(new PortEndObject(end))});
        ports.push_back(made);
        list->push(made);
    }
    return {deserializeInRealm(vm_, message.data, ports), Value::object(list)};
}

// StructuredSerializeWithTransfer: the message, and out of this realm the
// ports and buffers of the transfer list
PortMessage ScriptContext::sendable(const Value& data, const Value& transfer, const std::string& what) {
    std::vector<Object*> ports, buffers;
    for (Object* item : objectsOf(transfer)) (isPortObject(item) ? ports : buffers).push_back(item);
    PortMessage message;
    message.data = serializeForRealms(vm_, data, what, ports);
    for (Object* port : ports) {
        const Value end = vm_->call(static_cast<Function*>(messaging_->detachPort), Value::undefined(), {Value::object(port)});
        if (auto* made = end.isObject() ? dynamic_cast<PortEndObject*>(end.asObject()) : nullptr) message.ports.push_back(made->ref);
    }
    detachBuffers(buffers);
    return message;
}

void ScriptContext::detachBuffers(const std::vector<Object*>& buffers) {
    for (Object* buffer : buffers) {
        const Value detach = vm_->getMember(Value::object(buffer), "transfer");
        if (Ops::isCallable(detach)) vm_->call(static_cast<Function*>(detach.asObject()), Value::object(buffer), {});
    }
}

void ScriptContext::postMessageTo(const std::function<ScriptContext*()>& target, const Args& args) {
    static const std::string kWhat = "Failed to execute 'postMessage' on 'Window': ";
    if (args.empty()) throw JSError("TypeError", kWhat + "1 argument required, but only 0 present.");
    if (discarded_ || (frames_ && !frames_->active())) return;   // nobody is there to have sent it
    if (!messaging_ || !messaging_->transferList || !domBindings_) return;
    VM::HostScope realm(*vm_);
    CellHeap::Hold hold;
    // postMessage(message, targetOrigin, transfer) or (message, options)
    std::string wanted = "/";
    Value transfer;
    if (args.size() > 1 && !args[1].isNullOrUndefined() && !Ops::isObject(args[1])) {
        wanted = args[1].toString();
        if (args.size() > 2) transfer = args[2];
    } else if (args.size() > 1 && Ops::isObject(args[1])) {
        const Value origin = vm_->getMember(args[1], "targetOrigin");
        if (!origin.isUndefined()) wanted = origin.toString();
        transfer = vm_->getMember(args[1], "transfer");
    }
    WindowMessage message;
    if (wanted == "*") {
        message.anyOrigin = true;
    } else if (wanted == "/") {
        message.senderOrigin = true;
    } else {
        const PageUrl url = PageUrl::parse(wanted);
        if (!url.valid) {
            domBindings_->raise("SyntaxError", kWhat + "Invalid target origin '" + wanted + "' in a call to 'postMessage'.");
        }
        message.targetOrigin = url.origin();
        // (local files have no origin to compare; a page may name its own)
        if (message.targetOrigin == "null" && url.protocol == "file:" && pageUrl_.compare(0, 5, "file:") == 0) {
            message.targetOrigin.clear();
            message.senderOrigin = true;
        }
    }
    const Value list = vm_->call(static_cast<Function*>(messaging_->transferList), Value::undefined(),
                                 {transfer, str(kWhat)});
    message.message = sendable(args[0], list, kWhat);
    message.source = frameId();
    message.sourceOrigin = originText();
    ScriptContext* receiver = target();
    if (!receiver || receiver->discarded_) return;
    message.fromItself = receiver == this;
    if (!receiver->frames_ && !message.fromItself) return;
    receiver->acceptWindowMessage(std::move(message));
}

void ScriptContext::acceptWindowMessage(WindowMessage message) {
    postNativeTask([this, message = std::move(message)] {
        // The document the frame shows now must be the one that was meant
        const std::string origin = originText();
        const bool meant = message.anyOrigin ||
                           (message.senderOrigin ? message.fromItself || (origin != "null" && origin == message.sourceOrigin)
                                                 : origin != "null" && origin == message.targetOrigin);
        if (!meant || !messaging_ || !messaging_->fireMessage) return;
        Args args;
        {
            CellHeap::Hold hold;
            const Value source = message.fromItself ? Value::object(domBindings_->windowProxy())
                               : frames_            ? frames_->windowFor(message.source)
                                                    : Value::null();
            const std::vector<Value> made = receive(message.message);
            Ops::setIntegrityLevel(made[1].asObject(), true);   // FrozenArray
            args = {made[0], str(message.sourceOrigin), source, made[1]};
        }
        vm_->callTask(static_cast<Function*>(messaging_->fireMessage), Value::undefined(), args);
    });
}

void ScriptContext::installMessaging(Object* windowObj) {
    messaging_ = std::make_shared<MessagingRealm>();
    auto* ports = new Object();
    messaging_->fireMessage = createNativeFunction("", [this](Context*, const Args& args) -> Value {
        if (args.size() > 3) domBindings_->fireMessageEvent(args[0], args[1], args[2], args[3]);
        return Value::undefined();
    }, 4);
    // trust(event): a port's message event is the browser's
    defineMethod(ports, "trust", 1, [](Context*, const Args& args) -> Value {
        if (!args.empty() && args[0].isObject()) DOMBindings::markTrusted(args[0].asObject());
        return Value::undefined();
    });
    // hooks(transferList, detachPort, receivePort)
    defineMethod(ports, "hooks", 3, [this](Context*, const Args& args) -> Value {
        Object** const slots[] = {&messaging_->transferList, &messaging_->detachPort, &messaging_->receivePort};
        for (size_t i = 0; i < 3; ++i) {
            if (i < args.size() && Ops::isCallable(args[i])) *slots[i] = args[i].asObject();
        }
        return Value::undefined();
    });
    // pipe(): the two ends of a new one
    defineMethod(ports, "pipe", 0, [](Context*, const Args&) -> Value {
        auto pipe = std::make_shared<MessagePipe>();
        auto* ends = collectable(new Array());
        for (int side : {0, 1}) ends->push(Value::object(new PortEndObject({pipe, side})));
        return Value::object(ends);
    });
    // clone(data, transfer, what): a message for a port of this page. Its
    // ports go along as they are, its buffers move
    defineMethod(ports, "clone", 3, [this](Context*, const Args& args) -> Value {
        CellHeap::Hold hold;
        std::vector<Object*> listed, buffers;
        for (Object* item : objectsOf(args.size() > 1 ? args[1] : Value::undefined())) (isPortObject(item) ? listed : buffers).push_back(item);
        std::vector<Value> received;
        for (Object* port : listed) received.push_back(Value::object(port));
        const Value made = deserializeInRealm(vm_, serializeForRealms(vm_, args.empty() ? Value::undefined() : args[0],
                                                                      args.size() > 2 ? args[2].toString() : std::string(), listed),
                                              received);
        detachBuffers(buffers);
        return made;
    });
    // attach(end, port): the port is this realm's and takes what waited
    defineMethod(ports, "attach", 2, [this](Context*, const Args& args) -> Value {
        PortEndObject* end = portEnd(args, 0);
        if (!end || args.size() < 2 || !args[1].isObject() || discarded_) return Value::undefined();
        MessagePipe::Side& side = end->ref.pipe->sides[end->ref.side];
        side.page = this;
        side.port = args[1].asObject();
        auto& pipes = messaging_->pipes;
        if (std::find(pipes.begin(), pipes.end(), end->ref.pipe) == pipes.end()) pipes.push_back(end->ref.pipe);
        std::deque<PortMessage> waiting;
        waiting.swap(side.waiting);
        for (PortMessage& message : waiting) deliverToEnd(end->ref, std::move(message));
        return Value::undefined();
    });
    const auto leave = [this](const PortRef& ref, bool close) {
        MessagePipe::Side& side = ref.pipe->sides[ref.side];
        side.page = nullptr;
        side.port = nullptr;
        side.closed = side.closed || close;
        const MessagePipe::Side& other = ref.pipe->sides[1 - ref.side];
        if (other.page == this) return;
        auto& pipes = messaging_->pipes;
        pipes.erase(std::remove(pipes.begin(), pipes.end(), ref.pipe), pipes.end());
    };
    // detach(end): its port is on its way; close(end): the port is closed
    for (bool close : {false, true}) {
        defineMethod(ports, close ? "close" : "detach", 1, [leave, close](Context*, const Args& args) -> Value {
            if (PortEndObject* end = portEnd(args, 0)) leave(end->ref, close);
            return Value::undefined();
        });
    }
    // send(end, data, transfer): to the port at the other end;
    // put(end, data): to this end, from the port that was there
    defineMethod(ports, "send", 3, [this](Context*, const Args& args) -> Value {
        PortEndObject* end = portEnd(args, 0);
        if (!end) return Value::undefined();
        CellHeap::Hold hold;
        PortMessage message = sendable(args.size() > 1 ? args[1] : Value::undefined(),
                                       args.size() > 2 ? args[2] : Value::undefined(),
                                       "Failed to execute 'postMessage' on 'MessagePort': ");
        deliverToEnd({end->ref.pipe, 1 - end->ref.side}, std::move(message));
        return Value::undefined();
    });
    defineMethod(ports, "put", 3, [this](Context*, const Args& args) -> Value {
        if (PortEndObject* end = portEnd(args, 0)) {
            CellHeap::Hold hold;
            deliverToEnd(end->ref, sendable(args.size() > 1 ? args[1] : Value::undefined(),
                                            args.size() > 2 ? args[2] : Value::undefined(),
                                            "Failed to move a 'MessagePort': "));
        }
        return Value::undefined();
    });
    vm_->setGlobal("__zepraPorts", Value::object(ports));

    // Called by a script of any frame that has this window: the caller sends
    defineMethod(windowObj, "postMessage", 1, [this](Context*, const Args& args) -> Value {
        // A window whose document is gone stands for the one its frame shows
        callingPage(*this)->postMessageTo([this]() -> ScriptContext* {
            if (!discarded_) return this;
            if (!frames_) return nullptr;
            FrameHost& host = frames_->host();
            return host.alive(frameId()) ? host.contextOf(frameId()) : nullptr;
        }, args);
        return Value::undefined();
    });
}

} // namespace Zepra::WebCore
