// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

/**
 * @file location_bindings.cpp
 * @brief window.location and window.history over the page's URL
 *
 * `location` reads the URL the browser gave the page (setPageUrl) as the
 * URL Standard splits it, and writing it asks the browser to navigate: the
 * request goes to the navigation handler, which loads the page once the
 * running script task is over. A change of the fragment alone loads
 * nothing: the URL changes in place and `hashchange` fires on window.
 * history.pushState/replaceState change the URL the same way (same origin
 * only); they keep `history.state` and `history.length`. Each of them, and
 * each fragment navigation, is an entry of the document's session history:
 * history.back()/forward()/go() move between those entries as a task that
 * changes the URL and history.state and fires popstate (HTML 7.4.6.4, "update
 * document for history step application"), then hashchange when the fragment
 * changed. States are structured clones of the values given.
 *
 * In the browser the entries are the browser's (HistoryHost): those of a tab
 * and its frames are one list, which also has the documents before and after
 * this one. It is told of each entry, asked for the length and for steps, and
 * shows the entry a step leads to with showHistoryRecord(). Without it the
 * entries of this document are kept here, and a step that leaves it is not made.
 */

#include "scripting/script_context.hpp"
#include "scripting/dom_bindings.hpp"
#include "scripting/page_url.hpp"
#include "scripting/platform_apis_realm.hpp"

#include "runtime/execution/js_error.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"

#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace Zepra::WebCore {

using namespace Zepra::Runtime;

namespace {

Value str(const std::string& text) { return Value::string(Zepra::Runtime::collectable(new String(text))); }

std::string argText(const std::vector<Value>& args, size_t index) {
    return index < args.size() ? args[index].toString() : std::string("undefined");
}

void defineAccessor(Object* target, const std::string& name, NativeFn getter, NativeFn setter) {
    PropertyDescriptor desc;
    desc.getter = Value::object(createNativeFunction("get " + name, std::move(getter), 0));
    if (setter) desc.setter = Value::object(createNativeFunction("set " + name, std::move(setter), 1));
    desc.attributes = PropertyAttribute::Enumerable;
    target->defineProperty(name, desc);
}

// location's members are unforgeable; history's may be replaced (routers and
// analytics wrap pushState)
void defineMethod(Object* target, const std::string& name, size_t arity, NativeFn fn, bool replaceable = false) {
    PropertyDescriptor desc;
    desc.value = Value::object(createNativeFunction(name, std::move(fn), arity));
    desc.attributes = PropertyAttribute::Enumerable;
    if (replaceable) desc.attributes = desc.attributes | PropertyAttribute::Writable | PropertyAttribute::Configurable;
    target->defineProperty(name, desc);
}

// The DOMException browsers throw for a URL that does not parse
[[noreturn]] void throwBadUrl(DOMBindings* page, const std::string& url) {
    const std::string message = "'" + url + "' is not a valid URL.";
    if (page) page->raise("SyntaxError", message);
    throw JSError("SyntaxError", message);
}

std::string stripLeading(const std::string& text, char c) {
    return !text.empty() && text[0] == c ? text.substr(1) : text;
}

} // namespace

void ScriptContext::navigateFromScript(const std::string& url, NavigationKind kind) {
    PageUrl current = PageUrl::parse(pageUrl_);
    PageUrl next = PageUrl::parse(url);
    if (kind != NavigationKind::Reload && current.valid && next.valid && next.hasFragment &&
        current.withoutFragment() == next.withoutFragment()) {
        // Navigating to a fragment: nothing loads
        moveToFragment(current.href(), next.href(), kind == NavigationKind::Replace || navigationReplaces());
        return;
    }
    if (navigationHandler_) navigationHandler_({kind == NavigationKind::Reload ? pageUrl_ : url, kind});
}

void ScriptContext::moveToFragment(const std::string& oldUrl, const std::string& newUrl, bool replace) {
    if (oldUrl == newUrl) return;
    // A new session history entry without a state (location.replace(): the
    // current one)
    ensureHistoryEntry();
    setPageUrl(newUrl);
    commitHistoryEntry(newUrl, Value::null(), nullptr, !replace);
    if (navigationHandler_) navigationHandler_({newUrl, NavigationKind::SameDocument});
    scheduleTimer(nextTimerId_++, [this, oldUrl, newUrl] {
        if (!domBindings_) return;
        // The document's entry changed: popstate, with the new entry's
        // (null) state, then hashchange, as browsers fire them
        runTask([this] { domBindings_->fireEvent(nullptr, "popstate", false, false, {{"state", Value::null()}}); },
                "popstate listener");
        if (!domBindings_) return;
        runTask([this, oldUrl, newUrl] {
            domBindings_->fireEvent(nullptr, "hashchange", false, false,
                                    {{"oldURL", str(oldUrl)}, {"newURL", str(newUrl)}});
        }, "hashchange listener");
    }, 0, false);
}

bool ScriptContext::navigationReplaces() const {
    return historyHost_ && !completelyLoaded_ && !(activationQuery_ && activationQuery_(false));
}

void ScriptContext::ensureHistoryEntry() {
    if (historyHost_ || !historyEntries_.empty() || !historyObject_) return;
    if (!historyStates_) historyStates_ = Zepra::Runtime::collectable(new Object());
    historyEntries_.push_back({pageUrl_, nextHistoryEntryId_++});
    historyIndex_ = 0;
    historyStates_->set(std::to_string(historyEntries_[0].id), historyObject_->get("state"));
}

void ScriptContext::commitHistoryEntry(const std::string& url, const Value& state,
                                       const std::shared_ptr<const void>& serialized, bool push) {
    if (historyHost_) {
        historyHost_.commit({url, serialized, manualScroll_}, push);
        if (historyObject_) historyObject_->set("state", state);
        return;
    }
    ensureHistoryEntry();
    if (historyEntries_.empty()) return;
    if (push) {
        // The entries ahead of the current one are gone (HTML 7.4.6.1)
        while (historyEntries_.size() > historyIndex_ + 1) {
            historyStates_->deleteProperty(std::to_string(historyEntries_.back().id));
            historyEntries_.pop_back();
            if (historyLength_ > 1) historyLength_--;
        }
        historyEntries_.push_back({url, nextHistoryEntryId_++});
        historyIndex_ = historyEntries_.size() - 1;
        historyLength_++;
    } else {
        historyEntries_[historyIndex_].url = url;
    }
    historyStates_->set(std::to_string(historyEntries_[historyIndex_].id), state);
    historyObject_->set("state", state);
}

bool ScriptContext::canTraverseHistory(int delta) const {
    if (delta == 0 || historyEntries_.empty()) return false;
    const long target = (long)historyIndex_ + pendingHistorySteps_ + delta;
    return target >= 0 && target < (long)historyEntries_.size();
}

bool ScriptContext::traverseHistory(int delta) {
    if (historyHost_) {
        historyHost_.traverse(delta);
        return true;
    }
    if (!canTraverseHistory(delta) || !domBindings_) return false;
    // Traversal is a task: the script that asked sees the old URL until it
    // is over. Steps asked for before that add up (back(); back()).
    pendingHistorySteps_ += delta;
    scheduleTimer(nextTimerId_++, [this, delta] {
        pendingHistorySteps_ -= delta;
        const long target = (long)historyIndex_ + delta;
        // The entries may have changed since (a pushState in between)
        if (!domBindings_ || !historyObject_ || target < 0 || target >= (long)historyEntries_.size()) return;
        historyIndex_ = (size_t)target;
        showHistoryEntry(std::string(historyEntries_[historyIndex_].url),
                         historyStates_->get(std::to_string(historyEntries_[historyIndex_].id)));
    }, 0, false);
    return true;
}

void ScriptContext::showHistoryEntry(const std::string& newUrl, const Value& state) {
    const std::string oldUrl = pageUrl_;
    if (newUrl != oldUrl) {
        setPageUrl(newUrl);
        if (navigationHandler_) navigationHandler_({newUrl, NavigationKind::SameDocument});
    }
    if (!historyObject_ || !domBindings_) return;
    // (a listener may replace history.state)
    GCRoot<Object> rootedState(state.isObject() ? state.asObject() : nullptr);
    historyObject_->set("state", state);
    runTask([this, state] { domBindings_->fireEvent(nullptr, "popstate", false, false, {{"state", state}}); },
            "popstate listener");
    if (!domBindings_) return;
    const PageUrl before = PageUrl::parse(oldUrl), after = PageUrl::parse(newUrl);
    if (before.hash() != after.hash() && before.withoutFragment() == after.withoutFragment()) {
        runTask([this, oldUrl, newUrl] {
            domBindings_->fireEvent(nullptr, "hashchange", false, false,
                                    {{"oldURL", str(oldUrl)}, {"newURL", str(newUrl)}});
        }, "hashchange listener");
    }
}

Value ScriptContext::stateOf(const HistoryRecord& record) {
    if (!record.state || !vm_) return Value::null();
    try {
        return deserializeInRealm(vm_, record.state);
    } catch (const std::exception&) {   // HTML 7.4.6.2: one that cannot be made here is null
        return Value::null();
    }
}

void ScriptContext::startFromHistoryRecord(const HistoryRecord& record) {
    if (discarded_) return;
    Entry entry(*this);
    manualScroll_ = record.manualScroll;
    if (historyObject_) historyObject_->set("state", stateOf(record));
}

void ScriptContext::showHistoryRecord(const HistoryRecord& record) {
    if (discarded_) return;
    if (!isInPlace()) {
        inPlace([&] { showHistoryRecord(record); });
        return;
    }
    Entry entry(*this);
    manualScroll_ = record.manualScroll;
    showHistoryEntry(record.url, stateOf(record));
}

void ScriptContext::setupLocationAndHistory(Object* windowObj) {
    auto* location = keep(new Object(ObjectType::Host));

    // Resolves `text` against the page and navigates there
    auto go = [this](const std::string& text, NavigationKind kind) {
        if (navigateForCaller(text, kind)) return;
        PageUrl target = PageUrl::resolve(baseUrl(), text);
        if (!target.valid) throwBadUrl(domBindings_.get(), text);
        navigateFromScript(target.href(), kind);
    };
    // A component getter, and a setter that navigates to the URL with that
    // component changed
    auto component = [this, location](const char* name, std::function<std::string(const PageUrl&)> read,
                                      std::function<void(PageUrl&, const std::string&)> write) {
        NativeFn setter;
        if (write) {
            setter = [this, write](Context*, const std::vector<Value>& args) -> Value {
                PageUrl url = PageUrl::parse(pageUrl_);
                if (!url.valid) return Value::undefined();
                write(url, argText(args, 0));
                if (navigateForCaller(url.href(), NavigationKind::Assign)) return Value::undefined();
                navigateFromScript(url.href(), NavigationKind::Assign);
                return Value::undefined();
            };
        }
        defineAccessor(location, name, [this, read](Context*, const std::vector<Value>&) -> Value {
            return str(read(PageUrl::parse(pageUrl_)));
        }, setter);
    };

    defineAccessor(location, "href", [this](Context*, const std::vector<Value>&) -> Value {
        return str(pageUrl_);
    }, [go](Context*, const std::vector<Value>& args) -> Value {
        go(argText(args, 0), NavigationKind::Assign);
        return Value::undefined();
    });
    component("origin", [](const PageUrl& u) { return u.origin(); }, nullptr);
    component("protocol", [](const PageUrl& u) { return u.protocol; },
              [](PageUrl& u, const std::string& v) {
                  std::string scheme = v.substr(0, v.find(':'));
                  if (!scheme.empty()) u = PageUrl::parse(scheme + ":" + u.href().substr(u.protocol.size()));
              });
    component("host", [](const PageUrl& u) { return u.host(); },
              [](PageUrl& u, const std::string& v) {
                  PageUrl parsed = PageUrl::parse(u.protocol + "//" + v);
                  if (parsed.valid && u.hierarchical) { u.hostname = parsed.hostname; u.port = parsed.port; }
              });
    component("hostname", [](const PageUrl& u) { return u.hostname; },
              [](PageUrl& u, const std::string& v) {
                  PageUrl parsed = PageUrl::parse(u.protocol + "//" + v);
                  if (parsed.valid && u.hierarchical) u.hostname = parsed.hostname;
              });
    component("port", [](const PageUrl& u) { return u.port; },
              [](PageUrl& u, const std::string& v) {
                  PageUrl parsed = PageUrl::parse(u.protocol + "//" + u.hostname + ":" + v);
                  if (parsed.valid && u.hierarchical) u.port = parsed.port;
              });
    component("pathname", [](const PageUrl& u) { return u.pathname; },
              [](PageUrl& u, const std::string& v) {
                  if (!u.hierarchical) return;
                  u.pathname = PageUrl::resolve(u.protocol + "//" + u.host() + "/",
                                                v.empty() || v[0] != '/' ? "/" + v : v).pathname;
              });
    component("search", [](const PageUrl& u) { return u.search(); },
              [](PageUrl& u, const std::string& v) {
                  u.query = stripLeading(v, '?');
                  u.hasQuery = !u.query.empty();
              });
    // Setting the hash changes the fragment only (an empty one keeps the '#')
    component("hash", [](const PageUrl& u) { return u.hash(); },
              [](PageUrl& u, const std::string& v) {
                  u.fragment = stripLeading(v, '#');
                  u.hasFragment = true;
              });

    defineMethod(location, "assign", 1, [go](Context*, const std::vector<Value>& args) -> Value {
        go(argText(args, 0), NavigationKind::Assign);
        return Value::undefined();
    });
    defineMethod(location, "replace", 1, [go](Context*, const std::vector<Value>& args) -> Value {
        go(argText(args, 0), NavigationKind::Replace);
        return Value::undefined();
    });
    defineMethod(location, "reload", 0, [this](Context*, const std::vector<Value>&) -> Value {
        if (!navigateForCaller(pageUrl_, NavigationKind::Reload)) navigateFromScript(pageUrl_, NavigationKind::Reload);
        return Value::undefined();
    });
    defineMethod(location, "toString", 0, [this](Context*, const std::vector<Value>&) -> Value {
        return str(pageUrl_);
    });

    // window.location (and a bare `location`): assigning it sets href
    defineAccessor(windowObj, "location", [location](Context*, const std::vector<Value>&) -> Value {
        return Value::object(location);
    }, [go](Context*, const std::vector<Value>& args) -> Value {
        go(argText(args, 0), NavigationKind::Assign);
        return Value::undefined();
    });

    // history
    auto* history = new Object();
    historyObject_ = history;
    history->set("state", Value::null());
    defineAccessor(history, "length", [this](Context*, const std::vector<Value>&) -> Value {
        return Value::number(historyHost_ ? historyHost_.length() : historyLength_);
    }, nullptr);
    // Routers save, set and restore it. The browser scrolls back when it
    // shows an entry, unless this is "manual" there.
    defineAccessor(history, "scrollRestoration", [this](Context*, const std::vector<Value>&) -> Value {
        return str(manualScroll_ ? "manual" : "auto");
    }, [this](Context*, const std::vector<Value>& args) -> Value {
        const std::string value = argText(args, 0);
        if (value != "auto" && value != "manual") return Value::undefined();
        manualScroll_ = value == "manual";
        if (historyHost_) historyHost_.scrollRestoration(manualScroll_);
        return Value::undefined();
    });
    auto changeState = [this](const std::vector<Value>& args, bool push) {
        // The state is a structured clone (HTML 7.4.4 step 5): changing the
        // object later changes no entry, and a function in it throws
        Value state = args.empty() ? Value::null() : args[0];
        std::shared_ptr<const void> serialized;   // what outlives the document, for the browser
        if (historyHost_) {
            if (!state.isNull()) {
                serialized = serializeForRealms(vm_, state, std::string("Failed to execute '") +
                                                                (push ? "pushState" : "replaceState") + "' on 'History': ");
            }
            if (state.isObject()) state = deserializeInRealm(vm_, serialized);
        } else if (state.isObject()) {
            Value clone = vm_->getGlobal("structuredClone");
            if (clone.isObject() && clone.asObject()->isFunction()) {
                state = vm_->call(static_cast<Function*>(clone.asObject()), Value::undefined(), {state});
            }
        }
        // Held while the URL's resolution runs the page's toString()
        GCRoot<Object> rootedState(state.isObject() ? state.asObject() : nullptr);
        if (args.size() >= 3 && !args[2].isUndefined() && !args[2].isNull()) {
            const std::string text = args[2].toString();
            PageUrl current = PageUrl::parse(pageUrl_);
            PageUrl target = PageUrl::resolve(pageUrl_, text);
            if (!target.valid) throwBadUrl(domBindings_.get(), text);
            // Same origin; local files may push other local paths
            const bool sameOrigin = target.origin() != "null" ? target.origin() == current.origin()
                                                              : target.protocol == "file:" && current.protocol == "file:";
            if (!sameOrigin) {
                throw JSError("SecurityError", "history state URL '" + target.href() +
                              "' is not of the same origin as '" + pageUrl_ + "'");
            }
            ensureHistoryEntry();   // the entry being left keeps its URL
            if (target.href() != pageUrl_) {
                setPageUrl(target.href());
                if (navigationHandler_) navigationHandler_({target.href(), NavigationKind::SameDocument});
            }
        }
        commitHistoryEntry(pageUrl_, state, serialized, push);
    };
    defineMethod(history, "pushState", 2, [changeState](Context*, const std::vector<Value>& args) -> Value {
        changeState(args, true);
        return Value::undefined();
    }, true);
    defineMethod(history, "replaceState", 2, [changeState](Context*, const std::vector<Value>& args) -> Value {
        changeState(args, false);
        return Value::undefined();
    }, true);
    // Moving through the entries of this document (pushState, fragments), and
    // in the browser on to those of the frames and of the pages before and after
    defineMethod(history, "back", 0, [this](Context*, const std::vector<Value>&) -> Value {
        traverseHistory(-1);
        return Value::undefined();
    }, true);
    defineMethod(history, "forward", 0, [this](Context*, const std::vector<Value>&) -> Value {
        traverseHistory(1);
        return Value::undefined();
    }, true);
    defineMethod(history, "go", 1, [this](Context*, const std::vector<Value>& args) -> Value {
        const double steps = args.empty() || args[0].isUndefined() ? 0 : args[0].toNumber();
        if (steps != steps || steps == 0) {
            navigateFromScript(pageUrl_, NavigationKind::Reload);   // history.go(0) reloads
        } else if (steps > -1e6 && steps < 1e6) {
            traverseHistory((int)steps);
        }
        return Value::undefined();
    }, true);
    windowObj->set("history", Value::object(history));
}

} // namespace Zepra::WebCore
