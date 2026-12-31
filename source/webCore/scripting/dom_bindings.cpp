// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file dom_bindings.cpp
 * @brief Live DOM wrappers and DOM events for page scripts (see dom_bindings.hpp)
 */

#include "browser/svg_text.hpp"
#include "browser/box_transform.h"
#include <typeinfo>
#include <cstdlib>
#include <iostream>
#include "scripting/dom_bindings.hpp"
#include "browser/style_change_log.hpp"
#include "scripting/canvas_bindings.hpp"
#include "scripting/custom_elements.hpp"
#include "scripting/mutation_observer.hpp"
#include "scripting/page_services.hpp"
#include "scripting/page_url.hpp"
#include "css/css_value_text.hpp"
#include "css/computed_style_values.hpp"
#include "css/css_animations.hpp"
#include "css/css_engine.hpp"
#include "css/css_style_declaration.hpp"
#include "css/css_supports.hpp"
#include "html/html_parser.hpp"
#include "html/responsive_image.hpp"

#include "runtime/objects/well_known_symbols.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/execution/js_error.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/proxy.hpp"
#include "runtime/objects/value.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <set>
#include <unordered_set>

#include "css/media_query.hpp"

namespace Zepra::WebCore {

using namespace Zepra::Runtime;

// ============================================================================
// Script objects that carry native state
// ============================================================================

struct Listener {
    std::string type;
    Value callback;
    bool capture = false;
    bool once = false;
    bool passive = false;
    bool removed = false;
    Value signal;   // { signal }: an AbortSignal whose abort removes the listener
};

/// The listener's { signal } has aborted: it is as good as removed
static bool signalAborted(VM* vm, const Value& signal) {
    return signal.isObject() && vm->getMember(signal, "aborted").toBoolean();
}

/// window, nodes and `new EventTarget()`: an object with event listeners
class EventTargetObject : public Object {
public:
    EventTargetObject() : Object(ObjectType::Host) {}
    std::vector<std::shared_ptr<Listener>> listeners;

    // Every cell and value this object holds (the GC traces through it)
    void trace(Zepra::Runtime::Tracer& tracer) const override {
        Object::trace(tracer);
        for (const auto& l : listeners) {
            tracer.value(l->callback);
            tracer.value(l->signal);
        }
    }
};

/// A MediaQueryList from window.matchMedia(): its query, and the result its
/// last `change` event (or its creation) reported
class MediaQueryListObject final : public EventTargetObject {
public:
    std::shared_ptr<MediaQueryList> list;
    bool reportedMatches = false;
    Value onchange = Value::null();   // the `onchange` event handler

    // Every cell and value this object holds (the GC traces through it)
    void trace(Zepra::Runtime::Tracer& tracer) const override {
        EventTargetObject::trace(tracer);
        tracer.value(onchange);
    }
};

class NodeWrapper final : public EventTargetObject, public NodeBinding {
public:
    explicit NodeWrapper(DOMNode* n) : node(n) {}
    void nodeDestroyed() override {
        if (bindings && node == bindings->document_) bindings->document_ = nullptr;
        if (bindings && bindings->canvases_) bindings->canvases_->forget(node);
        node = nullptr;
    }

    /// Found dead by a collection. Its node forgets it at once, since its
    /// destructor may run later and the node must not hand it out meanwhile.
    /// A removed tree it kept goes to the graveyard, freed with the other
    /// removed trees once no layout box points into it
    void unbind() {
        if (node) node->setBinding(nullptr);
        if (node && bindings && bindings->canvases_) bindings->canvases_->forget(node);
        node = nullptr;
        if (owned && bindings) bindings->graveyard_.push_back(std::move(owned));
        bindings = nullptr;
    }

    DOMBindings* bindings = nullptr;  // null once the bindings are gone

    DOMNode* node;                    // null once the node is destroyed
    std::unique_ptr<DOMNode> owned;   // a removed subtree (rooted at `node`) kept alive for the script
    Object* style = nullptr;          // made on first use, then the same object
    Object* classList = nullptr;
    std::map<std::string, Object*> tokenLists;  // relList, sandbox: by attribute
    Object* childNodes = nullptr;     // live lists, the same objects each time
    Object* children = nullptr;
    Object* dataset = nullptr;
    /// on* attribute source and the function compiled from it
    std::unordered_map<std::string, std::pair<std::string, Value>> inlineHandlers;
    std::vector<const Zepra::Runtime::GCCell*> kept;   // keepWithNode()
    /// <img> loads a script asked for: none yet, loading, loaded or broken
    enum class ImageState { None, Loading, Loaded, Broken } imageState = ImageState::None;
    uint64_t imageRequest = 0;
    bool imageQuiet = false;       // its load event is over already, as far as the page can tell
    bool pageImage = false;        // came with the page's HTML: window's load event waits for it
    int naturalWidth = 0, naturalHeight = 0;
    std::string imageFile;                             // until the image is decoded
    std::shared_ptr<const ImagePixels> imagePixels;    // for canvases, once one asked

    /// form[0], select[0] (their controls and options), form.email (the
    /// control of that id or name; what every form has goes first)
    using Object::get;
    Value get(uint32_t index) const override;
    bool namedProperty(const std::string& name, Value& out) const override;

    /// The wrapper that keeps the tree `n` is in (its root's wrapper owns
    /// it), or null when something else keeps it (a document, the graveyard)
    static const NodeWrapper* keeperOf(const DOMNode* n) {
        const DOMNode* root = n;
        while (root->parentNode()) root = root->parentNode();
        auto* w = dynamic_cast<const NodeWrapper*>(root->binding());
        return w && w->owned.get() == root ? w : nullptr;
    }

    // Every cell and value this object holds (the GC traces through it).
    // A node keeps its wrapper: a wrapper keeps the wrapper owning its
    // tree, and an owner the wrappers of every node it keeps.
    void trace(Zepra::Runtime::Tracer& tracer) const override {
        EventTargetObject::trace(tracer);
        tracer.cell(style);
        tracer.cell(classList);
        tracer.cell(childNodes);
        tracer.cell(children);
        for (const auto& [_, list] : tokenLists) tracer.cell(list);
        tracer.cell(dataset);
        tracer.cells(kept);
        for (const auto& [_, handler] : inlineHandlers) tracer.value(handler.second);
        if (node) tracer.cell(keeperOf(node));
        if (owned) traceSubtree(tracer, owned.get());
    }

    /// The wrappers of the removed tree this one owns
    void traceTree(Zepra::Runtime::Tracer& tracer) const {
        if (owned) traceSubtree(tracer, owned.get());
    }

private:
    static void traceSubtree(Zepra::Runtime::Tracer& tracer, const DOMNode* n) {
        std::vector<const DOMNode*> pending{n};
        while (!pending.empty()) {
            const DOMNode* at = pending.back();
            pending.pop_back();
            tracer.cell(dynamic_cast<const NodeWrapper*>(at->binding()));
            for (const auto& child : at->childNodes()) pending.push_back(child.get());
        }
    }
};

/// What the bindings hold weakly: after marking, the dead wrappers are
/// unbound and taken off the list, and dead matchMedia() lists and mutation
/// observers leave theirs
class WrapperTable final : public Zepra::Runtime::GCCell {
public:
    explicit WrapperTable(DOMBindings* b) : bindings(b) {}
    DOMBindings* bindings;   // null once they are gone

    bool gcHoldsWeak() const override { return true; }
    void sweepWeak(const Zepra::Runtime::WeakSweep& sweep) override {
        if (!bindings) return;
        auto& lists = bindings->mediaQueryLists_;
        lists.erase(std::remove_if(lists.begin(), lists.end(), [&](const Object* o) { return !sweep.isLive(o); }),
                    lists.end());
        if (bindings->mutationObservers_) bindings->mutationObservers_->sweepWeak(sweep);
        // A verify collection leaves the dead bound: a node handing out a
        // swept wrapper is the missing root it looks for
        if (!sweep.frees()) return;
        auto& wrappers = bindings->wrappers_;
        for (auto it = wrappers.begin(); it != wrappers.end();) {
            // (One a verify collection swept is poisoned, and never freed)
            if ((*it)->gcSwept() || sweep.isLive(*it)) { ++it; continue; }
            (*it)->unbind();
            it = wrappers.erase(it);
        }
    }
};

/// The window. Its child frames, by index and by name, and the elements it
/// names answer to the scripts of other frames too, which have no part in
/// this realm's own name lookup
class WindowObject final : public EventTargetObject {
public:
    explicit WindowObject(DOMBindings* b) : bindings(b) {}
    DOMBindings* bindings;   // null once they are gone

    using Object::get;
    using Object::has;
    Value get(uint32_t index) const override {
        Value frame;
        if (bindings && bindings->frameHooks_.at && bindings->frameHooks_.at(index, frame)) return frame;
        return Object::get(index);
    }
    bool has(uint32_t index) const override {
        Value frame;
        return (bindings && bindings->frameHooks_.at && bindings->frameHooks_.at(index, frame)) || Object::has(index);
    }
    bool namedProperty(const std::string& name, Value& out) const override {
        return bindings && VM::current() != bindings->vm_ && bindings->namedGlobal(name, out);
    }
};

class EventObject final : public Object {
public:
    std::string type;
    bool bubbles = false;
    bool cancelable = false;
    bool composed = false;
    bool trusted = false;
    bool canceled = false;
    bool stopped = false;
    bool stoppedImmediately = false;
    bool dispatching = false;
    bool inPassiveListener = false;
    bool pathComposed = false;   // the path goes on from a shadow root to its host
    int phase = 0;
    Value target = Value::null();
    Value currentTarget = Value::null();
    std::vector<Object*> path;
    /// event.target as each path entry sees it: a node in a shadow tree is
    /// retargeted to its host for listeners outside that tree
    std::vector<Value> pathTargets;
    double timeStamp = 0;

    // Every cell and value this object holds (the GC traces through it)
    void trace(Zepra::Runtime::Tracer& tracer) const override {
        Object::trace(tracer);
        tracer.value(target);
        tracer.value(currentTarget);
        tracer.cells(path);
        tracer.values(pathTargets);
    }
};

namespace {

// ----------------------------------------------------------------------------
// Helpers
// ----------------------------------------------------------------------------

Value str(const std::string& s) { return Value::string(Zepra::Runtime::collectable(new String(s))); }

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
    return s;
}

std::string upper(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::toupper(c); });
    return s;
}

void defineHidden(Object* obj, const std::string& name, Value value) {
    PropertyDescriptor desc;
    desc.value = value;
    desc.attributes = PropertyAttribute::Writable | PropertyAttribute::Configurable;
    obj->defineProperty(name, desc);
}

/// [CEReactions]: custom element reactions the call queues run before it
/// returns (custom_elements.hpp)
BuiltinFn withReactions(BuiltinFn fn) {
    return [fn = std::move(fn)](const FunctionCallInfo& info) -> Value {
        CEReactionsScope scope;
        Value result;
        try {
            result = fn(info);
        } catch (...) {
            scope.leave();
            throw;
        }
        scope.leave();
        return result;
    };
}

// DOM methods and attribute setters run custom element reactions on return
void method(Object* obj, const std::string& name, size_t arity, BuiltinFn fn) {
    defineHidden(obj, name, Value::object(new Function(name, withReactions(std::move(fn)), arity)));
}

void accessor(Object* obj, const std::string& name, BuiltinFn getter, BuiltinFn setter = nullptr) {
    PropertyDescriptor desc;
    desc.getter = Value::object(new Function("get " + name, std::move(getter), 0));
    if (setter) {
        desc.setter = Value::object(new Function("set " + name, withReactions(std::move(setter)), 1));
    }
    desc.attributes = PropertyAttribute::Configurable | PropertyAttribute::Enumerable;
    obj->defineProperty(name, desc);
}

void constant(Object* obj, const std::string& name, double value) {
    PropertyDescriptor desc;
    desc.value = Value::number(value);
    desc.attributes = PropertyAttribute::Enumerable;
    obj->defineProperty(name, desc);
}

std::string argString(const FunctionCallInfo& info, size_t index) {
    return info.argument(index).toString();
}

/// WebIDL unsigned long: NaN and infinities are 0, the rest truncate and
/// wrap modulo 2^32
size_t unsignedLong(const Value& value) {
    double n = value.toNumber();
    if (!std::isfinite(n)) return 0;
    double wrapped = std::fmod(std::trunc(n), 4294967296.0);
    if (wrapped < 0) wrapped += 4294967296.0;
    return static_cast<size_t>(wrapped);
}

bool isFunction(const Value& v) { return v.isObject() && v.asObject()->isFunction(); }

/// Throws a DOMException (the realm's own, else an Error with that name)
[[noreturn]] void throwDOMError(VM* vm, const std::string& name, const std::string& message) {
    throw ThrownException(vm->newDomException(name, message));
}

[[noreturn]] void illegalInvocation(const char* name) {
    throw JSError("TypeError", std::string("Illegal invocation: '") + name + "' called on an object that does not implement it");
}

NodeWrapper* thisWrapper(const FunctionCallInfo& info, const char* name) {
    Value t = info.thisValue();
    auto* w = t.isObject() ? dynamic_cast<NodeWrapper*>(t.asObject()) : nullptr;
    if (!w) illegalInvocation(name);
    return w;
}

bool hasPrototype(const Object* object, const Object* wanted) {
    for (const Object* p = object->prototype(); p; p = p->prototype()) if (p == wanted) return true;
    return false;
}

/// A method or accessor of nodes of type T: `this` must wrap such a node.
/// A node that was destroyed (its page navigated away) answers undefined.
template <typename T, typename F>
BuiltinFn on(const char* name, F fn) {
    return [name, fn](const FunctionCallInfo& info) -> Value {
        NodeWrapper* w = thisWrapper(info, name);
        if (!w->node) return Value::undefined();
        T* node = dynamic_cast<T*>(w->node);
        if (!node) illegalInvocation(name);
        return fn(*node, info);
    };
}

EventObject* thisEvent(const FunctionCallInfo& info, const char* name) {
    Value t = info.thisValue();
    auto* e = t.isObject() ? dynamic_cast<EventObject*>(t.asObject()) : nullptr;
    if (!e) illegalInvocation(name);
    return e;
}

// Connected: in the document, or in a shadow tree whose host is
bool isConnectedTo(const DOMNode* node, const DOMDocument* document) {
    return document && shadowIncludingRoot(node) == document;
}

DOMElement* asElement(DOMNode* node) {
    return node && node->nodeType() == NodeType::Element ? static_cast<DOMElement*>(node) : nullptr;
}

DOMElement* firstElementChild(const DOMNode& node) {
    for (const auto& c : node.childNodes()) if (auto* e = asElement(c.get())) return e;
    return nullptr;
}

DOMElement* lastElementChild(const DOMNode& node) {
    for (auto it = node.childNodes().rbegin(); it != node.childNodes().rend(); ++it) {
        if (auto* e = asElement(it->get())) return e;
    }
    return nullptr;
}

std::vector<DOMElement*> elementChildren(const DOMNode& node) {
    std::vector<DOMElement*> out;
    for (const auto& c : node.childNodes()) if (auto* e = asElement(c.get())) out.push_back(e);
    return out;
}

void collectByTag(const DOMNode& node, const std::string& tag, std::vector<DOMElement*>& out) {
    for (const auto& c : node.childNodes()) {
        if (auto* e = asElement(c.get())) {
            if (tag == "*" || lower(e->tagName()) == tag) out.push_back(e);
            collectByTag(*e, tag, out);
        }
    }
}

bool isScriptElement(const DOMNode* node) {
    return node && node->nodeType() == NodeType::Element &&
           lower(static_cast<const DOMElement*>(node)->tagName()) == "script";
}

// The <script> elements of a subtree (`node` included), in tree order
void collectScripts(DOMNode* node, std::vector<DOMElement*>& out) {
    if (isScriptElement(node)) out.push_back(static_cast<DOMElement*>(node));
    for (const auto& c : node->childNodes()) collectScripts(c.get(), out);
}

// The <iframe> and <frame> elements of a subtree (`node` included), in tree order
void collectFrames(DOMNode* node, std::vector<DOMElement*>& out) {
    if (node->nodeType() == NodeType::Element) {
        const std::string& tag = static_cast<DOMElement*>(node)->tagName();
        if ((tag.size() == 6 || tag.size() == 5) && (lower(tag) == "iframe" || lower(tag) == "frame")) {
            out.push_back(static_cast<DOMElement*>(node));
        }
    }
    for (const auto& c : node->childNodes()) collectFrames(c.get(), out);
}

void collectImages(DOMNode* node, std::vector<DOMElement*>& out) {
    for (const auto& c : node->childNodes()) {
        if (c->nodeType() != NodeType::Element) continue;
        if (auto* e = static_cast<DOMElement*>(c.get()); e->tagName() == "img") out.push_back(e);
        else collectImages(c.get(), out);
    }
}

std::string textOf(const DOMNode& node) {
    if (node.nodeType() == NodeType::Text || node.nodeType() == NodeType::Comment) return node.nodeValue();
    std::string out;
    for (const auto& c : node.childNodes()) {
        if (c->nodeType() == NodeType::Text) out += c->nodeValue();
        else if (c->nodeType() == NodeType::Element || c->nodeType() == NodeType::DocumentFragment) out += textOf(*c);
    }
    return out;
}

std::vector<std::string> splitTokens(const std::string& s) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) i++;
        size_t start = i;
        while (i < s.size() && !std::isspace(static_cast<unsigned char>(s[i]))) i++;
        if (i > start) {
            std::string token = s.substr(start, i - start);
            if (std::find(out.begin(), out.end(), token) == out.end()) out.push_back(token);
        }
    }
    return out;
}

std::string joinTokens(const std::vector<std::string>& tokens) {
    std::string out;
    for (const auto& t : tokens) {
        if (!out.empty()) out += ' ';
        out += t;
    }
    return out;
}

// fooBar -> foo-bar; a leading webkit/moz/ms vendor prefix gets its dash
std::string camelToKebab(const std::string& name, bool vendorPrefixes) {
    std::string out;
    for (char c : name) {
        if (std::isupper(static_cast<unsigned char>(c))) {
            out += '-';
            out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        } else {
            out += c;
        }
    }
    if (vendorPrefixes) {
        for (const char* prefix : {"webkit-", "moz-", "ms-", "o-"}) {
            if (out.rfind(prefix, 0) == 0) return "-" + out;
        }
    }
    return out;
}

std::string kebabToCamel(const std::string& name) {
    std::string out;
    bool up = false;
    for (char c : name) {
        if (c == '-') { up = true; continue; }
        out += up ? static_cast<char>(std::toupper(static_cast<unsigned char>(c))) : c;
        up = false;
    }
    return out;
}

// element.style property name to a CSS property name
std::string cssPropertyName(const std::string& key) {
    if (key == "cssFloat") return "float";
    if (key.rfind("--", 0) == 0) return key;  // custom properties keep their case
    if (key.find('-') != std::string::npos) return standardPropertyName(lower(key));
    return standardPropertyName(camelToKebab(key, true));
}

bool looksLikeCssProperty(const std::string& key) {
    if (key.empty() || key.rfind("@@", 0) == 0) return false;
    for (char c : key) {
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-') return false;
    }
    return true;
}

// Whether two declaration blocks differ only in paint-only properties
// (opacity and the transform properties): such a change repaints the
// element without restyling or laying out the page
bool differsInPaintOnly(const CSSStyleDeclaration& before, const CSSStyleDeclaration& after) {
    auto same = [&](const std::string& name) {
        return before.getPropertyValue(name) == after.getPropertyValue(name) &&
               before.getPropertyPriority(name) == after.getPropertyPriority(name);
    };
    for (const CSSStyleDeclaration* decl : {&before, &after}) {
        for (size_t i = 0; i < decl->length(); i++) {
            std::string name = decl->item(i);
            if (!isPaintOnlyProperty(name) && !same(name)) return false;
        }
    }
    return true;
}

// ----------------------------------------------------------------------------
// element.style: reads and writes the style attribute
// ----------------------------------------------------------------------------

/// "0", "12", ...: an array index (no sign, no leading zeros)
bool arrayIndex(const std::string& key, uint32_t& index) {
    if (key.empty() || key.size() > 9 || (key.size() > 1 && key[0] == '0')) return false;
    uint32_t n = 0;
    for (char c : key) {
        if (c < '0' || c > '9') return false;
        n = n * 10 + static_cast<uint32_t>(c - '0');
    }
    index = n;
    return true;
}

class StyleObject final : public Object {
public:
    StyleObject(NodeWrapper* owner, Object* methods) : Object(ObjectType::Proxy), owner_(owner), methods_(methods) {}

    using Object::get;
    using Object::set;
    using Object::has;
    using Object::deleteProperty;

    DOMElement* element() const { return asElement(owner_->node); }

    /// The declarations of the style attribute, taken apart again only when
    /// something else wrote the attribute
    const InlineStyleBlock& block() const {
        DOMElement* el = element();
        std::string text = el ? el->getAttribute("style") : std::string();
        if (text != blockText_) {
            block_ = InlineStyleBlock(text, inQuirks(el));
            blockText_ = std::move(text);
        }
        return block_;
    }

    /// Declares the property and writes the attribute. An invalid value
    /// changes nothing; "" removes the declaration (CSSOM 1 §6.6.1).
    void setProperty(const std::string& name, const std::string& value, bool important) {
        if (value.find_first_not_of(" \t\r\n\f") == std::string::npos) {
            // (a custom property may be white space)
            if (value.empty() || name.compare(0, 2, "--") != 0) { removeProperty(name); return; }
        }
        // (without an attribute there was nothing to take apart)
        if (!block().length()) block_ = InlineStyleBlock("", inQuirks(element()));
        if (block_.set(name, value, important)) write(name);
    }

    std::string removeProperty(const std::string& name) {
        const size_t before = block().length();
        std::string old = block_.remove(name);
        if (block_.length() != before) write(name);
        return old;
    }

    void setText(const std::string& text) {
        DOMElement* el = element();
        if (!el) return;
        block_ = InlineStyleBlock(text, inQuirks(el));
        blockText_ = block_.text();
        el->setAttribute("style", std::string(blockText_));
    }

    Value get(const std::string& key) const override {
        Value m = methods_->get(key);
        if (!m.isUndefined()) return m;
        if (key == "cssText") return str(block().text());
        if (key == "length") return Value::number(static_cast<double>(block().length()));
        if (key == "parentRule") return Value::null();
        uint32_t index;
        if (arrayIndex(key, index)) return get(index);
        if (!isStyleProperty(key)) return Object::get(key);
        return str(block().value(cssPropertyName(key)));
    }

    Value get(uint32_t index) const override {
        const InlineStyleBlock& b = block();
        return index < b.length() ? str(b.at(index).name) : Value::undefined();
    }

    // style.x = v and delete style.x are [CEReactions] (CSSOM): the
    // attributeChangedCallback for "style" runs before the assignment returns.
    // Deferring it lets stale old/new pairs pile up and ping-pong forever with
    // elements that observe "style" (YouTube's yt-icon).
    bool set(const std::string& key, Value value) override {
        CEReactionsScope reactions;
        bool done = setStyle(key, value);
        reactions.leave();
        return done;
    }

    bool has(const std::string& key) const override {
        uint32_t index;
        if (arrayIndex(key, index)) return index < block().length();
        return methods_->has(key) || key == "cssText" || key == "length" || key == "parentRule" ||
               isStyleProperty(key) || Object::has(key);
    }

    bool deleteProperty(const std::string& key) override {
        CEReactionsScope reactions;
        bool done = deleteStyle(key);
        reactions.leave();
        return done;
    }

private:
    static bool inQuirks(DOMElement* el) {
        return el && el->ownerDocument() && el->ownerDocument()->quirksMode();
    }

    /// A property by its camelCase or CSS name. Custom properties are only
    /// reached by setProperty(); any other name is an ordinary property.
    static bool isStyleProperty(const std::string& key) {
        return looksLikeCssProperty(key) && key.compare(0, 2, "--") != 0 && isKnownCssProperty(cssPropertyName(key));
    }

    bool setStyle(const std::string& key, Value value) {
        if (key == "cssText") {
            setText(value.isNull() ? "" : value.toString());
            return true;
        }
        if (!isStyleProperty(key)) return Object::set(key, value);
        if (!element()) return true;
        setProperty(cssPropertyName(key), value.isNull() ? "" : value.toString(), false);
        return true;
    }

    bool deleteStyle(const std::string& key) {
        // An attribute of the interface: deleting it does nothing
        if (isStyleProperty(key)) return true;
        return Object::deleteProperty(key);
    }

    /// Writes the attribute after a change of `changed`. A paint-only
    /// property (opacity, the transforms) repaints the element without
    /// restyling the page, as long as [style] selectors match as they did.
    void write(const std::string& changed) {
        DOMElement* el = element();
        std::string text = block_.text();
        if (text == blockText_) return;
        blockText_ = text;
        if (isPaintOnlyProperty(changed) && !text.empty() &&
            (el->hasAttribute("style") || !styleAttributeSelectorsInUse()))
            el->setStyleAttributePaintOnly(text);
        else
            el->setAttribute("style", text);
    }

    mutable InlineStyleBlock block_;
    mutable std::string blockText_;   // the attribute's text block_ was made of
    NodeWrapper* owner_;
    Object* methods_;

public:
    // Every cell and value this object holds (the GC traces through it)
    void trace(Zepra::Runtime::Tracer& tracer) const override {
        Object::trace(tracer);
        tracer.cell(methods_);
        tracer.cell(owner_);  // a collectable wrapper
    }
};

StyleObject* thisStyle(const FunctionCallInfo& info, const char* name) {
    Value t = info.thisValue();
    auto* s = t.isObject() ? dynamic_cast<StyleObject*>(t.asObject()) : nullptr;
    if (!s) illegalInvocation(name);
    return s;
}

// ----------------------------------------------------------------------------
// getComputedStyle(): an element's resolved style, read-only and live
// ----------------------------------------------------------------------------

/// A property getComputedStyle() can answer (by camelCase or CSS name)
bool isComputedProperty(const std::string& key) {
    static const std::unordered_set<std::string> names(computedStylePropertyNames().begin(),
                                                       computedStylePropertyNames().end());
    if (!looksLikeCssProperty(key)) return false;
    const std::string name = cssPropertyName(key);
    return names.count(name) > 0 || isComputedShorthand(name) || names.count(computedLonghandName(name, false)) > 0;
}

[[noreturn]] void throwComputedReadOnly(VM* vm, const std::string& what, const std::string& property) {
    throwDOMError(vm, "NoModificationAllowedError", what + " on 'CSSStyleDeclaration': These styles are computed, "
                  "and therefore the '" + property + "' property is read-only.");
}

/// A checkbox or radio button was checked or unchecked, which unchecks the
/// others of a radio button's group: those restyle too
void noteCheckedChange(DOMElement* control) {
    noteStateChange(control, "checked");
    if (lower(control->getAttribute("type")) != "radio") return;
    for (DOMElement* other : radioGroup(control)) {
        if (other != control) noteStateChange(other, "checked");
    }
}

/// Whether the resolved value of a property can be a used one, which takes a
/// layout of the page (CSSOM 1 §9): sizes, margins, padding, insets, grid
/// tracks and what has percentages of the box; flow-relative names and
/// shorthands too
bool resolvesToUsedValue(const std::string& property) {
    static const std::unordered_set<std::string> kNames = {
        "width", "height", "inline-size", "block-size", "top", "right", "bottom", "left",
        "transform-origin", "perspective-origin", "grid-template-columns", "grid-template-rows",
        "grid-template", "grid",
    };
    if (kNames.count(property)) return true;
    for (const char* start : {"margin", "padding", "inset"}) {
        if (property.rfind(start, 0) == 0) return true;
    }
    return false;
}

class ComputedStyleObject final : public Object {
public:
    /// `pseudo`: the pseudo-element ("before"), empty for the element, or
    /// kInvalidPseudo for an argument that names no pseudo-element
    ComputedStyleObject(VM* vm, const DOMBindings* bindings, NodeWrapper* owner, std::string pseudo, Object* methods)
        : Object(ObjectType::Proxy), vm_(vm), bindings_(bindings), owner_(owner),
          pseudo_(std::move(pseudo)), methods_(methods) {}

    static constexpr const char* kInvalidPseudo = ":invalid";

    using Object::get;
    using Object::set;
    using Object::has;

    /// Read again on every access, so the object follows style changes.
    /// An argument that names no pseudo-element reads as empty.
    /// `used`: which values may lay the page out; the others stay as computed.
    enum class Used { None, Transform, All };
    std::vector<std::pair<std::string, std::string>> values(bool everything = true, Used used = Used::All) const {
        DOMElement* el = asElement(owner_->node);
        if (!el || pseudo_ == kInvalidPseudo) return {};
        auto values = bindings_->computedValues(el, pseudo_, everything, used != Used::None);
        if (used == Used::All && pseudo_.empty()) bindings_->resolveUsedSizes(el, values);
        bindings_->resolveUrls(values);
        return values;
    }

    std::string value(const std::string& property) const {
        // Most scripts ask for one of the common properties, and for one that
        // needs no layout
        // (a transform only when it has percentages: computedValues() sees to it)
        const Used used = property == "transform" ? Used::Transform
                        : resolvesToUsedValue(property) ? Used::All : Used::None;
        for (bool everything : {false, true}) {
            const auto all = values(everything, used);
            if (all.empty()) return "";
            auto find = [&](const std::string& wanted) -> const std::string* {
                for (const auto& [name, v] : all) if (name == wanted) return &v;
                return nullptr;
            };
            auto resolved = [&](const std::string& wanted) -> std::string {
                const std::string* v = find(wanted);
                std::string used;
                if (v && pseudo_.empty() && (wanted == "top" || wanted == "right" || wanted == "bottom" || wanted == "left") &&
                    bindings_->usedInset(asElement(owner_->node), wanted, all, used))
                    return used;
                return v ? *v : std::string();
            };
            if (find(property)) return resolved(property);
            if (property.compare(0, 2, "--") == 0) return "";
            if (!everything) continue;
            if (isComputedShorthand(property)) return computedShorthand(property, resolved);
            const std::string* direction = find("direction");
            return resolved(computedLonghandName(property, direction && *direction == "rtl"));
        }
        return "";
    }

    Value get(const std::string& key) const override {
        Value m = methods_->get(key);
        if (!m.isUndefined()) return m;
        uint32_t index;
        if (arrayIndex(key, index)) return get(index);   // the VM passes cs[0] by name
        if (key == "cssText") return str("");   // as browsers give it for computed styles
        if (key == "length") return Value::number(static_cast<double>(values().size()));
        if (key == "parentRule") return Value::null();
        if (isComputedProperty(key)) return str(value(cssPropertyName(key)));
        return Object::get(key);
    }

    Value get(uint32_t index) const override {
        auto v = values();
        return index < v.size() ? str(v[index].first) : Value::undefined();
    }

    bool set(const std::string& key, Value value) override {
        if (key == "cssText") {
            throwDOMError(vm_, "NoModificationAllowedError", "Failed to set the 'cssText' property on "
                          "'CSSStyleDeclaration': These styles are computed, and therefore can't be modified.");
        }
        if (isComputedProperty(key)) throwComputedReadOnly(vm_, "Failed to set the '" + key + "' property", cssPropertyName(key));
        return Object::set(key, value);
    }

    bool has(const std::string& key) const override {
        uint32_t index;
        if (arrayIndex(key, index)) return has(index);
        return methods_->has(key) || key == "cssText" || key == "length" || key == "parentRule" ||
               isComputedProperty(key) || Object::has(key);
    }

    bool has(uint32_t index) const override { return index < values().size(); }

private:
    VM* vm_;
    const DOMBindings* bindings_;
    NodeWrapper* owner_;
    std::string pseudo_;
    Object* methods_;

public:
    // Every cell and value this object holds (the GC traces through it)
    void trace(Zepra::Runtime::Tracer& tracer) const override {
        Object::trace(tracer);
        tracer.cell(methods_);
        tracer.cell(owner_);  // a collectable wrapper
    }
};

ComputedStyleObject* thisComputedStyle(const FunctionCallInfo& info, const char* name) {
    Value t = info.thisValue();
    auto* s = t.isObject() ? dynamic_cast<ComputedStyleObject*>(t.asObject()) : nullptr;
    if (!s) illegalInvocation(name);
    return s;
}

// ----------------------------------------------------------------------------
// element.dataset: the data-* attributes by camelCase name
// ----------------------------------------------------------------------------

class DatasetObject final : public Object {
public:
    explicit DatasetObject(NodeWrapper* owner) : Object(ObjectType::Proxy), owner_(owner) {}

    using Object::get;
    using Object::set;
    using Object::has;
    using Object::deleteProperty;

    Value get(const std::string& key) const override {
        DOMElement* el = asElement(owner_->node);
        std::string attr = "data-" + camelToKebab(key, false);
        if (el && looksLikeCssProperty(key) && el->hasAttribute(attr)) return str(el->getAttribute(attr));
        return Object::get(key);
    }
    bool set(const std::string& key, Value value) override {
        if (DOMElement* el = asElement(owner_->node); el && looksLikeCssProperty(key)) {
            el->setAttribute("data-" + camelToKebab(key, false), value.toString());
            return true;
        }
        return Object::set(key, value);
    }
    bool has(const std::string& key) const override {
        DOMElement* el = asElement(owner_->node);
        return (el && el->hasAttribute("data-" + camelToKebab(key, false))) || Object::has(key);
    }
    bool deleteProperty(const std::string& key) override {
        if (DOMElement* el = asElement(owner_->node)) el->removeAttribute("data-" + camelToKebab(key, false));
        return true;
    }
    // Object.keys, for...in, Object.entries: the data-* attributes as
    // DOMStringMap names (HTML: supported property names), then own properties
    bool exoticOwnKeys(std::vector<std::string>& out, bool enumerableOnly) const override {
        out = withDataNames(ordinaryOwnKeys(enumerableOnly));
        return true;
    }

private:
    std::vector<std::string> withDataNames(std::vector<std::string> own) const {
        std::vector<std::string> names;
        if (DOMElement* el = asElement(owner_->node)) {
            for (const auto& kv : el->attributes()) {
                const std::string& attr = kv.first;
                if (attr.rfind("data-", 0) != 0) continue;
                if (std::any_of(attr.begin(), attr.end(), [](char c) { return c >= 'A' && c <= 'Z'; })) continue;
                std::string name;
                for (size_t i = 5; i < attr.size(); i++) {
                    if (attr[i] == '-' && i + 1 < attr.size() && attr[i + 1] >= 'a' && attr[i + 1] <= 'z') {
                        name += static_cast<char>(attr[++i] - 'a' + 'A');
                    } else {
                        name += attr[i];
                    }
                }
                names.push_back(std::move(name));
            }
        }
        for (auto& key : own) {
            if (std::find(names.begin(), names.end(), key) == names.end()) names.push_back(std::move(key));
        }
        return names;
    }

    void trace(Zepra::Runtime::Tracer& tracer) const override {
        Object::trace(tracer);
        tracer.cell(owner_);  // a collectable wrapper
    }

    NodeWrapper* owner_;
};

// ----------------------------------------------------------------------------
// DOMTokenList: a live view of an attribute that is a set of tokens
// (element.classList, link.relList, iframe.sandbox)
// ----------------------------------------------------------------------------

class TokenListObject final : public Object {
public:
    TokenListObject(NodeWrapper* owner, const char* attribute) : owner(owner), attribute(attribute) {}

    DOMElement* element() const { return asElement(owner->node); }
    std::vector<std::string> tokens() const {
        DOMElement* el = element();
        return el ? splitTokens(el->getAttribute(attribute)) : std::vector<std::string>{};
    }
    void write(const std::vector<std::string>& tokens) {
        DOMElement* el = element();
        if (!el) return;
        std::string value = joinTokens(tokens);
        if (value != el->getAttribute(attribute) || !el->hasAttribute(attribute)) el->setAttribute(attribute, value);
    }

    void trace(Zepra::Runtime::Tracer& tracer) const override {
        Object::trace(tracer);
        tracer.cell(owner);  // a collectable wrapper
    }

    // The tokens are its indexed properties: list[0], and what for...of,
    // spread and Array.from read
    using Object::get;
    using Object::has;
    Value get(uint32_t index) const override {
        const auto all = tokens();
        return index < all.size() ? str(all[index]) : Value::undefined();
    }
    bool has(uint32_t index) const override { return index < tokens().size(); }

    NodeWrapper* owner;
    const char* attribute;  // a string literal
};

// ----------------------------------------------------------------------------
// Live NodeLists and HTMLCollections (DOM §4.2.10): what `owner` has now,
// whenever they are asked (childNodes, children, getElementsByTagName(),
// form.elements, select.options). Lists that never change afterwards
// (querySelectorAll) are arrays, see nodeList() and elementList().
// ----------------------------------------------------------------------------

class LiveList final : public Object {
public:
    using Find = std::function<std::vector<DOMElement*>(DOMNode&)>;
    using Store = std::function<void(uint32_t, Value)>;

    /// Without `find`, the child nodes of the owner
    LiveList(NodeWrapper* owner, Find find) : owner(owner), find(std::move(find)) {}

    size_t length() const override {
        if (!owner->node) return 0;
        return find ? elements().size() : owner->node->childNodes().size();
    }
    DOMNode* at(size_t index) const {
        if (index >= length()) return nullptr;
        return find ? found_[index] : owner->node->childNodes()[index].get();
    }
    /// The elements of a collection, in tree order
    const std::vector<DOMElement*>& elements() const {
        if (!owner->node) {
            found_.clear();
        } else if (foundAt_ != domCollectionVersion()) {
            found_ = find(*owner->node);
            foundAt_ = domCollectionVersion();
        }
        return found_;
    }

    using Object::get;
    using Object::has;
    using Object::set;
    Value get(uint32_t index) const override {
        DOMNode* n = owner->bindings ? at(index) : nullptr;
        return n ? owner->bindings->wrap(n) : Value::undefined();
    }
    bool has(uint32_t index) const override { return index < length(); }
    bool hasComputedElements() const override { return true; }
    /// Only select.options takes elements; the others ignore a write
    bool set(uint32_t index, Value value) override {
        if (store) store(index, value);
        return static_cast<bool>(store);
    }
    bool exoticOwnKeys(std::vector<std::string>& out, bool enumerableOnly) const override {
        for (size_t i = 0, n = length(); i < n; i++) out.push_back(std::to_string(i));
        for (std::string& key : ordinaryOwnKeys(enumerableOnly)) out.push_back(std::move(key));
        if (enumerableOnly || !find) return true;
        // Then the names it answers to, which are not enumerable
        std::unordered_set<std::string> listed(out.begin(), out.end());
        const std::vector<DOMElement*> all = elements();
        for (DOMElement* e : all) {
            for (const char* attribute : {"id", "name"}) {
                const std::string name = e->attributeRef(attribute);
                Value item;
                if (name.empty() || (prototype() && prototype()->has(name)) || !namedProperty(name, item)) continue;
                if (listed.insert(name).second) out.push_back(name);
            }
        }
        return true;
    }
    /// collection.name: the element with that id or name
    bool namedProperty(const std::string& name, Value& out) const override;

    void trace(Zepra::Runtime::Tracer& tracer) const override {
        Object::trace(tracer);
        tracer.cell(owner);  // a collectable wrapper
    }

    NodeWrapper* owner;
    Find find;
    Store store;
    bool formControls = false;   // form.elements: a name several controls share gives them all

private:
    mutable std::vector<DOMElement*> found_;
    mutable uint64_t foundAt_ = ~uint64_t(0);
};

LiveList* thisLiveList(const FunctionCallInfo& info, const char* name) {
    Value t = info.thisValue();
    auto* l = t.isObject() ? dynamic_cast<LiveList*>(t.asObject()) : nullptr;
    if (!l) illegalInvocation(name);
    return l;
}

TokenListObject* thisTokenList(const FunctionCallInfo& info, const char* name) {
    Value t = info.thisValue();
    auto* l = t.isObject() ? dynamic_cast<TokenListObject*>(t.asObject()) : nullptr;
    if (!l) illegalInvocation(name);
    return l;
}

void checkToken(const std::string& token, const char* method) {
    if (token.empty()) {
        VM::throwDomException("SyntaxError", std::string("Failed to execute '") + method +
                      "' on 'DOMTokenList': The token provided must not be empty.");
    }
    for (char c : token) {
        if (std::isspace(static_cast<unsigned char>(c))) {
            VM::throwDomException("SyntaxError", std::string("Failed to execute '") + method + "' on 'DOMTokenList': The token provided ('" +
                          token + "') contains HTML space characters, which are not valid in tokens.");
        }
    }
}

// Where an event goes after a node (DOM §2.9, "get the parent")
DOMNode* eventParentOf(DOMNode* n, bool composed) {
    if (DOMShadowRoot* shadow = asShadowRoot(n)) return composed ? shadow->host() : nullptr;
    if (DOMElement* slot = assignedSlot(n)) return slot;
    return n->parentNode();
}

// Whether `n` is in a closed shadow tree that `viewer` (null: the window) is
// not in ("closed-shadow-hidden", DOM §4.8)
bool closedTreeHides(DOMNode* n, const DOMNode* viewer) {
    while (n) {
        DOMNode* root = n;
        while (DOMNode* parent = root->parentNode()) root = parent;
        DOMShadowRoot* shadow = asShadowRoot(root);
        if (!shadow) return false;
        if (!shadow->isOpen()) {
            bool inside = false;
            for (const DOMNode* v = viewer; v && !inside;) {
                inside = v == shadow;
                const DOMShadowRoot* around = asShadowRoot(v);
                v = around ? around->host() : v->parentNode();
            }
            if (!inside) return true;
        }
        n = shadow->host();
    }
    return false;
}

double nowMs() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Interfaces of the HTML elements pages most often test with instanceof
struct TagInterface { const char* tag; const char* name; };
constexpr TagInterface kTagInterfaces[] = {
    {"a", "HTMLAnchorElement"}, {"area", "HTMLAreaElement"}, {"audio", "HTMLAudioElement"},
    {"base", "HTMLBaseElement"}, {"blockquote", "HTMLQuoteElement"}, {"body", "HTMLBodyElement"},
    {"br", "HTMLBRElement"}, {"button", "HTMLButtonElement"}, {"canvas", "HTMLCanvasElement"},
    {"data", "HTMLDataElement"}, {"datalist", "HTMLDataListElement"}, {"details", "HTMLDetailsElement"},
    {"dialog", "HTMLDialogElement"}, {"div", "HTMLDivElement"}, {"dl", "HTMLDListElement"},
    {"embed", "HTMLEmbedElement"}, {"fieldset", "HTMLFieldSetElement"}, {"form", "HTMLFormElement"},
    {"frame", "HTMLFrameElement"}, {"frameset", "HTMLFrameSetElement"},
    {"h1", "HTMLHeadingElement"}, {"h2", "HTMLHeadingElement"}, {"h3", "HTMLHeadingElement"},
    {"h4", "HTMLHeadingElement"}, {"h5", "HTMLHeadingElement"}, {"h6", "HTMLHeadingElement"},
    {"head", "HTMLHeadElement"}, {"hr", "HTMLHRElement"}, {"html", "HTMLHtmlElement"},
    {"iframe", "HTMLIFrameElement"}, {"img", "HTMLImageElement"}, {"input", "HTMLInputElement"},
    {"label", "HTMLLabelElement"}, {"legend", "HTMLLegendElement"}, {"li", "HTMLLIElement"},
    {"link", "HTMLLinkElement"}, {"map", "HTMLMapElement"}, {"meta", "HTMLMetaElement"},
    {"meter", "HTMLMeterElement"}, {"object", "HTMLObjectElement"}, {"ol", "HTMLOListElement"},
    {"optgroup", "HTMLOptGroupElement"}, {"option", "HTMLOptionElement"}, {"output", "HTMLOutputElement"},
    {"p", "HTMLParagraphElement"}, {"picture", "HTMLPictureElement"}, {"pre", "HTMLPreElement"},
    {"progress", "HTMLProgressElement"}, {"q", "HTMLQuoteElement"}, {"script", "HTMLScriptElement"},
    {"select", "HTMLSelectElement"}, {"slot", "HTMLSlotElement"}, {"source", "HTMLSourceElement"},
    {"span", "HTMLSpanElement"}, {"style", "HTMLStyleElement"}, {"table", "HTMLTableElement"},
    {"tbody", "HTMLTableSectionElement"}, {"td", "HTMLTableCellElement"}, {"template", "HTMLTemplateElement"},
    {"textarea", "HTMLTextAreaElement"}, {"tfoot", "HTMLTableSectionElement"}, {"th", "HTMLTableCellElement"},
    {"thead", "HTMLTableSectionElement"}, {"time", "HTMLTimeElement"}, {"title", "HTMLTitleElement"},
    {"tr", "HTMLTableRowElement"}, {"track", "HTMLTrackElement"}, {"ul", "HTMLUListElement"},
    {"video", "HTMLVideoElement"},
};

}  // namespace

// ============================================================================
// Whose document is whose
// ============================================================================

namespace {

// The documents of the thread's pages and frames, by address
std::unordered_map<const DOMNode*, DOMBindings*>& documentOwners() {
    static thread_local std::unordered_map<const DOMNode*, DOMBindings*> owners;
    return owners;
}

void forgetDocumentsOf(const DOMBindings* bindings) {
    auto& owners = documentOwners();
    for (auto it = owners.begin(); it != owners.end();) it = it->second == bindings ? owners.erase(it) : std::next(it);
}

}  // namespace

DOMBindings* DOMBindings::bindingsOf(const DOMNode* node) {
    if (!node) return nullptr;
    if (const NodeBinding* bound = node->binding()) return static_cast<const NodeWrapper*>(bound)->bindings;
    const auto& owners = documentOwners();
    auto found = owners.find(node->nodeType() == NodeType::Document ? node : node->ownerDocument());
    if (found == owners.end()) found = owners.find(shadowIncludingRoot(node));
    return found == owners.end() ? nullptr : found->second;
}

// ============================================================================
// Setup
// ============================================================================

DOMBindings::DOMBindings(VM* vm, ErrorReporter reportError) : vm_(vm), reportError_(std::move(reportError)) {
    installEventTarget();
    // The window is an event target of its own kind
    Object* windowProto = makeInterface("Window", eventTargetProto_);
    auto* window = new WindowObject(this);
    window->setPrototype(windowProto);
    global_ = window;
    // makeInterface put Window and EventTarget on the global object only
    for (const char* name : {"EventTarget", "Window"}) defineHidden(global_, name, vm_->getGlobal(name));
    mutationObservers_ = std::make_unique<MutationObservers>(vm_, *this, [this](const std::exception& ex) {
        reportException(ex);
    });
    mutationObservers_->install(global_);

    installNode();
    installCharacterData();
    installElement();
    installGeometry();
    installDocumentInterface();
    installEvents();
    installComputedStyle();
    installMediaQueries();
    installForms();
    customElements_ = std::make_unique<CustomElements>(*this, vm_);
    customElements_->install(global_, htmlElementProto_);
    installShadowDOM();
    installSVG();
    installTraversal();

    vm_->setNamedGlobals([this](const std::string& name, Value& out) { return namedGlobal(name, out); });

    // Bare addEventListener(...) and friends act on the window
    // (the engine's global object is not the window yet)
    for (const char* name : {"addEventListener", "removeEventListener", "dispatchEvent"}) {
        Value fn = eventTargetProto_->get(name);
        auto* target = static_cast<Function*>(fn.asObject());
        vm_->setGlobal(name, Value::object(retaining(new Function(name, [this, target](const FunctionCallInfo& info) -> Value {
            return vm_->call(target, Value::object(global_), info.arguments());
        }, target->arity()), target)));
    }
}

DOMBindings::~DOMBindings() {
    vm_->setNamedGlobals(nullptr);
    if (auto* window = dynamic_cast<WindowObject*>(global_)) window->bindings = nullptr;
    forgetDocumentsOf(this);
    // No more records or reactions once the page's scripts are gone (the
    // custom elements sink passes records on to the observers: it goes first)
    customElements_.reset();
    mutationObservers_.reset();
    if (wrapperTable_ && !wrapperTable_->gcSwept()) wrapperTable_->bindings = nullptr;
    // Nodes that outlive the page's script objects must not point at them
    // (A wrapper a verify-mode collection swept is never touched again: its
    // node and subtree are left as they are.)
    for (NodeWrapper* w : wrappers_) {
        if (w->gcSwept()) continue;
        if (w->node) w->node->setBinding(nullptr);
        w->node = nullptr;
        w->bindings = nullptr;
    }
    for (NodeWrapper* w : wrappers_) {
        if (!w->gcSwept()) w->owned.reset();
    }
    releaseDetachedNodes();
}

Object* DOMBindings::window() const { return global_; }

void DOMBindings::traceRoots(Tracer& tracer) const {
    tracer.cell(global_);
    tracer.cell(windowProxy_);
    for (const Object* proto : {eventTargetProto_, nodeProto_, elementProto_, htmlElementProto_,
                                characterDataProto_, textProto_, commentProto_, documentProto_,
                                htmlDocumentProto_, fragmentProto_, shadowRootProto_, svgElementProto_,
                                tokenListProto_, nodeListProto_, collectionProto_, formControlsProto_, optionsProto_, eventProto_, uiEventProto_, mouseEventProto_, dragEventProto_,
                                pointerEventProto_, wheelEventProto_, touchEventProto_,
                                styleDeclarationProto_, domRectProto_, matrixProto_, pointProto_, keyboardEventProto_, inputEventProto_,
                                focusEventProto_, submitEventProto_, messageEventProto_, errorEventProto_,
                                promiseRejectionEventProto_, storageEventProto_, localStorage_, sessionStorage_,
                                listItemFn_, listNamedItemFn_,
                                attrNamedItemFn_, allCollection_, mediaQueryListEventProto_}) {
        tracer.cell(proto);
    }
    for (const auto& [_, entry] : svgInterfaces_) tracer.cell(entry.second);
    for (const auto& [_, entry] : tagInterfaces_) tracer.cell(entry.second);
    for (const Object* o : mediaQueryLists_) {
        const auto* list = static_cast<const MediaQueryListObject*>(o);
        if (!list->listeners.empty() || list->onchange.isObject()) tracer.cell(list);
    }
    if (mutationObservers_) mutationObservers_->traceRoots(tracer);
    if (customElements_) customElements_->traceRoots(tracer);
    // A wrapper whose node is alive lives with it, unless the node is kept
    // only by a wrapper (that wrapper's trace covers it)
    // A removed tree lives whole while any wrapper in it does. The DOM makes
    // those edges (a node wrapped, appended or removed), not a JS write, so
    // no write barrier sees them: a tree with a wrapper already reached (an
    // old one in a minor collection; one an earlier step of a major marked)
    // is traced from here.
    std::unordered_set<const NodeWrapper*> keepers;
    for (const NodeWrapper* w : wrappers_) {
        if (w->gcSwept() || !w->node) continue;
        const NodeWrapper* keeper = NodeWrapper::keeperOf(w->node);
        if (!keeper) tracer.cell(w);
        else if (tracer.hasReached(w)) keepers.insert(keeper);
    }
    for (const NodeWrapper* keeper : keepers) {
        tracer.cell(keeper);
        keeper->traceTree(tracer);
    }
}

Object* DOMBindings::makeInterface(const std::string& name, Object* parentProto, Object* existingProto) {
    Object* proto = keep(existingProto ? existingProto : new Object());
    proto->setPrototype(parentProto ? parentProto : vm_->intrinsic(VM::Intrinsic::Object));
    auto* ctor = new Function(name, [name](const FunctionCallInfo&) -> Value {
        throw JSError("TypeError", "Illegal constructor: " + name);
    }, 0);
    ctor->set("prototype", Value::object(proto));
    defineHidden(proto, "constructor", Value::object(ctor));
    vm_->setGlobal(name, Value::object(ctor));
    if (global_) defineHidden(global_, name, Value::object(ctor));
    return proto;
}

// ----------------------------------------------------------------------------
// EventTarget
// ----------------------------------------------------------------------------

void DOMBindings::installEventTarget() {
    eventTargetProto_ = makeInterface("EventTarget", nullptr);
    // new EventTarget() works (libraries use it as an event emitter)
    Object* proto = eventTargetProto_;
    auto* ctor = new Function("EventTarget", [proto](const FunctionCallInfo&) -> Value {
        auto* target = new EventTargetObject();
        target->setPrototype(proto);
        return Value::object(target);
    }, 0);
    ctor->set("prototype", Value::object(proto));
    defineHidden(proto, "constructor", Value::object(ctor));
    vm_->setGlobal("EventTarget", Value::object(ctor));

    auto thisTarget = [](const FunctionCallInfo& info, const char* name) {
        Value t = info.thisValue();
        // (a WindowProxy stands for its window)
        auto* target = t.isObject() ? dynamic_cast<EventTargetObject*>(Zepra::Runtime::Proxy::behind(t.asObject())) : nullptr;
        if (!target) illegalInvocation(name);
        return target;
    };
    // options: a boolean (capture) or { capture, once, passive }
    auto readOptions = [this](const Value& options, Listener& l) {
        if (options.isObject()) {
            l.capture = vm_->getMember(options, "capture").toBoolean();
            l.once = vm_->getMember(options, "once").toBoolean();
            l.passive = vm_->getMember(options, "passive").toBoolean();
            Value signal = vm_->getMember(options, "signal");
            if (signal.isObject()) l.signal = signal;
        } else {
            l.capture = options.toBoolean();
        }
    };
    auto sameCallback = [](const Value& a, const Value& b) {
        return a.isObject() && b.isObject() && a.asObject() == b.asObject();
    };

    method(eventTargetProto_, "addEventListener", 2, [this, thisTarget, readOptions, sameCallback](const FunctionCallInfo& info) -> Value {
        EventTargetObject* target = thisTarget(info, "addEventListener");
        Value callback = info.argument(1);
        if (!callback.isObject()) return Value::undefined();
        auto l = std::make_shared<Listener>();
        l->type = argString(info, 0);
        l->callback = callback;
        readOptions(info.argument(2), *l);
        if (signalAborted(vm_, l->signal)) return Value::undefined();
        for (const auto& existing : target->listeners) {
            if (existing->type == l->type && existing->capture == l->capture && sameCallback(existing->callback, callback)) {
                return Value::undefined();
            }
        }
        target->gcWrite(l->callback);
        target->gcWrite(l->signal);
        const bool imageEvent = l->type == "load" || l->type == "error";
        target->listeners.push_back(std::move(l));
        if (imageEvent) {
            auto* w = dynamic_cast<NodeWrapper*>(target);
            DOMElement* e = w ? asElement(w->node) : nullptr;
            if (e && e->tagName() == "img") withImage(e);
        }
        return Value::undefined();
    });
    method(eventTargetProto_, "removeEventListener", 2, [thisTarget, readOptions, sameCallback](const FunctionCallInfo& info) -> Value {
        EventTargetObject* target = thisTarget(info, "removeEventListener");
        Listener match;
        readOptions(info.argument(2), match);
        const std::string type = argString(info, 0);
        auto& list = target->listeners;
        for (auto it = list.begin(); it != list.end(); ++it) {
            if ((*it)->type == type && (*it)->capture == match.capture && sameCallback((*it)->callback, info.argument(1))) {
                (*it)->removed = true;
                list.erase(it);
                break;
            }
        }
        return Value::undefined();
    });
    method(eventTargetProto_, "dispatchEvent", 1, [this, thisTarget](const FunctionCallInfo& info) -> Value {
        EventTargetObject* target = thisTarget(info, "dispatchEvent");
        Value e = info.argument(0);
        auto* event = e.isObject() ? dynamic_cast<EventObject*>(e.asObject()) : nullptr;
        if (!event) {
            throw JSError("TypeError", "Failed to execute 'dispatchEvent' on 'EventTarget': parameter 1 is not of type 'Event'.");
        }
        event->trusted = false;
        // A made-up click follows a link too (DOM "legacy activation behavior")
        DOMElement* link = nullptr;
        if (event->type == "click" && hasPrototype(event, mouseEventProto_)) {
            if (auto* w = dynamic_cast<NodeWrapper*>(static_cast<Object*>(target)); w && w->node)
                link = linkElementOf(asElement(w->node), event->bubbles);
        }
        const bool notCanceled = dispatch(target, event);
        if (notCanceled) followLink(link);
        return Value::boolean(notCanceled);
    });
}

// ----------------------------------------------------------------------------
// Node
// ----------------------------------------------------------------------------

void DOMBindings::installNode() {
    nodeProto_ = makeInterface("Node", eventTargetProto_);
    Object* nodeCtor = nodeProto_->get("constructor").asObject();
    const std::pair<const char*, double> kConstants[] = {
        {"ELEMENT_NODE", 1}, {"ATTRIBUTE_NODE", 2}, {"TEXT_NODE", 3}, {"CDATA_SECTION_NODE", 4},
        {"PROCESSING_INSTRUCTION_NODE", 7}, {"COMMENT_NODE", 8}, {"DOCUMENT_NODE", 9},
        {"DOCUMENT_TYPE_NODE", 10}, {"DOCUMENT_FRAGMENT_NODE", 11},
        {"DOCUMENT_POSITION_DISCONNECTED", 1}, {"DOCUMENT_POSITION_PRECEDING", 2},
        {"DOCUMENT_POSITION_FOLLOWING", 4}, {"DOCUMENT_POSITION_CONTAINS", 8},
        {"DOCUMENT_POSITION_CONTAINED_BY", 16},
    };
    for (const auto& [name, value] : kConstants) {
        constant(nodeCtor, name, value);
        constant(nodeProto_, name, value);
    }

    // item(i) for the arrays that stand in for NodeList and HTMLCollection
    listItemFn_ = new Function("item", [](const FunctionCallInfo& info) -> Value {
        Value t = info.thisValue();
        if (!t.isObject()) return Value::null();
        double i = info.argument(0).toNumber();
        if (!(i >= 0) || i >= static_cast<double>(t.asObject()->length())) return Value::null();
        return t.asObject()->get(static_cast<uint32_t>(i));
    }, 1);
    // HTMLCollection.namedItem(name): the first element whose id, else
    // name, is `name` (form.elements.namedItem("email"))
    listNamedItemFn_ = new Function("namedItem", [this](const FunctionCallInfo& info) -> Value {
        Value t = info.thisValue();
        if (!t.isObject()) return Value::null();
        std::string name = info.argument(0).toString();
        if (name.empty()) return Value::null();
        Object* list = t.asObject();
        Value byName = Value::null();
        for (uint32_t i = 0; i < list->length(); i++) {
            Value item = list->get(i);
            if (!item.isObject()) continue;
            auto* element = dynamic_cast<DOMElement*>(DOMBindings::nodeOf(item.asObject()));
            if (!element) continue;
            if (element->attributeRef("id") == name) return item;
            if (byName.isNull() && element->attributeRef("name") == name) byName = item;
        }
        return byName;
    }, 1);
    // NamedNodeMap.getNamedItem / getNamedItemNS over the attributes
    // snapshot: the Attr whose qualified name matches, else null
    attrNamedItemFn_ = new Function("getNamedItem", [](const FunctionCallInfo& info) -> Value {
        Value t = info.thisValue();
        if (!t.isObject() || info.argumentCount() == 0) return Value::null();
        // getNamedItemNS(namespace, localName) passes the name second
        const bool ns = info.argumentCount() > 1;
        // (the name as given first: an SVG element's viewBox keeps its case)
        const std::string given = info.argument(ns ? 1 : 0).toString();
        Object* list = t.asObject();
        const size_t n = list->length();
        for (const std::string& want : {given, lower(given)}) {
            for (size_t i = 0; i < n; ++i) {
                Value attr = list->get(static_cast<uint32_t>(i));
                if (attr.isObject() && attr.asObject()->get("name").toString() == want) return attr;
            }
        }
        return Value::null();
    }, 1);

    Object* p = nodeProto_;
    accessor(p, "nodeType", on<DOMNode>("nodeType", [](DOMNode& n, const Info&) {
        return Value::number(static_cast<double>(n.nodeType()));
    }));
    accessor(p, "nodeName", on<DOMNode>("nodeName", [](DOMNode& n, const Info&) {
        // (an HTML element's name is in upper case; an SVG element's is as it is)
        if (n.nodeType() == NodeType::Element && !static_cast<DOMElement&>(n).svgNamespace()) return str(upper(n.nodeName()));
        return str(n.nodeName());
    }));
    accessor(p, "nodeValue",
        on<DOMNode>("nodeValue", [](DOMNode& n, const Info&) {
            bool data = n.nodeType() == NodeType::Text || n.nodeType() == NodeType::Comment;
            return data ? str(n.nodeValue()) : Value::null();
        }),
        on<DOMNode>("nodeValue", [](DOMNode& n, const Info& info) {
            Value v = info.argument(0);
            if (n.nodeType() == NodeType::Text || n.nodeType() == NodeType::Comment) {
                n.setNodeValue(v.isNull() ? "" : v.toString());
            }
            return Value::undefined();
        }));
    accessor(p, "textContent",
        on<DOMNode>("textContent", [](DOMNode& n, const Info&) {
            return n.nodeType() == NodeType::Document ? Value::null() : str(textOf(n));
        }),
        on<DOMNode>("textContent", [this](DOMNode& n, const Info& info) {
            Value v = info.argument(0);
            setText(&n, v.isNullOrUndefined() ? "" : v.toString());
            return Value::undefined();
        }));
    accessor(p, "parentNode", on<DOMNode>("parentNode", [this](DOMNode& n, const Info&) { return wrap(n.parentNode()); }));
    accessor(p, "parentElement", on<DOMNode>("parentElement", [this](DOMNode& n, const Info&) {
        return wrap(asElement(n.parentNode()));
    }));
    accessor(p, "childNodes", on<DOMNode>("childNodes", [this](DOMNode& n, const Info&) {
        NodeWrapper* w = wrapperOf(&n);
        if (!w->childNodes) {
            w->childNodes = Zepra::Runtime::collectable(new LiveList(w, nullptr));
            w->gcWrite(w->childNodes);
            w->childNodes->setPrototype(nodeListProto_);
        }
        return Value::object(w->childNodes);
    }));
    accessor(p, "firstChild", on<DOMNode>("firstChild", [this](DOMNode& n, const Info&) { return wrap(n.firstChild()); }));
    accessor(p, "lastChild", on<DOMNode>("lastChild", [this](DOMNode& n, const Info&) { return wrap(n.lastChild()); }));
    accessor(p, "previousSibling", on<DOMNode>("previousSibling", [this](DOMNode& n, const Info&) { return wrap(n.previousSibling()); }));
    accessor(p, "nextSibling", on<DOMNode>("nextSibling", [this](DOMNode& n, const Info&) { return wrap(n.nextSibling()); }));
    accessor(p, "ownerDocument", on<DOMNode>("ownerDocument", [this](DOMNode& n, const Info&) {
        return n.nodeType() == NodeType::Document ? Value::null() : wrap(n.ownerDocument() ? n.ownerDocument() : document_);
    }));
    accessor(p, "isConnected", on<DOMNode>("isConnected", [](DOMNode& n, const Info&) {
        // In a document: this page's or one script made
        return Value::boolean(shadowIncludingRoot(&n)->nodeType() == NodeType::Document);
    }));

    method(p, "hasChildNodes", 0, on<DOMNode>("hasChildNodes", [](DOMNode& n, const Info&) {
        return Value::boolean(n.hasChildNodes());
    }));
    method(p, "contains", 1, on<DOMNode>("contains", [this](DOMNode& n, const Info& info) {
        DOMNode* other = nodeArg(info, 0, "contains", true);
        for (DOMNode* o = other; o; o = o->parentNode()) if (o == &n) return Value::boolean(true);
        return Value::boolean(false);
    }));
    method(p, "isSameNode", 1, on<DOMNode>("isSameNode", [this](DOMNode& n, const Info& info) {
        return Value::boolean(nodeArg(info, 0, "isSameNode", true) == &n);
    }));
    method(p, "getRootNode", 0, on<DOMNode>("getRootNode", [this](DOMNode& n, const Info& info) {
        // A shadow root for nodes in a shadow tree, unless { composed: true }
        Value options = info.argument(0);
        bool composed = options.isObject() && vm_->getMember(options, "composed").toBoolean();
        return wrap(composed ? shadowIncludingRoot(&n) : treeRoot(&n));
    }));
    method(p, "appendChild", 1, on<DOMNode>("appendChild", [this](DOMNode& n, const Info& info) {
        DOMNode* child = nodeArg(info, 0, "appendChild", false);
        insert(&n, child, nullptr, "appendChild");
        return info.argument(0);
    }));
    method(p, "insertBefore", 2, on<DOMNode>("insertBefore", [this](DOMNode& n, const Info& info) {
        DOMNode* child = nodeArg(info, 0, "insertBefore", false);
        DOMNode* before = nodeArg(info, 1, "insertBefore", true);
        insert(&n, child, before, "insertBefore");
        return info.argument(0);
    }));
    method(p, "removeChild", 1, on<DOMNode>("removeChild", [this](DOMNode& n, const Info& info) {
        DOMNode* child = nodeArg(info, 0, "removeChild", false);
        if (child->parentNode() != &n) {
            throwDOMException("NotFoundError", "Failed to execute 'removeChild' on 'Node': The node to be removed is not a child of this node.");
        }
        wrapperOf(child)->owned = n.removeChild(child);
        return info.argument(0);
    }));
    method(p, "replaceChild", 2, on<DOMNode>("replaceChild", [this](DOMNode& n, const Info& info) {
        DOMNode* replacement = nodeArg(info, 0, "replaceChild", false);
        DOMNode* old = nodeArg(info, 1, "replaceChild", false);
        if (old->parentNode() != &n) {
            throwDOMException("NotFoundError", "Failed to execute 'replaceChild' on 'Node': The node to be replaced is not a child of this node.");
        }
        if (replacement != old) {
            insert(&n, replacement, old, "replaceChild");
            wrapperOf(old)->owned = n.removeChild(old);
        }
        return info.argument(1);
    }));
    method(p, "cloneNode", 1, on<DOMNode>("cloneNode", [this](DOMNode& n, const Info& info) {
        if (n.nodeType() == NodeType::Document) {
            throwDOMException("NotSupportedError", "Failed to execute 'cloneNode' on 'Node': Cloning a document is not supported.");
        }
        if (asShadowRoot(&n)) {
            throwDOMException("NotSupportedError", "Failed to execute 'cloneNode' on 'Node': ShadowRoot nodes are not clonable.");
        }
        std::unique_ptr<DOMNode> clone = n.cloneNode(info.argument(0).toBoolean());
        DOMNode* raw = clone.get();
        Value result = own(std::move(clone));
        // Clones of defined custom elements are upgraded (not those cloned
        // from template contents: those live in an inert document)
        auto* root = treeRoot(&n);
        bool inert = root->nodeType() == NodeType::DocumentFragment &&
                     static_cast<DOMDocumentFragment*>(root)->templateHost();
        if (!inert) customElements_->enqueueUpgrades(raw);
        return result;
    }));
    method(p, "toString", 0, on<DOMNode>("toString", [this](DOMNode& n, const Info&) {
        return str("[object " + interfaceName(&n) + "]");
    }));

    // ParentNode members, shared by elements, documents and fragments
    auto parentNodeMembers = [this](Object* proto) {
        accessor(proto, "children", on<DOMNode>("children", [this](DOMNode& n, const Info&) {
            NodeWrapper* w = wrapperOf(&n);
            if (!w->children) {
                w->children = liveCollection(&n, [](DOMNode& of) { return elementChildren(of); }).asObject();
                w->gcWrite(w->children);
            }
            return Value::object(w->children);
        }));
        accessor(proto, "childElementCount", on<DOMNode>("childElementCount", [](DOMNode& n, const Info&) {
            return Value::number(static_cast<double>(elementChildren(n).size()));
        }));
        accessor(proto, "firstElementChild", on<DOMNode>("firstElementChild", [this](DOMNode& n, const Info&) {
            return wrap(firstElementChild(n));
        }));
        accessor(proto, "lastElementChild", on<DOMNode>("lastElementChild", [this](DOMNode& n, const Info&) {
            return wrap(lastElementChild(n));
        }));
        method(proto, "querySelector", 1, on<DOMNode>("querySelector", [this](DOMNode& n, const Info& info) {
            const std::string selector = readSelector(info, "querySelector", n);
            std::vector<DOMElement*> found;
            matching(selector, [&] { found = selectDescendants(&n, selector, true); });
            return found.empty() ? Value::null() : wrap(found.front());
        }));
        method(proto, "querySelectorAll", 1, on<DOMNode>("querySelectorAll", [this](DOMNode& n, const Info& info) {
            const std::string selector = readSelector(info, "querySelectorAll", n);
            std::vector<DOMElement*> found;
            matching(selector, [&] { found = selectDescendants(&n, selector); });
            return elementList(found);
        }));
        method(proto, "getElementsByTagName", 1, on<DOMNode>("getElementsByTagName", [this](DOMNode& n, const Info& info) {
            return liveCollection(&n, [tag = lower(argString(info, 0))](DOMNode& of) {
                std::vector<DOMElement*> found;
                collectByTag(of, tag, found);
                return found;
            });
        }));
        method(proto, "getElementsByClassName", 1, on<DOMNode>("getElementsByClassName", [this](DOMNode& n, const Info& info) {
            return liveCollection(&n, [names = argString(info, 0)](DOMNode& of) {
                return descendantsWithClasses(&of, names);
            });
        }));
        method(proto, "append", 0, on<DOMNode>("append", [this](DOMNode& n, const Info& info) {
            insertNodes(&n, info, nullptr, "append");
            return Value::undefined();
        }));
        method(proto, "prepend", 0, on<DOMNode>("prepend", [this](DOMNode& n, const Info& info) {
            insertNodes(&n, info, n.firstChild(), "prepend");
            return Value::undefined();
        }));
        method(proto, "replaceChildren", 0, on<DOMNode>("replaceChildren", [this](DOMNode& n, const Info& info) {
            MutationObservers::ReplaceScope replacing(mutationObservers_.get(), &n);
            removeAllChildren(&n);
            insertNodes(&n, info, nullptr, "replaceChildren");
            return Value::undefined();
        }));
    };
    elementProto_ = makeInterface("Element", nodeProto_);
    documentProto_ = makeInterface("Document", nodeProto_);
    fragmentProto_ = makeInterface("DocumentFragment", nodeProto_);
    parentNodeMembers(elementProto_);
    parentNodeMembers(documentProto_);
    parentNodeMembers(fragmentProto_);
}

// ----------------------------------------------------------------------------
// CharacterData, Text, Comment
// ----------------------------------------------------------------------------

void DOMBindings::installCharacterData() {
    characterDataProto_ = makeInterface("CharacterData", nodeProto_);
    textProto_ = makeInterface("Text", characterDataProto_);
    commentProto_ = makeInterface("Comment", characterDataProto_);
    Object* p = characterDataProto_;
    accessor(p, "data",
        on<DOMNode>("data", [](DOMNode& n, const Info&) { return str(n.nodeValue()); }),
        on<DOMNode>("data", [](DOMNode& n, const Info& info) {
            Value v = info.argument(0);
            n.setNodeValue(v.isNull() ? "" : v.toString());
            return Value::undefined();
        }));
    // Offsets and counts are in UTF-16 code units (DOM §4.10); the data is UTF-8
    static const auto unitCount = [](const std::string& text) {
        size_t units = 0;
        for (unsigned char c : text) {
            if ((c & 0xC0) == 0x80) continue;      // a continuation byte
            units += c >= 0xF0 ? 2 : 1;            // outside the BMP: a surrogate pair
        }
        return units;
    };
    // The byte where code unit `offset` starts (the end when it is past it;
    // an offset inside a surrogate pair is the start of that character)
    static const auto byteAt = [](const std::string& text, size_t offset) {
        size_t units = 0, i = 0;
        while (i < text.size()) {
            const unsigned char c = static_cast<unsigned char>(text[i]);
            const size_t width = c >= 0xF0 ? 2 : 1;
            if (units + width > offset) break;
            units += width;
            i++;
            while (i < text.size() && (static_cast<unsigned char>(text[i]) & 0xC0) == 0x80) i++;
        }
        return i;
    };
    // Web IDL "unsigned long": NaN is 0, a negative number wraps round
    static const auto unsignedLong = [](const Value& v) -> double {
        const double n = std::trunc(v.toNumber());
        if (!std::isfinite(n)) return 0;
        const double wrapped = std::fmod(n, 4294967296.0);
        return wrapped < 0 ? wrapped + 4294967296.0 : wrapped;
    };
    // "Replace data" (DOM §4.10): `count` units from `offset` become `with`
    auto replaceData = [this](DOMNode& n, const char* method, double offset, double count,
                                       const std::string& with) {
        const std::string text = n.nodeValue();
        const size_t length = unitCount(text);
        if (!(offset >= 0) || offset > static_cast<double>(length)) {
            throwDOMException("IndexSizeError", std::string("Failed to execute '") + method +
                              "' on 'CharacterData': The offset " + std::to_string(static_cast<long long>(offset)) +
                              " is larger than the node's length (" + std::to_string(length) + ").");
        }
        const size_t from = static_cast<size_t>(offset);
        const size_t to = !(count >= 0) || count > static_cast<double>(length - from) ? length : from + static_cast<size_t>(count);
        const size_t a = byteAt(text, from), b = byteAt(text, to);
        n.setNodeValue(text.substr(0, a) + with + text.substr(b));
    };
    accessor(p, "length", on<DOMNode>("length", [](DOMNode& n, const Info&) {
        return Value::number(static_cast<double>(unitCount(n.nodeValue())));
    }));
    method(p, "appendData", 1, on<DOMNode>("appendData", [](DOMNode& n, const Info& info) {
        n.setNodeValue(n.nodeValue() + argString(info, 0));
        return Value::undefined();
    }));
    method(p, "substringData", 2, on<DOMNode>("substringData", [this](DOMNode& n, const Info& info) {
        const std::string text = n.nodeValue();
        const size_t length = unitCount(text);
        const double offset = unsignedLong(info.argument(0)), count = unsignedLong(info.argument(1));
        if (!(offset >= 0) || offset > static_cast<double>(length)) {
            throwDOMException("IndexSizeError", "Failed to execute 'substringData' on 'CharacterData': The offset " +
                              std::to_string(static_cast<long long>(offset)) + " is larger than the node's length (" +
                              std::to_string(length) + ").");
        }
        const size_t from = static_cast<size_t>(offset);
        const size_t to = !(count >= 0) || count > static_cast<double>(length - from) ? length : from + static_cast<size_t>(count);
        const size_t a = byteAt(text, from), b = byteAt(text, to);
        return str(text.substr(a, b - a));
    }));
    method(p, "insertData", 2, on<DOMNode>("insertData", [replaceData](DOMNode& n, const Info& info) {
        replaceData(n, "insertData", unsignedLong(info.argument(0)), 0, argString(info, 1));
        return Value::undefined();
    }));
    method(p, "deleteData", 2, on<DOMNode>("deleteData", [replaceData](DOMNode& n, const Info& info) {
        replaceData(n, "deleteData", unsignedLong(info.argument(0)), unsignedLong(info.argument(1)), "");
        return Value::undefined();
    }));
    method(p, "replaceData", 3, on<DOMNode>("replaceData", [replaceData](DOMNode& n, const Info& info) {
        replaceData(n, "replaceData", unsignedLong(info.argument(0)), unsignedLong(info.argument(1)), argString(info, 2));
        return Value::undefined();
    }));
    // Text.splitText(offset): the data from `offset` on moves to a new text
    // node, which follows this one in its parent
    method(textProto_, "splitText", 1, on<DOMNode>("splitText", [this](DOMNode& n, const Info& info) {
        const std::string text = n.nodeValue();
        const size_t length = unitCount(text);
        const double offset = unsignedLong(info.argument(0));
        if (!(offset >= 0) || offset > static_cast<double>(length)) {
            throwDOMException("IndexSizeError", "Failed to execute 'splitText' on 'Text': The offset " +
                              std::to_string(static_cast<long long>(offset)) + " is larger than the Text node's length.");
        }
        const size_t at = byteAt(text, static_cast<size_t>(offset));
        std::unique_ptr<DOMNode> tail = std::make_unique<DOMText>(text.substr(at));
        DOMNode* made = tail.get();
        if (DOMNode* parent = n.parentNode()) {
            parent->insertBefore(std::move(tail), n.nextSibling());
            scriptChildrenChanged(parent);
        } else {
            wrapperOf(made)->owned = std::move(tail);
        }
        n.setNodeValue(text.substr(0, at));
        return wrap(made);
    }));
    // ChildNode members of text and comments (DOM §4.2.8): Svelte and other
    // compilers place nodes with anchor.before(node) on a text or comment anchor
    method(p, "remove", 0, on<DOMNode>("remove", [this](DOMNode& n, const Info&) {
        if (DOMNode* parent = n.parentNode()) wrapperOf(&n)->owned = parent->removeChild(&n);
        return Value::undefined();
    }));
    // Where the arguments go when they replace or follow this node: its first
    // following sibling that is not one of them
    auto viableNextSibling = [](DOMNode& n, const Info& info) {
        std::unordered_set<DOMNode*> args;
        for (size_t i = 0; i < info.argumentCount(); i++) {
            Value v = info.argument(i);
            if (auto* w = v.isObject() ? dynamic_cast<NodeWrapper*>(v.asObject()) : nullptr) args.insert(w->node);
        }
        DOMNode* next = n.nextSibling();
        while (next && args.count(next)) next = next->nextSibling();
        return next;
    };
    method(p, "before", 0, on<DOMNode>("before", [this](DOMNode& n, const Info& info) {
        if (DOMNode* parent = n.parentNode()) insertNodes(parent, info, &n, "before");
        return Value::undefined();
    }));
    method(p, "after", 0, on<DOMNode>("after", [this, viableNextSibling](DOMNode& n, const Info& info) {
        if (DOMNode* parent = n.parentNode()) insertNodes(parent, info, viableNextSibling(n, info), "after");
        return Value::undefined();
    }));
    method(p, "replaceWith", 0, on<DOMNode>("replaceWith", [this, viableNextSibling](DOMNode& n, const Info& info) {
        DOMNode* parent = n.parentNode();
        if (!parent) return Value::undefined();
        DOMNode* next = viableNextSibling(n, info);
        if (n.parentNode() == parent) wrapperOf(&n)->owned = parent->removeChild(&n);
        insertNodes(parent, info, next, "replaceWith");
        return Value::undefined();
    }));
    accessor(p, "previousElementSibling", on<DOMNode>("previousElementSibling", [this](DOMNode& n, const Info&) {
        DOMNode* s = n.previousSibling();
        while (s && !asElement(s)) s = s->previousSibling();
        return wrap(s);
    }));
    accessor(p, "nextElementSibling", on<DOMNode>("nextElementSibling", [this](DOMNode& n, const Info&) {
        DOMNode* s = n.nextSibling();
        while (s && !asElement(s)) s = s->nextSibling();
        return wrap(s);
    }));
    accessor(textProto_, "wholeText", on<DOMNode>("wholeText", [](DOMNode& n, const Info&) { return str(n.nodeValue()); }));
}

// ----------------------------------------------------------------------------
// Element and HTMLElement
// ----------------------------------------------------------------------------

void DOMBindings::installElement() {
    Object* p = elementProto_;

    // Names in the SVG namespace keep their case (DOM §4.9: tagName is upper
    // case only for HTML elements; linearGradient, viewBox)
    accessor(p, "tagName", on<DOMElement>("tagName", [](DOMElement& e, const Info&) {
        return str(e.svgNamespace() ? e.tagName() : upper(e.tagName()));
    }));
    accessor(p, "localName", on<DOMElement>("localName", [](DOMElement& e, const Info&) {
        return str(e.svgNamespace() ? e.tagName() : lower(e.tagName()));
    }));
    accessor(p, "namespaceURI", on<DOMElement>("namespaceURI", [this](DOMElement& e, const Info&) {
        return str(svgInterfaceOf(&e) ? "http://www.w3.org/2000/svg" : "http://www.w3.org/1999/xhtml");
    }));
    // Reflected string attributes: element.id = "x" sets id="x"
    auto reflect = [this](Object* proto, const char* property, const char* attribute) {
        std::string attr = attribute;
        accessor(proto, property,
            on<DOMElement>(property, [attr](DOMElement& e, const Info&) { return str(e.getAttribute(attr)); }),
            on<DOMElement>(property, [this, attr](DOMElement& e, const Info& info) {
                e.setAttribute(attr, info.argument(0).toString());
                if (attr == "src") frameSourceSet(&e);
                return Value::undefined();
            }));
    };
    reflect(p, "id", "id");
    reflect(p, "className", "class");
    reflect(p, "slot", "slot");

    accessor(p, "classList", on<DOMElement>("classList", [this](DOMElement& e, const Info& info) {
        NodeWrapper* w = thisWrapper(info, "classList");
        if (!w->classList) {
            w->classList = Zepra::Runtime::collectable(new TokenListObject(w, "class"));
            w->gcWrite(w->classList);
            w->classList->setPrototype(tokenListProto_);
        }
        (void)e;
        return Value::object(w->classList);
    }), on<DOMElement>("classList", [](DOMElement& e, const Info& info) {
        e.setAttribute("class", info.argument(0).toString());
        return Value::undefined();
    }));
    accessor(p, "attributes", on<DOMElement>("attributes", [this](DOMElement& e, const Info&) {
        auto* list = Zepra::Runtime::collectable(new Array());
        for (const auto& [name, value] : e.attributes()) {
            auto* attr = Zepra::Runtime::collectable(new Object());
            attr->setPrototype(vm_->intrinsic(VM::Intrinsic::Object));
            attr->set("name", str(name));
            attr->set("localName", str(name));
            attr->set("value", str(value));
            attr->set("nodeName", str(name));
            attr->set("nodeType", Value::number(2));
            attr->set("namespaceURI", Value::null());
            attr->set("prefix", Value::null());
            attr->set("specified", Value::boolean(true));
            attr->set("ownerElement", wrap(&e));
            list->push(Value::object(attr));
        }
        defineHidden(list, "item", Value::object(listItemFn_));
        defineHidden(list, "getNamedItem", Value::object(attrNamedItemFn_));
        defineHidden(list, "getNamedItemNS", Value::object(attrNamedItemFn_));
        return Value::object(list);
    }));
    // An attribute name is lowercased on an HTML element only (DOM §4.9.2):
    // on an SVG element viewBox stays viewBox
    static const auto attrName = [](const DOMElement& e, std::string name) {
        return e.svgNamespace() ? name : lower(std::move(name));
    };
    method(p, "getAttribute", 1, on<DOMElement>("getAttribute", [](DOMElement& e, const Info& info) {
        std::string name = attrName(e, argString(info, 0));
        return e.hasAttribute(name) ? str(e.getAttribute(name)) : Value::null();
    }));
    method(p, "getAttributeNS", 2, on<DOMElement>("getAttributeNS", [](DOMElement& e, const Info& info) {
        std::string name = attrName(e, argString(info, 1));
        return e.hasAttribute(name) ? str(e.getAttribute(name)) : Value::null();
    }));
    method(p, "setAttribute", 2, on<DOMElement>("setAttribute", [this](DOMElement& e, const Info& info) {
        std::string name = attrName(e, argString(info, 0));
        if (name.empty()) {
            throwDOMException("InvalidCharacterError", "Failed to execute 'setAttribute' on 'Element': '' is not a valid attribute name.");
        }
        e.setAttribute(name, argString(info, 1));
        if (canvases_) canvases_->attributeChanged(&e, name);
        scriptAttributeChanged(&e, name);
        return Value::undefined();
    }));
    method(p, "setAttributeNS", 3, on<DOMElement>("setAttributeNS", [this](DOMElement& e, const Info& info) {
        std::string name = attrName(e, argString(info, 1));
        e.setAttribute(name, argString(info, 2));
        if (canvases_) canvases_->attributeChanged(&e, name);
        return Value::undefined();
    }));
    method(p, "removeAttribute", 1, on<DOMElement>("removeAttribute", [this](DOMElement& e, const Info& info) {
        const std::string name = attrName(e, argString(info, 0));
        const bool had = e.hasAttribute(name);
        e.removeAttribute(name);
        if (canvases_ && had) canvases_->attributeChanged(&e, name);
        return Value::undefined();
    }));
    method(p, "hasAttribute", 1, on<DOMElement>("hasAttribute", [](DOMElement& e, const Info& info) {
        return Value::boolean(e.hasAttribute(attrName(e, argString(info, 0))));
    }));
    method(p, "hasAttributes", 0, on<DOMElement>("hasAttributes", [](DOMElement& e, const Info&) {
        return Value::boolean(!e.attributes().empty());
    }));
    method(p, "toggleAttribute", 1, on<DOMElement>("toggleAttribute", [](DOMElement& e, const Info& info) {
        std::string name = attrName(e, argString(info, 0));
        bool present = e.hasAttribute(name);
        bool want = info.argumentCount() > 1 ? info.argument(1).toBoolean() : !present;
        if (want && !present) e.setAttribute(name, "");
        if (!want && present) e.removeAttribute(name);
        return Value::boolean(want);
    }));
    method(p, "getAttributeNames", 0, on<DOMElement>("getAttributeNames", [](DOMElement& e, const Info&) {
        auto* list = Zepra::Runtime::collectable(new Array());
        for (const auto& kv : e.attributes()) list->push(str(kv.first));
        return Value::object(list);
    }));

    accessor(p, "innerHTML",
        on<DOMElement>("innerHTML", [](DOMElement& e, const Info&) { return str(e.innerHTML()); }),
        on<DOMElement>("innerHTML", [this](DOMElement& e, const Info& info) {
            Value v = info.argument(0);
            // A template's markup goes to its contents
            DOMNode* target = &e;
            if (DOMDocumentFragment* content = e.templateContent()) target = content;
            auto nodes = parseFragment(v.isNull() ? "" : v.toString(), &e);
            MutationObservers::ReplaceScope replacing(mutationObservers_.get(), target);
            removeAllChildren(target);
            for (auto& node : nodes) target->appendChild(std::move(node));
            scriptChildrenChanged(&e);
            return Value::undefined();
        }));
    accessor(p, "outerHTML",
        on<DOMElement>("outerHTML", [](DOMElement& e, const Info&) { return str(e.outerHTML()); }),
        on<DOMElement>("outerHTML", [this](DOMElement& e, const Info& info) {
            DOMNode* parent = e.parentNode();
            if (!parent) return Value::undefined();
            if (parent->nodeType() == NodeType::Document) {
                throwDOMException("NoModificationAllowedError", "Failed to set the 'outerHTML' property on 'Element': This element's parent is of type '#document'.");
            }
            for (auto& node : parseFragment(argString(info, 0), parent)) parent->insertBefore(std::move(node), &e);
            wrapperOf(&e)->owned = parent->removeChild(&e);
            return Value::undefined();
        }));
    // innerText as textContent (no layout-aware line breaks)
    accessor(p, "innerText",
        on<DOMElement>("innerText", [](DOMElement& e, const Info&) { return str(textOf(e)); }),
        on<DOMElement>("innerText", [this](DOMElement& e, const Info& info) {
            setText(&e, info.argument(0).toString());
            return Value::undefined();
        }));

    // insertAdjacentHTML / Element / Text: where is beforebegin, afterbegin, beforeend or afterend
    auto adjacent = [this](DOMElement& e, const std::string& where, const char* method,
                           const std::function<void(DOMNode* parent, DOMNode* before)>& insertAt) {
        std::string w = lower(where);
        if (w == "afterbegin") insertAt(&e, e.firstChild());
        else if (w == "beforeend") insertAt(&e, nullptr);
        else if (w == "beforebegin" || w == "afterend") {
            DOMNode* parent = e.parentNode();
            if (!parent) return false;
            insertAt(parent, w == "beforebegin" ? static_cast<DOMNode*>(&e) : e.nextSibling());
        } else {
            throwDOMException("SyntaxError", std::string("Failed to execute '") + method + "' on 'Element': The value provided ('" +
                              where + "') is not one of 'beforeBegin', 'afterBegin', 'beforeEnd', or 'afterEnd'.");
        }
        return true;
    };
    method(p, "insertAdjacentHTML", 2, on<DOMElement>("insertAdjacentHTML", [this, adjacent](DOMElement& e, const Info& info) {
        std::string html = argString(info, 1);
        adjacent(e, argString(info, 0), "insertAdjacentHTML", [&](DOMNode* parent, DOMNode* before) {
            for (auto& node : parseFragment(html, parent)) parent->insertBefore(std::move(node), before);
        });
        return Value::undefined();
    }));
    method(p, "insertAdjacentElement", 2, on<DOMElement>("insertAdjacentElement", [this, adjacent](DOMElement& e, const Info& info) {
        DOMNode* node = nodeArg(info, 1, "insertAdjacentElement", false);
        bool done = adjacent(e, argString(info, 0), "insertAdjacentElement", [&](DOMNode* parent, DOMNode* before) {
            insert(parent, node, before, "insertAdjacentElement");
        });
        return done ? info.argument(1) : Value::null();
    }));
    method(p, "insertAdjacentText", 2, on<DOMElement>("insertAdjacentText", [adjacent](DOMElement& e, const Info& info) {
        std::string text = argString(info, 1);
        adjacent(e, argString(info, 0), "insertAdjacentText", [&](DOMNode* parent, DOMNode* before) {
            parent->insertBefore(std::make_unique<DOMText>(text), before);
        });
        return Value::undefined();
    }));

    method(p, "matches", 1, on<DOMElement>("matches", [this](DOMElement& e, const Info& info) {
        const std::string selector = readSelector(info, "matches", e);
        bool matches = false;
        matching(selector, [&] { matches = selectorMatches(&e, selector); });
        return Value::boolean(matches);
    }));
    defineHidden(p, "webkitMatchesSelector", p->get("matches"));
    method(p, "closest", 1, on<DOMElement>("closest", [this](DOMElement& e, const Info& info) {
        const std::string selector = readSelector(info, "closest", e);
        DOMElement* found = nullptr;
        matching(selector, [&] {
            for (DOMNode* n = &e; n && !found; n = n->parentNode()) {
                if (DOMElement* el = asElement(n); el && selectorMatches(el, selector)) found = el;
            }
        });
        return wrap(found);
    }));

    // ChildNode members
    accessor(p, "previousElementSibling", on<DOMElement>("previousElementSibling", [this](DOMElement& e, const Info&) {
        DOMNode* s = e.previousSibling();
        while (s && !asElement(s)) s = s->previousSibling();
        return wrap(s);
    }));
    accessor(p, "nextElementSibling", on<DOMElement>("nextElementSibling", [this](DOMElement& e, const Info&) {
        DOMNode* s = e.nextSibling();
        while (s && !asElement(s)) s = s->nextSibling();
        return wrap(s);
    }));
    method(p, "remove", 0, on<DOMElement>("remove", [this](DOMElement& e, const Info&) {
        if (DOMNode* parent = e.parentNode()) wrapperOf(&e)->owned = parent->removeChild(&e);
        return Value::undefined();
    }));
    // Where the arguments go when they replace or follow this node: its first
    // following sibling that is not one of them
    auto viableNextSibling = [this](DOMNode& n, const Info& info) {
        std::unordered_set<DOMNode*> args;
        for (size_t i = 0; i < info.argumentCount(); i++) {
            Value v = info.argument(i);
            if (auto* w = v.isObject() ? dynamic_cast<NodeWrapper*>(v.asObject()) : nullptr) args.insert(w->node);
        }
        DOMNode* next = n.nextSibling();
        while (next && args.count(next)) next = next->nextSibling();
        return next;
    };
    method(p, "before", 0, on<DOMElement>("before", [this](DOMElement& e, const Info& info) {
        if (DOMNode* parent = e.parentNode()) insertNodes(parent, info, &e, "before");
        return Value::undefined();
    }));
    method(p, "after", 0, on<DOMElement>("after", [this, viableNextSibling](DOMElement& e, const Info& info) {
        if (DOMNode* parent = e.parentNode()) insertNodes(parent, info, viableNextSibling(e, info), "after");
        return Value::undefined();
    }));
    method(p, "replaceWith", 0, on<DOMElement>("replaceWith", [this, viableNextSibling](DOMElement& e, const Info& info) {
        DOMNode* parent = e.parentNode();
        if (!parent) return Value::undefined();
        DOMNode* next = viableNextSibling(e, info);
        if (e.parentNode() == parent) wrapperOf(&e)->owned = parent->removeChild(&e);
        insertNodes(parent, info, next, "replaceWith");
        return Value::undefined();
    }));

    // HTMLElement
    htmlElementProto_ = makeInterface("HTMLElement", elementProto_);
    Object* h = htmlElementProto_;
    // Attributes every HTML element reflects (HTML §3.2.6, §6.6); the
    // per-element ones (href, src, async, disabled, value, ...) live on their
    // own interfaces below, so a custom element's `async`/`open`/`value`
    // stays an ordinary expando as in other browsers
    for (const auto& [property, attribute] : std::initializer_list<std::pair<const char*, const char*>>{
             {"title", "title"}, {"lang", "lang"}, {"dir", "dir"}, {"accessKey", "accesskey"}}) {
        reflect(h, property, attribute);
    }
    auto reflectBool = [](Object* proto, const char* property, const char* attribute) {
        std::string attr = attribute;
        accessor(proto, property,
            on<DOMElement>(property, [attr](DOMElement& e, const Info&) { return Value::boolean(e.hasAttribute(attr)); }),
            on<DOMElement>(property, [attr](DOMElement& e, const Info& info) {
                if (info.argument(0).toBoolean()) {
                    if (!e.hasAttribute(attr)) e.setAttribute(attr, "");
                } else {
                    e.removeAttribute(attr);
                }
                return Value::undefined();
            }));
    };
    for (const char* property : {"hidden", "autofocus", "inert"}) reflectBool(h, property, property);
    accessor(h, "tabIndex",
        on<DOMElement>("tabIndex", [](DOMElement& e, const Info&) {
            std::string v = e.getAttribute("tabindex");
            return Value::number(v.empty() ? -1 : std::atof(v.c_str()));
        }),
        on<DOMElement>("tabIndex", [](DOMElement& e, const Info& info) {
            e.setAttribute("tabindex", std::to_string(static_cast<long long>(info.argument(0).toNumber())));
            return Value::undefined();
        }));
    // value: what the control holds (typed or set), not the attribute;
    // defaultValue is the attribute (a textarea's text)
    BuiltinFn valueGet = on<DOMElement>("value", [](DOMElement& e, const Info&) { return str(formControlValue(&e)); });
    BuiltinFn valueSet = on<DOMElement>("value", [this](DOMElement& e, const Info& info) {
            std::string v = info.argument(0).isNull() ? "" : info.argument(0).toString();
            std::string tag = lower(e.tagName());
            if (tag == "select") {
                // The first option with that value, else none
                std::vector<DOMElement*> options = selectOptions(&e);
                long index = -1;
                for (size_t i = 0; i < options.size() && index < 0; i++) {
                    if (formControlValue(options[i]) == v) index = static_cast<long>(i);
                }
                setSelectedIndex(&e, index);
                noteSubtreeStyleChange(&e);   // its options' :checked
            } else if (tag == "input" || tag == "textarea") {
                setFormControlValue(&e, v);
                // A script's change is not the user's: no change event for it
                if (focusedElement() == &e) valueAtFocus_ = v;
                noteStateChange(&e, "value");
            } else {
                e.setAttribute("value", v);
            }
            return Value::undefined();
        });
    BuiltinFn defaultValueGet = on<DOMElement>("defaultValue", [](DOMElement& e, const Info&) {
            return str(lower(e.tagName()) == "textarea" ? textOf(e) : e.getAttribute("value"));
        });
    BuiltinFn defaultValueSet = on<DOMElement>("defaultValue", [this](DOMElement& e, const Info& info) {
            std::string v = info.argument(0).isNull() ? "" : info.argument(0).toString();
            if (lower(e.tagName()) == "textarea") setText(&e, v);
            else e.setAttribute("value", v);
            return Value::undefined();
        });
    BuiltinFn checkedGet = on<DOMElement>("checked", [](DOMElement& e, const Info&) { return Value::boolean(formControlChecked(&e)); });
    BuiltinFn checkedSet = on<DOMElement>("checked", [](DOMElement& e, const Info& info) {
            setFormControlChecked(&e, info.argument(0).toBoolean());
            // A radio button unchecks the others of its group: those restyle too
            noteCheckedChange(&e);
            return Value::undefined();
        });

    // element.style
    Object* styleMethods = keep(new Object());
    method(styleMethods, "getPropertyValue", 1, [](const FunctionCallInfo& info) -> Value {
        return str(thisStyle(info, "getPropertyValue")->block().value(cssPropertyName(argString(info, 0))));
    });
    method(styleMethods, "getPropertyPriority", 1, [](const FunctionCallInfo& info) -> Value {
        return str(thisStyle(info, "getPropertyPriority")->block().priority(cssPropertyName(argString(info, 0))));
    });
    method(styleMethods, "setProperty", 2, [](const FunctionCallInfo& info) -> Value {
        StyleObject* s = thisStyle(info, "setProperty");
        const std::string name = cssPropertyName(argString(info, 0));
        const std::string value = info.argument(1).isNull() ? "" : info.argument(1).toString();
        const std::string priority = info.argument(2).isNullOrUndefined() ? "" : lower(argString(info, 2));
        if (!s->element() || (!priority.empty() && priority != "important")) return Value::undefined();
        s->setProperty(name, value, !priority.empty());
        return Value::undefined();
    });
    method(styleMethods, "removeProperty", 1, [](const FunctionCallInfo& info) -> Value {
        return str(thisStyle(info, "removeProperty")->removeProperty(cssPropertyName(argString(info, 0))));
    });
    method(styleMethods, "item", 1, [](const FunctionCallInfo& info) -> Value {
        const InlineStyleBlock& b = thisStyle(info, "item")->block();
        const double index = info.argument(0).toNumber();
        return str(index >= 0 && index < static_cast<double>(b.length()) ? b.at(static_cast<size_t>(index)).name : "");
    });
    method(styleMethods, "toString", 0, [](const FunctionCallInfo&) -> Value { return str("[object CSSStyleDeclaration]"); });
    accessor(h, "style", on<DOMElement>("style", [this, styleMethods](DOMElement&, const Info& info) {
        NodeWrapper* w = thisWrapper(info, "style");
        if (!w->style) {
            w->style = Zepra::Runtime::collectable(new StyleObject(w, styleMethods));
            w->gcWrite(w->style);
            w->style->setPrototype(styleDeclarationProto_);
        }
        return Value::object(w->style);
    }), on<DOMElement>("style", [](DOMElement& e, const Info& info) {
        e.setAttribute("style", info.argument(0).toString());
        return Value::undefined();
    }));
    accessor(h, "dataset", on<DOMElement>("dataset", [](DOMElement&, const Info& info) {
        NodeWrapper* w = thisWrapper(info, "dataset");
        if (!w->dataset) {
            w->dataset = Zepra::Runtime::collectable(new DatasetObject(w));
            w->gcWrite(w->dataset);
        }
        return Value::object(w->dataset);
    }));

    method(h, "click", 0, on<DOMElement>("click", [this](DOMElement& e, const Info&) {
        scriptClick(&e);
        return Value::undefined();
    }));
    method(h, "focus", 0, on<DOMElement>("focus", [this](DOMElement& e, const Info&) {
        focusByScript(&e);
        return Value::undefined();
    }));
    method(h, "blur", 0, on<DOMElement>("blur", [this](DOMElement& e, const Info&) {
        if (focusedElement() == &e) setFocus(nullptr);
        return Value::undefined();
    }));

    // Popover API: the showing state behind :popover-open, with beforetoggle
    // (cancelable when opening) and toggle events. Not yet: the top layer,
    // light dismiss and closing other auto popovers.
    auto setPopover = [this](DOMElement& e, bool open, const char* name) {
        if (!e.hasAttribute("popover")) {
            throwDOMError(vm_, "NotSupportedError", std::string("Failed to execute '") + name +
                          "' on 'HTMLElement': Not supported on elements that do not have a valid value for the 'popover' attribute.");
        }
        if (e.popoverOpen() == open) return;
        if (open && !isConnectedTo(&e, document_)) {
            throwDOMError(vm_, "InvalidStateError", std::string("Failed to execute '") + name +
                          "' on 'HTMLElement': Invalid on disconnected popover elements.");
        }
        std::vector<std::pair<std::string, Value>> states = {
            {"oldState", str(open ? "closed" : "open")}, {"newState", str(open ? "open" : "closed")}};
        if (!fireEvent(&e, "beforetoggle", false, open, states) && open) return;
        e.setPopoverOpen(open);
        // toggle is queued (after this script), one per element: a pending
        // one keeps its oldState and reports the state when it runs
        auto pending = pendingPopoverToggles_.find(&e);
        if (pending != pendingPopoverToggles_.end()) return;
        pendingPopoverToggles_[&e] = open ? "closed" : "open";
        Value wrapper = Value::object(wrapperOf(&e));
        DOMElement* key = &e;
        vm_->enqueueJob([this, wrapper, key]() {
            auto it = pendingPopoverToggles_.find(key);
            if (it == pendingPopoverToggles_.end()) return;
            std::string oldState = it->second;
            pendingPopoverToggles_.erase(it);  // also when the element is gone
            auto* node = wrapper.isObject() ? nodeOf(wrapper.asObject()) : nullptr;
            auto* el = node && node->nodeType() == NodeType::Element ? static_cast<DOMElement*>(node) : nullptr;
            if (el != key) return;
            std::string newState = el->popoverOpen() ? "open" : "closed";
            if (oldState == newState) return;
            fireEvent(el, "toggle", false, false, {{"oldState", str(oldState)}, {"newState", str(newState)}});
        }, {wrapper.asObject()});
    };
    method(h, "showPopover", 0, on<DOMElement>("showPopover", [setPopover](DOMElement& e, const Info&) {
        setPopover(e, true, "showPopover");
        return Value::undefined();
    }));
    method(h, "hidePopover", 0, on<DOMElement>("hidePopover", [setPopover](DOMElement& e, const Info&) {
        setPopover(e, false, "hidePopover");
        return Value::undefined();
    }));
    method(h, "togglePopover", 0, on<DOMElement>("togglePopover", [setPopover](DOMElement& e, const Info& info) {
        Value force = info.argument(0);
        if (force.isObject()) force = force.asObject()->get("force");  // togglePopover({force})
        bool open = force.isUndefined() ? !e.popoverOpen() : force.toBoolean();
        setPopover(e, open, "togglePopover");
        return Value::boolean(e.popoverOpen());
    }));

    // Per-tag interfaces below HTMLElement (HTMLMediaElement between it and audio/video)
    Object* mediaProto = makeInterface("HTMLMediaElement", htmlElementProto_);
    std::unordered_map<std::string, Object*> byName;
    for (const auto& t : kTagInterfaces) {
        Object*& proto = byName[t.name];
        if (!proto) {
            bool media = std::string(t.name) == "HTMLAudioElement" || std::string(t.name) == "HTMLVideoElement";
            proto = makeInterface(t.name, media ? mediaProto : htmlElementProto_);
        }
        tagInterfaces_[t.tag] = {t.name, proto};
    }
    makeInterface("HTMLUnknownElement", htmlElementProto_);

    // Per-element reflected attributes, on the interfaces that define them
    auto protosOf = [&byName, mediaProto](std::initializer_list<const char*> names) {
        std::vector<Object*> out;
        for (const char* n : names) {
            if (std::string(n) == "HTMLMediaElement") { out.push_back(mediaProto); continue; }
            auto it = byName.find(n);
            if (it != byName.end() && it->second) out.push_back(it->second);
        }
        return out;
    };
    struct Reflected { const char* property; const char* attribute; std::initializer_list<const char*> interfaces; };
    const Reflected strings[] = {
        {"href", "href", {"HTMLAnchorElement", "HTMLAreaElement", "HTMLLinkElement", "HTMLBaseElement"}},
        {"src", "src", {"HTMLImageElement", "HTMLScriptElement", "HTMLIFrameElement", "HTMLFrameElement", "HTMLEmbedElement",
                        "HTMLInputElement", "HTMLSourceElement", "HTMLTrackElement", "HTMLMediaElement"}},
        {"alt", "alt", {"HTMLImageElement", "HTMLAreaElement", "HTMLInputElement"}},
        {"srcset", "srcset", {"HTMLImageElement", "HTMLSourceElement"}},
        {"sizes", "sizes", {"HTMLImageElement", "HTMLSourceElement"}},
        {"useMap", "usemap", {"HTMLImageElement"}},
        {"type", "type", {"HTMLAnchorElement", "HTMLLinkElement", "HTMLScriptElement", "HTMLButtonElement",
                          "HTMLInputElement", "HTMLEmbedElement", "HTMLObjectElement", "HTMLSourceElement",
                          "HTMLOListElement", "HTMLStyleElement"}},
        {"name", "name", {"HTMLAnchorElement", "HTMLButtonElement", "HTMLFieldSetElement", "HTMLFormElement",
                          "HTMLIFrameElement", "HTMLFrameElement", "HTMLImageElement", "HTMLInputElement", "HTMLMapElement",
                          "HTMLMetaElement", "HTMLObjectElement", "HTMLOutputElement", "HTMLSelectElement",
                          "HTMLSlotElement", "HTMLTextAreaElement", "HTMLEmbedElement"}},
        {"placeholder", "placeholder", {"HTMLInputElement", "HTMLTextAreaElement"}},
        {"rel", "rel", {"HTMLAnchorElement", "HTMLAreaElement", "HTMLLinkElement", "HTMLFormElement"}},
        {"target", "target", {"HTMLAnchorElement", "HTMLAreaElement", "HTMLBaseElement", "HTMLFormElement"}},
        {"action", "action", {"HTMLFormElement"}},
        {"method", "method", {"HTMLFormElement"}},
        {"htmlFor", "for", {"HTMLLabelElement", "HTMLOutputElement"}},
        {"content", "content", {"HTMLMetaElement"}},
        {"media", "media", {"HTMLLinkElement", "HTMLStyleElement", "HTMLSourceElement", "HTMLMetaElement"}},
        {"charset", "charset", {"HTMLMetaElement", "HTMLScriptElement"}},
        {"autocomplete", "autocomplete", {"HTMLInputElement", "HTMLSelectElement", "HTMLTextAreaElement", "HTMLFormElement"}},
        {"pattern", "pattern", {"HTMLInputElement"}},
        {"min", "min", {"HTMLInputElement", "HTMLMeterElement"}},
        {"max", "max", {"HTMLInputElement", "HTMLMeterElement", "HTMLProgressElement"}},
        {"step", "step", {"HTMLInputElement"}},
        {"label", "label", {"HTMLOptionElement", "HTMLOptGroupElement", "HTMLTrackElement"}},
        {"download", "download", {"HTMLAnchorElement", "HTMLAreaElement"}},
        {"srcdoc", "srcdoc", {"HTMLIFrameElement"}},
        {"allow", "allow", {"HTMLIFrameElement"}},
        {"width", "width", {"HTMLIFrameElement"}},
        {"height", "height", {"HTMLIFrameElement"}},
        {"scrolling", "scrolling", {"HTMLIFrameElement", "HTMLFrameElement"}},
        {"frameBorder", "frameborder", {"HTMLIFrameElement", "HTMLFrameElement"}},
    };
    for (const auto& r : strings) {
        for (Object* proto : protosOf(r.interfaces)) reflect(proto, r.property, r.attribute);
    }
    // Enumerated attributes read back as one of their keywords (HTML
    // 2.6.1 "limited to only known values"): an <input> without a type is
    // "text", a <button> "submit". React asks element.type how to listen
    // for an input's changes; an empty type left onChange without events.
    auto enumerated = [&protosOf](const char* iface, const char* property, const char* attribute,
                                  std::vector<std::string> keywords, const char* missing, const char* invalid) {
        const std::string attr = attribute, whenMissing = missing, whenInvalid = invalid;
        for (Object* proto : protosOf({iface})) {
            accessor(proto, property,
                on<DOMElement>(property, [attr, keywords, whenMissing, whenInvalid](DOMElement& e, const Info&) {
                    if (!e.hasAttribute(attr)) return str(whenMissing);
                    const std::string value = lower(e.getAttribute(attr));
                    for (const std::string& keyword : keywords) {
                        if (keyword == value) return str(keyword);
                    }
                    return str(whenInvalid);
                }),
                on<DOMElement>(property, [attr](DOMElement& e, const Info& info) {
                    e.setAttribute(attr, info.argument(0).toString());
                    return Value::undefined();
                }));
        }
    };
    enumerated("HTMLInputElement", "type", "type",
               {"hidden", "text", "search", "tel", "url", "email", "password", "date", "month", "week", "time",
                "datetime-local", "number", "range", "color", "checkbox", "radio", "file", "submit", "image", "reset",
                "button"},
               "text", "text");
    enumerated("HTMLButtonElement", "type", "type", {"submit", "reset", "button"}, "submit", "submit");
    enumerated("HTMLFormElement", "method", "method", {"get", "post", "dialog"}, "get", "get");
    enumerated("HTMLIFrameElement", "loading", "loading", {"lazy", "eager"}, "eager", "eager");
    enumerated("HTMLIFrameElement", "referrerPolicy", "referrerpolicy",
               {"no-referrer", "no-referrer-when-downgrade", "same-origin", "origin", "strict-origin",
                "origin-when-cross-origin", "strict-origin-when-cross-origin", "unsafe-url"},
               "", "");
    for (Object* proto : protosOf({"HTMLTextAreaElement"})) {
        accessor(proto, "type", on<DOMElement>("type", [](DOMElement&, const Info&) { return str("textarea"); }));
    }
    const Reflected booleans[] = {
        {"disabled", "disabled", {"HTMLButtonElement", "HTMLFieldSetElement", "HTMLInputElement", "HTMLOptGroupElement",
                                  "HTMLOptionElement", "HTMLSelectElement", "HTMLTextAreaElement", "HTMLLinkElement"}},
        {"defaultChecked", "checked", {"HTMLInputElement"}},
        {"selected", "selected", {"HTMLOptionElement"}},
        {"readOnly", "readonly", {"HTMLInputElement", "HTMLTextAreaElement"}},
        {"required", "required", {"HTMLInputElement", "HTMLSelectElement", "HTMLTextAreaElement"}},
        {"multiple", "multiple", {"HTMLInputElement", "HTMLSelectElement"}},
        {"defer", "defer", {"HTMLScriptElement"}},
        {"async", "async", {"HTMLScriptElement"}},
        {"open", "open", {"HTMLDetailsElement", "HTMLDialogElement"}},
        {"noValidate", "novalidate", {"HTMLFormElement"}},
        {"controls", "controls", {"HTMLMediaElement"}},
        {"loop", "loop", {"HTMLMediaElement"}},
        {"muted", "muted", {"HTMLMediaElement"}},
        {"autoplay", "autoplay", {"HTMLMediaElement"}},
        {"allowFullscreen", "allowfullscreen", {"HTMLIFrameElement"}},
    };
    for (const auto& r : booleans) {
        for (Object* proto : protosOf(r.interfaces)) reflectBool(proto, r.property, r.attribute);
    }
    for (Object* proto : protosOf({"HTMLInputElement", "HTMLTextAreaElement", "HTMLSelectElement", "HTMLOptionElement",
                                   "HTMLButtonElement", "HTMLLIElement", "HTMLDataElement", "HTMLOutputElement",
                                   "HTMLProgressElement", "HTMLMeterElement"})) {
        accessor(proto, "value", valueGet, valueSet);
    }
    for (Object* proto : protosOf({"HTMLInputElement", "HTMLTextAreaElement", "HTMLOutputElement"})) {
        accessor(proto, "defaultValue", defaultValueGet, defaultValueSet);
    }
    for (Object* proto : protosOf({"HTMLInputElement"})) accessor(proto, "checked", checkedGet, checkedSet);

    installLiveLists();

    // DOMTokenList
    tokenListProto_ = makeInterface("DOMTokenList", nullptr);
    Object* t = tokenListProto_;
    accessor(t, "length", [](const FunctionCallInfo& info) -> Value {
        return Value::number(static_cast<double>(thisTokenList(info, "length")->tokens().size()));
    });
    accessor(t, "value", [](const FunctionCallInfo& info) -> Value {
        TokenListObject* l = thisTokenList(info, "value");
        DOMElement* el = l->element();
        return str(el ? el->getAttribute(l->attribute) : "");
    }, [](const FunctionCallInfo& info) -> Value {
        TokenListObject* l = thisTokenList(info, "value");
        if (DOMElement* el = l->element()) el->setAttribute(l->attribute, argString(info, 0));
        return Value::undefined();
    });
    method(t, "item", 1, [](const FunctionCallInfo& info) -> Value {
        auto tokens = thisTokenList(info, "item")->tokens();
        double i = info.argument(0).toNumber();
        return i >= 0 && i < static_cast<double>(tokens.size()) ? str(tokens[static_cast<size_t>(i)]) : Value::null();
    });
    method(t, "contains", 1, [](const FunctionCallInfo& info) -> Value {
        auto tokens = thisTokenList(info, "contains")->tokens();
        return Value::boolean(std::find(tokens.begin(), tokens.end(), argString(info, 0)) != tokens.end());
    });
    method(t, "add", 0, [](const FunctionCallInfo& info) -> Value {
        TokenListObject* l = thisTokenList(info, "add");
        auto tokens = l->tokens();
        for (size_t i = 0; i < info.argumentCount(); i++) {
            std::string token = argString(info, i);
            checkToken(token, "add");
            if (std::find(tokens.begin(), tokens.end(), token) == tokens.end()) tokens.push_back(token);
        }
        l->write(tokens);
        return Value::undefined();
    });
    method(t, "remove", 0, [](const FunctionCallInfo& info) -> Value {
        TokenListObject* l = thisTokenList(info, "remove");
        auto tokens = l->tokens();
        for (size_t i = 0; i < info.argumentCount(); i++) {
            std::string token = argString(info, i);
            checkToken(token, "remove");
            tokens.erase(std::remove(tokens.begin(), tokens.end(), token), tokens.end());
        }
        DOMElement* el = l->element();
        if (el && el->hasAttribute(l->attribute)) l->write(tokens);
        return Value::undefined();
    });
    method(t, "toggle", 1, [](const FunctionCallInfo& info) -> Value {
        TokenListObject* l = thisTokenList(info, "toggle");
        std::string token = argString(info, 0);
        checkToken(token, "toggle");
        auto tokens = l->tokens();
        auto it = std::find(tokens.begin(), tokens.end(), token);
        bool present = it != tokens.end();
        bool want = info.argumentCount() > 1 && !info.argument(1).isUndefined() ? info.argument(1).toBoolean() : !present;
        if (want && !present) { tokens.push_back(token); l->write(tokens); }
        if (!want && present) { tokens.erase(it); l->write(tokens); }
        return Value::boolean(want);
    });
    method(t, "replace", 2, [](const FunctionCallInfo& info) -> Value {
        TokenListObject* l = thisTokenList(info, "replace");
        std::string from = argString(info, 0), to = argString(info, 1);
        checkToken(from, "replace");
        checkToken(to, "replace");
        auto tokens = l->tokens();
        auto it = std::find(tokens.begin(), tokens.end(), from);
        if (it == tokens.end()) return Value::boolean(false);
        if (std::find(tokens.begin(), tokens.end(), to) != tokens.end()) tokens.erase(it);
        else *it = to;
        l->write(tokens);
        return Value::boolean(true);
    });
    method(t, "forEach", 1, [this](const FunctionCallInfo& info) -> Value {
        TokenListObject* l = thisTokenList(info, "forEach");
        Value fn = info.argument(0);
        if (!isFunction(fn)) throw JSError("TypeError", "DOMTokenList.forEach: callback is not a function");
        auto tokens = l->tokens();
        for (size_t i = 0; i < tokens.size(); i++) {
            vm_->call(static_cast<Function*>(fn.asObject()), info.argument(1),
                      {str(tokens[i]), Value::number(static_cast<double>(i)), info.thisValue()});
        }
        return Value::undefined();
    });
    method(t, "toString", 0, [](const FunctionCallInfo& info) -> Value {
        TokenListObject* l = thisTokenList(info, "toString");
        DOMElement* el = l->element();
        return str(el ? el->getAttribute(l->attribute) : "");
    });
    // Only attributes with a fixed set of keywords can answer (DOM §7.1)
    method(t, "supports", 1, [](const FunctionCallInfo& info) -> Value {
        const std::string attribute = thisTokenList(info, "supports")->attribute;
        static const std::set<std::string> sandbox = {
            "allow-downloads", "allow-forms", "allow-modals", "allow-orientation-lock", "allow-pointer-lock",
            "allow-popups", "allow-popups-to-escape-sandbox", "allow-presentation", "allow-same-origin",
            "allow-scripts", "allow-storage-access-by-user-activation", "allow-top-navigation",
            "allow-top-navigation-by-user-activation", "allow-top-navigation-to-custom-protocols"};
        static const std::set<std::string> rel = {
            "stylesheet", "preload", "modulepreload", "icon", "noopener", "noreferrer"};
        if (attribute != "sandbox" && attribute != "rel") {
            throw JSError("TypeError", "Failed to execute 'supports' on 'DOMTokenList': DOMTokenList has no supported tokens.");
        }
        std::string token = argString(info, 0);
        std::transform(token.begin(), token.end(), token.begin(), [](unsigned char c) { return std::tolower(c); });
        return Value::boolean((attribute == "sandbox" ? sandbox : rel).count(token) != 0);
    });
    // The token lists of single interfaces; assigning one sets the attribute
    auto tokenList = [this](Object* proto, const char* property, const char* attribute) {
        accessor(proto, property, on<DOMElement>(property, [this, property, attribute](DOMElement&, const Info& info) {
            NodeWrapper* w = thisWrapper(info, property);
            Object*& list = w->tokenLists[attribute];
            if (!list) {
                list = Zepra::Runtime::collectable(new TokenListObject(w, attribute));
                w->gcWrite(list);
                list->setPrototype(tokenListProto_);
            }
            return Value::object(list);
        }), on<DOMElement>(property, [attribute](DOMElement& e, const Info& info) {
            e.setAttribute(attribute, info.argument(0).toString());
            return Value::undefined();
        }));
    };
    for (Object* proto : protosOf({"HTMLAnchorElement", "HTMLAreaElement", "HTMLLinkElement", "HTMLFormElement"})) {
        tokenList(proto, "relList", "rel");
    }
    for (Object* proto : protosOf({"HTMLIFrameElement"})) tokenList(proto, "sandbox", "sandbox");
}

// ----------------------------------------------------------------------------
// Layout geometry: element boxes, the viewport and the page's scroll position
// ----------------------------------------------------------------------------

namespace {

long roundPx(double v) { return std::lround(v); }

bool isTag(const DOMElement* e, const char* tag) {
    if (!e) return false;
    const std::string& name = e->tagName();
    size_t n = std::strlen(tag);
    if (name.size() != n) return false;
    for (size_t i = 0; i < n; i++) {
        if (std::tolower(static_cast<unsigned char>(name[i])) != tag[i]) return false;
    }
    return true;
}

// x and y of scrollTo(x, y) / scrollTo({left, top}); a missing one keeps `x`/`y`
void scrollArguments(const FunctionCallInfo& info, double& x, double& y) {
    Value first = info.argument(0);
    if (info.argumentCount() == 1 && first.isObject()) {
        Value left = first.asObject()->get("left"), top = first.asObject()->get("top");
        if (!left.isUndefined()) x = left.toNumber();
        if (!top.isUndefined()) y = top.toNumber();
    } else if (info.argumentCount() >= 2) {
        x = first.toNumber();
        y = info.argument(1).toNumber();
    }
    // CSSOM View: non-finite coordinates are 0
    if (!std::isfinite(x)) x = 0;
    if (!std::isfinite(y)) y = 0;
}

double finiteOrZero(double v) { return std::isfinite(v) ? v : 0; }

}  // namespace

ElementGeometry DOMBindings::geometryOf(const DOMElement* element, bool withScrollSize) {
    if (!geometry_ || !element || !isConnectedTo(element, document_)) return {};
    ElementGeometry g = geometry_->elementGeometry(element, withScrollSize);
    if (g.hasBox) return g;
    // What is drawn inside an <svg> has no box of its own: its fill box as it
    // appears in the window (CSSOM View §6 "elements with an associated SVG
    // layout box")
    const DOMElement* outer = SvgGeometry::viewportElement(element);
    if (!outer) return g;
    static const std::unordered_set<std::string> kDrawn = {
        "g", "path", "rect", "circle", "ellipse", "line", "polyline", "polygon", "text", "tspan", "textpath",
        "use", "image", "a", "switch", "svg", "foreignobject"};
    if (!kDrawn.count(lower(element->tagName()))) return g;
    // (what a gradient, clip path, symbol or <defs> holds is not drawn itself)
    for (const DOMNode* n = element->parentNode(); n && n->nodeType() == NodeType::Element; n = n->parentNode()) {
        if (!kDrawn.count(lower(static_cast<const DOMElement*>(n)->tagName()))) return g;
        if (n == outer) {
            const DOMElement* next = SvgGeometry::viewportElement(outer);
            if (!next) break;
            outer = next;
        }
    }
    if (!geometry_->elementGeometry(outer, false).hasBox) return g;
    ZepraBrowser::Affine toClient;
    const SvgGeometry::Box root = svgContentBox(outer, &toClient);
    const SvgGeometry::StyleLookup styles = svgStyles();
    SvgGeometry::Box box;
    if (!SvgGeometry::boundingBox(element, styles, SvgGeometry::viewportOf(SvgGeometry::viewportElement(element), root), box))
        return g;
    float x = static_cast<float>(box.x), y = static_cast<float>(box.y);
    float w = static_cast<float>(box.width), h = static_cast<float>(box.height);
    (toClient * SvgGeometry::toRoot(element, styles, root)).mapRect(x, y, w, h);
    g.hasBox = true;
    g.inlineBox = true;   // (client* are 0)
    g.rects.push_back({x, y, w, h});
    g.boxWidth = w;
    g.boxHeight = h;
    return g;
}

SvgGeometry::StyleLookup DOMBindings::svgStyles() const {
    return [this](const DOMElement* element) -> const CSSComputedStyle* {
        if (!computedStyleSource_ || !isConnectedTo(element, document_)) return nullptr;
        return computedStyleSource_(const_cast<DOMElement*>(element));
    };
}

SvgGeometry::Box DOMBindings::svgContentBox(const DOMElement* svg, ZepraBrowser::Affine* toClient) const {
    ElementGeometry g;
    if (geometry_ && isConnectedTo(svg, document_)) g = geometry_->elementGeometry(svg, false);
    if (!g.hasBox || g.rects.empty()) {
        // Not laid out: its size attributes, or the default object size
        const double w = std::strtod(svg->getAttribute("width").c_str(), nullptr);
        const double h = std::strtod(svg->getAttribute("height").c_str(), nullptr);
        return {0, 0, w > 0 ? w : 300, h > 0 ? h : 150};
    }
    double left = g.borderLeft, top = g.borderTop, right = g.borderRight, bottom = g.borderBottom;
    if (const CSSComputedStyle* style = svgStyles()(svg)) {
        auto px = [&](const CSSLength& l) { return l.unit == CSSLength::Unit::Px ? l.value : 0.0f; };
        left += px(style->paddingLeft);
        right += px(style->paddingRight);
        top += px(style->paddingTop);
        bottom += px(style->paddingBottom);
    }
    if (toClient && g.boxWidth > 0 && g.boxHeight > 0) {
        // (a transform that turns the <svg> is followed by its bounds only)
        const double sx = g.rects[0].width / g.boxWidth, sy = g.rects[0].height / g.boxHeight;
        *toClient = {static_cast<float>(sx), 0, 0, static_cast<float>(sy),
                     static_cast<float>(g.rects[0].x + left * sx), static_cast<float>(g.rects[0].y + top * sy)};
    }
    return {0, 0, std::max(0.0, g.boxWidth - left - right), std::max(0.0, g.boxHeight - top - bottom)};
}

// The outermost <svg> around an element (itself when it is that one)
static const DOMElement* outermostSvg(const DOMElement* element) {
    while (const DOMElement* outer = SvgGeometry::viewportElement(element)) element = outer;
    return element;
}

std::vector<SvgGeometry::Segment> DOMBindings::svgOutline(const DOMElement& element) const {
    std::vector<SvgGeometry::Segment> out;
    const DOMElement* root = outermostSvg(&element);
    const SvgGeometry::Box size = root == &element ? SvgGeometry::Box{0, 0, 300, 150} : svgContentBox(root, nullptr);
    SvgGeometry::outlineOf(&element, svgStyles()(&element),
                           SvgGeometry::viewportOf(SvgGeometry::viewportElement(&element), size), out);
    return out;
}

void DOMBindings::keepGeometryInterfaces() {
    auto prototypeOf = [this](const char* name) -> Object* {
        const Value made = vm_->getMember(Value::object(global_), name);
        const Value proto = made.isObject() ? vm_->getMember(made, "prototype") : Value::undefined();
        return proto.isObject() ? proto.asObject() : nullptr;
    };
    matrixProto_ = prototypeOf("DOMMatrix");
    pointProto_ = prototypeOf("DOMPoint");
}

Value DOMBindings::matrixObject(const ZepraBrowser::Affine& m) {
    auto* numbers = Zepra::Runtime::collectable(new Array());
    for (float v : {m.a, m.b, 0.f, 0.f, m.c, m.d, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, m.e, m.f, 0.f, 1.f})
        numbers->push(Value::number(v));
    auto* matrix = Zepra::Runtime::collectable(new Object());
    matrix->setPrototype(matrixProto_ ? matrixProto_ : vm_->intrinsic(VM::Intrinsic::Object));
    defineHidden(matrix, "_m", Value::object(numbers));
    return Value::object(matrix);
}

Value DOMBindings::pointObject(double x, double y) {
    auto* numbers = Zepra::Runtime::collectable(new Array());
    for (double v : {x, y, 0.0, 1.0}) numbers->push(Value::number(v));
    auto* point = Zepra::Runtime::collectable(new Object());
    point->setPrototype(pointProto_ ? pointProto_ : vm_->intrinsic(VM::Intrinsic::Object));
    defineHidden(point, "_p", Value::object(numbers));
    return Value::object(point);
}

bool DOMBindings::isScrollingElement(const DOMElement* element) const {
    return document_ && element == document_->documentElement();
}

Value DOMBindings::rectObject(const GeometryRect& r) {
    auto* rect = Zepra::Runtime::collectable(new Object());
    rect->setPrototype(domRectProto_);
    // (top, right, bottom and left follow from these: DOMRectReadOnly.prototype)
    const std::pair<const char*, double> fields[] = {
        {"x", r.x}, {"y", r.y}, {"width", r.width}, {"height", r.height}};
    for (const auto& [name, value] : fields) rect->set(name, Value::number(value));
    return Value::object(rect);
}

// CSSOM View §7: the nearest positioned ancestor, else a table cell or table
// around a static element, else <body>; none for <html>, <body>, fixed
// elements and elements without a box
DOMElement* DOMBindings::offsetParentOf(DOMElement* element) {
    if (isTag(element, "html") || isTag(element, "body")) return nullptr;
    ElementGeometry g = geometryOf(element);
    if (!g.hasBox || g.position == 3) return nullptr;
    for (DOMElement* a = asElement(element->parentNode()); a; a = asElement(a->parentNode())) {
        if (isTag(a, "body")) return a;
        ElementGeometry ag = geometryOf(a);
        if (ag.hasBox && ag.position != 0) return a;
        if (g.position == 0 && (isTag(a, "td") || isTag(a, "th") || isTag(a, "table"))) return a;
    }
    return nullptr;
}

void DOMBindings::scrollPage(double x, double y) {
    if (!geometry_) return;
    geometry_->scrollTo(x, y);
}


void DOMBindings::installGeometry() {
    // Geometry Interfaces 1 §3 (the constructors: geometry_interfaces.cpp)
    Object* rectReadOnly = makeInterface("DOMRectReadOnly", nullptr);
    domRectProto_ = makeInterface("DOMRect", rectReadOnly);
    // A rectangle may have a negative width or height: left is the lesser edge
    auto edge = [](const char* start, const char* size, bool far) {
        return [start, size, far](const FunctionCallInfo& info) -> Value {
            const Value self = info.thisValue();
            if (!self.isObject()) return Value::undefined();
            const double a = self.asObject()->get(start).toNumber(), b = a + self.asObject()->get(size).toNumber();
            return Value::number(far ? std::max(a, b) : std::min(a, b));
        };
    };
    accessor(rectReadOnly, "top", edge("y", "height", false));
    accessor(rectReadOnly, "right", edge("x", "width", true));
    accessor(rectReadOnly, "bottom", edge("y", "height", true));
    accessor(rectReadOnly, "left", edge("x", "width", false));
    method(rectReadOnly, "toJSON", 0, [this](const FunctionCallInfo& info) -> Value {
        auto* json = Zepra::Runtime::collectable(new Object());
        json->setPrototype(vm_->intrinsic(VM::Intrinsic::Object));
        if (info.thisValue().isObject()) {
            for (const char* k : {"x", "y", "width", "height", "top", "right", "bottom", "left"}) {
                json->set(k, vm_->getMember(info.thisValue(), k));
            }
        }
        return Value::object(json);
    });

    // Element: border boxes in viewport coordinates
    Object* p = elementProto_;
    method(p, "getBoundingClientRect", 0, on<DOMElement>("getBoundingClientRect", [this](DOMElement& e, const Info&) {
        return rectObject(geometryOf(&e).bounds());
    }));
    method(p, "getClientRects", 0, on<DOMElement>("getClientRects", [this](DOMElement& e, const Info&) {
        auto* list = Zepra::Runtime::collectable(new Array());
        ElementGeometry g = geometryOf(&e);
        for (const GeometryRect& r : g.rects) list->push(rectObject(r));
        return Value::object(list);
    }));
    // client*: the padding box (no scrollbars here); the viewport for <html>
    accessor(p, "clientWidth", on<DOMElement>("clientWidth", [this](DOMElement& e, const Info&) {
        if (isScrollingElement(&e)) return Value::number(roundPx(geometry_ ? geometry_->viewportWidth() - geometry_->scrollbarWidth() : 0));
        ElementGeometry g = geometryOf(&e);
        if (!g.hasBox || g.inlineBox) return Value::number(0);
        return Value::number(roundPx(std::max(0.0, g.rects[0].width - g.borderLeft - g.borderRight)));
    }));
    accessor(p, "clientHeight", on<DOMElement>("clientHeight", [this](DOMElement& e, const Info&) {
        if (isScrollingElement(&e)) return Value::number(roundPx(geometry_ ? geometry_->viewportHeight() : 0));
        ElementGeometry g = geometryOf(&e);
        if (!g.hasBox || g.inlineBox) return Value::number(0);
        return Value::number(roundPx(std::max(0.0, g.rects[0].height - g.borderTop - g.borderBottom)));
    }));
    accessor(p, "clientTop", on<DOMElement>("clientTop", [this](DOMElement& e, const Info&) {
        ElementGeometry g = geometryOf(&e);
        return Value::number(g.hasBox && !g.inlineBox ? roundPx(g.borderTop) : 0);
    }));
    accessor(p, "clientLeft", on<DOMElement>("clientLeft", [this](DOMElement& e, const Info&) {
        ElementGeometry g = geometryOf(&e);
        return Value::number(g.hasBox && !g.inlineBox ? roundPx(g.borderLeft) : 0);
    }));
    accessor(p, "scrollWidth", on<DOMElement>("scrollWidth", [this](DOMElement& e, const Info&) {
        return Value::number(roundPx(geometryOf(&e, true).scrollWidth));
    }));
    accessor(p, "scrollHeight", on<DOMElement>("scrollHeight", [this](DOMElement& e, const Info&) {
        return Value::number(roundPx(geometryOf(&e, true).scrollHeight));
    }));
    // <html> reads and moves the page's scroll position; a scroll container
    // (overflow other than visible) its own; other elements stay at 0
    accessor(p, "scrollTop",
        on<DOMElement>("scrollTop", [this](DOMElement& e, const Info&) {
            if (isScrollingElement(&e)) return Value::number(geometry_ ? geometry_->scrollY() : 0);
            ElementGeometry g = geometryOf(&e);
            return Value::number(g.scrollContainer ? g.scrollTop : 0);
        }),
        on<DOMElement>("scrollTop", [this](DOMElement& e, const Info& info) {
            double y = finiteOrZero(info.argument(0).toNumber());
            if (isScrollingElement(&e)) {
                if (geometry_) scrollPage(geometry_->scrollX(), y);
            } else {
                ElementGeometry g = geometryOf(&e);
                if (g.scrollContainer) geometry_->scrollElementTo(&e, g.scrollLeft, y);
            }
            return Value::undefined();
        }));
    accessor(p, "scrollLeft",
        on<DOMElement>("scrollLeft", [this](DOMElement& e, const Info&) {
            if (isScrollingElement(&e)) return Value::number(geometry_ ? geometry_->scrollX() : 0);
            ElementGeometry g = geometryOf(&e);
            return Value::number(g.scrollContainer ? g.scrollLeft : 0);
        }),
        on<DOMElement>("scrollLeft", [this](DOMElement& e, const Info& info) {
            double x = finiteOrZero(info.argument(0).toNumber());
            if (isScrollingElement(&e)) {
                if (geometry_) scrollPage(x, geometry_->scrollY());
            } else {
                ElementGeometry g = geometryOf(&e);
                if (g.scrollContainer) geometry_->scrollElementTo(&e, x, g.scrollTop);
            }
            return Value::undefined();
        }));
    for (const char* name : {"scrollTo", "scroll", "scrollBy"}) {
        bool relative = std::strcmp(name, "scrollBy") == 0;
        method(p, name, 0, on<DOMElement>(name, [this, relative](DOMElement& e, const Info& info) {
            if (!geometry_) return Value::undefined();
            double atX, atY;
            if (isScrollingElement(&e)) {
                atX = geometry_->scrollX();
                atY = geometry_->scrollY();
            } else {
                ElementGeometry g = geometryOf(&e);
                if (!g.scrollContainer) return Value::undefined();
                atX = g.scrollLeft;
                atY = g.scrollTop;
            }
            double x = relative ? 0 : atX, y = relative ? 0 : atY;
            scrollArguments(info, x, y);
            if (relative) { x += atX; y += atY; }
            if (isScrollingElement(&e)) scrollPage(x, y);
            else geometry_->scrollElementTo(&e, x, y);
            return Value::undefined();
        }));
    }
    // scrollIntoView(alignToTop) / scrollIntoView({block, inline}): every
    // scroll container around the element, innermost first, then the page.
    // block/inline: start (default for block), end, center, or nearest
    // (default for inline: the closer edge, and only when the box is partly
    // out of view without covering the whole scrollport).
    method(p, "scrollIntoView", 0, on<DOMElement>("scrollIntoView", [this](DOMElement& e, const Info& info) {
        if (!geometry_ || !geometryOf(&e).hasBox) return Value::undefined();
        std::string block = "start", inlineAlign = "nearest";
        Value arg = info.argument(0);
        if (arg.isObject()) {
            Value b = arg.asObject()->get("block");
            if (!b.isUndefined()) block = b.toString();
            Value i = arg.asObject()->get("inline");
            if (!i.isUndefined()) inlineAlign = i.toString();
        } else if (arg.isBoolean() && !arg.asBoolean()) {
            block = "end";
        }
        // Where the scrollport must move to show [start, start + size] that
        // now sits at `start` relative to a scrollport of `view` scrolled to `at`
        auto target = [](const std::string& align, double at, double start, double size, double view,
                         bool& move) -> double {
            move = true;
            if (align == "end") return at + start + size - view;
            if (align == "center") return at + start + size / 2 - view / 2;
            if (align == "nearest") {
                bool before = start < 0, after = start + size > view;
                if (before == after) { move = false; return at; }  // in view, or covering it
                bool alignEnd = (before && size > view) || (after && size <= view);
                return alignEnd ? at + start + size - view : at + start;
            }
            return at + start;
        };
        for (DOMElement* a = asElement(e.parentNode()); a && !isScrollingElement(a); a = asElement(a->parentNode())) {
            ElementGeometry ag = geometryOf(a);
            if (!ag.hasBox || !ag.scrollContainer) continue;
            GeometryRect r = geometryOf(&e).bounds();
            const GeometryRect& box = ag.rects[0];
            double portX = box.x + ag.borderLeft, portY = box.y + ag.borderTop;
            double portW = std::max(0.0, box.width - ag.borderLeft - ag.borderRight);
            double portH = std::max(0.0, box.height - ag.borderTop - ag.borderBottom);
            bool moveX, moveY;
            double x = target(inlineAlign, ag.scrollLeft, r.x - portX, r.width, portW, moveX);
            double y = target(block, ag.scrollTop, r.y - portY, r.height, portH, moveY);
            if (moveX || moveY) geometry_->scrollElementTo(a, moveX ? x : ag.scrollLeft, moveY ? y : ag.scrollTop);
        }
        GeometryRect r = geometryOf(&e).bounds();
        bool move;
        double y = target(block, geometry_->scrollY(), r.y, r.height, geometry_->viewportHeight(), move);
        if (move) scrollPage(geometry_->scrollX(), y);
        return Value::undefined();
    }));

    // HTMLElement: offset* against the offsetParent's padding edge, or the
    // page origin when that is <body> or there is none
    Object* h = htmlElementProto_;
    accessor(h, "offsetParent", on<DOMElement>("offsetParent", [this](DOMElement& e, const Info&) {
        return wrap(offsetParentOf(&e));
    }));
    auto offsetOrigin = [this](DOMElement& e, bool vertical) -> double {
        ElementGeometry g = geometryOf(&e);
        // <body> sits at the page origin as far as offset* go (CSSOM View §7)
        if (!g.hasBox || isTag(&e, "body")) return 0;
        // Where layout put the box: a transform does not change offset*
        auto first = [](const ElementGeometry& of) -> const GeometryRect& {
            return of.layoutRects.empty() ? of.rects[0] : of.layoutRects[0];
        };
        double edge = vertical ? first(g).y : first(g).x;
        // A fixed box is placed in the viewport: scrolling the page does not
        // change where it is
        if (g.position == 3) return edge;
        DOMElement* parent = offsetParentOf(&e);
        if (!parent || isTag(parent, "body")) {
            return edge + (vertical ? geometry_->scrollY() : geometry_->scrollX());
        }
        ElementGeometry pg = geometryOf(parent);
        if (!pg.hasBox) return edge;
        return vertical ? edge - (first(pg).y + pg.borderTop) : edge - (first(pg).x + pg.borderLeft);
    };
    // offsetWidth/offsetHeight: the border box as laid out (CSSOM View §7),
    // not as a transform shows it (scale() leaves them alone)
    auto layoutSize = [](const ElementGeometry& g, bool vertical) -> double {
        if (g.layoutRects.empty()) return vertical ? g.bounds().height : g.bounds().width;
        double low = 0, high = 0;
        bool any = false;
        for (const GeometryRect& r : g.layoutRects) {
            const double a = vertical ? r.y : r.x, b = a + (vertical ? r.height : r.width);
            low = any ? std::min(low, a) : a;
            high = any ? std::max(high, b) : b;
            any = true;
        }
        return high - low;
    };
    accessor(h, "offsetTop", on<DOMElement>("offsetTop", [offsetOrigin](DOMElement& e, const Info&) {
        return Value::number(roundPx(offsetOrigin(e, true)));
    }));
    accessor(h, "offsetLeft", on<DOMElement>("offsetLeft", [offsetOrigin](DOMElement& e, const Info&) {
        return Value::number(roundPx(offsetOrigin(e, false)));
    }));
    accessor(h, "offsetWidth", on<DOMElement>("offsetWidth", [this, layoutSize](DOMElement& e, const Info&) {
        return Value::number(roundPx(layoutSize(geometryOf(&e), false)));
    }));
    accessor(h, "offsetHeight", on<DOMElement>("offsetHeight", [this, layoutSize](DOMElement& e, const Info&) {
        return Value::number(roundPx(layoutSize(geometryOf(&e), true)));
    }));

    // The CSS namespace: feature queries and identifier escaping
    auto* css = new Object();
    method(css, "supports", 1, [](const Info& info) -> Value {
        if (info.argumentCount() >= 2) {
            return Value::boolean(cssSupportsDeclaration(info.argument(0).toString(), info.argument(1).toString()));
        }
        if (info.argumentCount() == 0) throw JSError("TypeError", "Failed to execute 'supports' on 'CSS': 1 argument required");
        return Value::boolean(cssSupportsCondition(info.argument(0).toString()));
    });
    method(css, "escape", 1, [](const Info& info) -> Value {
        if (info.argumentCount() == 0) throw JSError("TypeError", "Failed to execute 'escape' on 'CSS': 1 argument required");
        return str(cssEscapeIdentifier(info.argument(0).toString()));
    });
    vm_->setGlobal("CSS", Value::object(css));
    defineHidden(global_, "CSS", Value::object(css));

    // Window: viewport size and the page's scroll position. These are
    // [Replaceable]: assigning one (or `var scrollY = ...` at script level)
    // turns it into the page's own plain property.
    Object* w = global_;
    auto replaceable = [w](const std::string& name) -> BuiltinFn {
        return [w, name](const Info& info) -> Value {
            PropertyDescriptor desc;
            desc.value = info.argumentCount() > 0 ? info.argument(0) : Value::undefined();
            desc.attributes = PropertyAttribute::Writable | PropertyAttribute::Configurable |
                              PropertyAttribute::Enumerable;
            w->defineProperty(name, desc);
            return Value::undefined();
        };
    };
    accessor(w, "event", [this](const Info&) -> Value {
        return currentEvent_ ? Value::object(currentEvent_) : Value::undefined();
    }, replaceable("event"));
    accessor(w, "innerWidth", [this](const Info&) -> Value {
        return Value::number(geometry_ ? geometry_->viewportWidth() : kDefaultViewportWidth);
    }, replaceable("innerWidth"));
    accessor(w, "innerHeight", [this](const Info&) -> Value {
        return Value::number(geometry_ ? geometry_->viewportHeight() : kDefaultViewportHeight);
    }, replaceable("innerHeight"));
    // window.screen: the monitor's size (CSSOM View §4.3). There is no
    // taskbar to leave out, so the available area is the whole screen.
    Object* screenProto = makeInterface("Screen", nullptr);
    auto* screen = keep(new Object());
    screen->setPrototype(screenProto);
    auto screenSize = [this](bool width) -> double {
        if (!geometry_) return width ? kDefaultViewportWidth : kDefaultViewportHeight;
        return width ? geometry_->screenWidth() : geometry_->screenHeight();
    };
    for (const char* name : {"width", "availWidth"}) {
        accessor(screenProto, name, [screenSize](const Info&) { return Value::number(screenSize(true)); });
    }
    for (const char* name : {"height", "availHeight"}) {
        accessor(screenProto, name, [screenSize](const Info&) { return Value::number(screenSize(false)); });
    }
    for (const char* name : {"colorDepth", "pixelDepth"}) {
        accessor(screenProto, name, [](const Info&) { return Value::number(24); });
    }
    for (const char* name : {"availLeft", "availTop"}) {
        accessor(screenProto, name, [](const Info&) { return Value::number(0); });
    }
    accessor(w, "screen", [screen](const Info&) { return Value::object(screen); }, replaceable("screen"));
    for (const char* name : {"scrollX", "pageXOffset"}) {
        accessor(w, name, [this](const Info&) -> Value { return Value::number(geometry_ ? geometry_->scrollX() : 0); },
                 replaceable(name));
    }
    for (const char* name : {"scrollY", "pageYOffset"}) {
        accessor(w, name, [this](const Info&) -> Value { return Value::number(geometry_ ? geometry_->scrollY() : 0); },
                 replaceable(name));
    }
    for (const char* name : {"scrollTo", "scroll", "scrollBy"}) {
        bool relative = std::strcmp(name, "scrollBy") == 0;
        auto scroll = [this, relative](const Info& info) -> Value {
            if (!geometry_) return Value::undefined();
            double x = relative ? 0 : geometry_->scrollX(), y = relative ? 0 : geometry_->scrollY();
            scrollArguments(info, x, y);
            if (relative) { x += geometry_->scrollX(); y += geometry_->scrollY(); }
            scrollPage(x, y);
            return Value::undefined();
        };
        method(w, name, 2, scroll);
    }
}

// ----------------------------------------------------------------------------
// Document
// ----------------------------------------------------------------------------

namespace {

// UTF-16 code units of UTF-8 text, and the byte where unit `offset` starts
// (the end when it is past it)
size_t utf16Length(const std::string& text) {
    size_t units = 0;
    for (unsigned char c : text) {
        if ((c & 0xC0) != 0x80) units += c >= 0xF0 ? 2 : 1;
    }
    return units;
}

size_t utf8Offset(const std::string& text, size_t offset) {
    size_t units = 0, i = 0;
    while (i < text.size()) {
        units += static_cast<unsigned char>(text[i]) >= 0xF0 ? 2 : 1;
        if (units > offset) break;
        for (i++; i < text.size() && (static_cast<unsigned char>(text[i]) & 0xC0) == 0x80;) i++;
    }
    return i;
}

// What `node` is to the tree `other` is in: itself, or the host of the
// outermost shadow tree around it that `other` is not in (DOM §4.8)
DOMNode* retargeted(DOMNode* node, const DOMNode* other) {
    while (DOMShadowRoot* shadow = asShadowRoot(treeRoot(node))) {
        for (const DOMNode* n = other; n;) {
            if (n == shadow) return node;
            const DOMShadowRoot* around = asShadowRoot(n);
            n = around ? around->host() : n->parentNode();
        }
        node = shadow->host();
    }
    return node;
}

}  // namespace

// elementFromPoint() and elementsFromPoint() of documents and shadow roots
// (CSSOM View §5, CSS Scoping): what a press at the point would land on
void DOMBindings::installHitTesting(Object* proto) {
    const auto hits = [this](DOMNode& root, const Info& info, const char* method) {
        std::vector<DOMElement*> found;
        double at[2];
        for (size_t i = 0; i < 2; i++) {
            at[i] = info.argument(i).toNumber();
            if (std::isfinite(at[i])) continue;
            throw JSError("TypeError", std::string("Failed to execute '") + method + "' on 'Document': " +
                          (info.argumentCount() < 2 ? "2 arguments required, but only " + std::to_string(info.argumentCount()) + " present."
                                                    : "The provided double value is non-finite."));
        }
        const DOMNode* tree = &root;
        while (const DOMShadowRoot* shadow = asShadowRoot(const_cast<DOMNode*>(tree))) tree = treeRoot(shadow->host());
        if (!geometry_ || tree != document_) return found;
        for (const DOMElement* hit : geometry_->elementsAt(at[0], at[1])) {
            if (!isConnectedTo(hit, document_)) continue;   // (the layout is the tab in front's)
            DOMElement* element = asElement(retargeted(const_cast<DOMElement*>(hit), &root));
            if (element && std::find(found.begin(), found.end(), element) == found.end()) found.push_back(element);
        }
        return found;
    };
    method(proto, "elementFromPoint", 2, on<DOMNode>("elementFromPoint", [this, hits](DOMNode& root, const Info& info) {
        const std::vector<DOMElement*> found = hits(root, info, "elementFromPoint");
        return found.empty() ? Value::null() : wrap(found.front());
    }));
    method(proto, "elementsFromPoint", 2, on<DOMNode>("elementsFromPoint", [this, hits](DOMNode& root, const Info& info) {
        auto* list = Zepra::Runtime::collectable(new Array());
        const Value result = Value::object(list);
        for (DOMElement* element : hits(root, info, "elementsFromPoint")) list->push(wrap(element));
        return result;
    }));
}

void DOMBindings::installDocumentInterface() {
    Object* p = documentProto_;
    htmlDocumentProto_ = makeInterface("HTMLDocument", documentProto_);

    accessor(p, "documentElement", on<DOMDocument>("documentElement", [this](DOMDocument& d, const Info&) {
        return wrap(d.documentElement());
    }));
    accessor(p, "head", on<DOMDocument>("head", [this](DOMDocument& d, const Info&) { return wrap(d.head()); }));
    accessor(p, "body", on<DOMDocument>("body", [this](DOMDocument& d, const Info&) { return wrap(d.body()); }),
        on<DOMDocument>("body", [this](DOMDocument& d, const Info& info) {
            // The new <body> takes the place of the current one (HTML §3.1.4)
            DOMElement* element = info.argument(0).isObject() ? asElement(nodeOf(info.argument(0).asObject())) : nullptr;
            if (!element || !(isTag(element, "body") || isTag(element, "frameset"))) {
                throwDOMException("HierarchyRequestError", "Failed to set the 'body' property on 'Document': The new body element is of a type other than 'body' or 'frameset'.");
            }
            DOMElement* current = d.body();
            if (current == element) return Value::undefined();
            DOMNode* parent = current ? current->parentNode() : d.documentElement();
            if (!parent) throwDOMException("HierarchyRequestError", "Failed to set the 'body' property on 'Document': No document element exists.");
            insert(parent, element, current, "body");
            if (current && current->parentNode() == parent) wrapperOf(current)->owned = parent->removeChild(current);
            return Value::undefined();
        }));
    accessor(p, "scrollingElement", on<DOMDocument>("scrollingElement", [this](DOMDocument& d, const Info&) {
        return wrap(d.documentElement());
    }));
    accessor(p, "activeElement", on<DOMDocument>("activeElement", [this](DOMDocument& d, const Info&) {
        DOMElement* focused = focusedElement();
        // (inside a shadow tree: its host)
        return wrap(focused ? retargeted(focused, &d) : d.body());
    }));
    // Where a run of a text node is, and the place between characters nearest
    // to a point: the Range script takes these away (kPlatformShims)
    defineHidden(p, "__zepraTextRects", Value::object(keep(new Function("textRects", on<DOMDocument>("textRects",
        [this](DOMDocument&, const Info& info) {
            auto* list = Zepra::Runtime::collectable(new Array());
            const Value result = Value::object(list);
            const DOMNode* text = info.argument(0).isObject() ? nodeOf(info.argument(0).asObject()) : nullptr;
            if (!geometry_ || !text || text->nodeType() != NodeType::Text || !isConnectedTo(text, document_)) return result;
            const std::string data = text->nodeValue();
            const size_t start = utf8Offset(data, static_cast<size_t>(std::max(0.0, finiteOrZero(info.argument(1).toNumber()))));
            const size_t end = utf8Offset(data, static_cast<size_t>(std::max(0.0, finiteOrZero(info.argument(2).toNumber()))));
            for (const GeometryRect& r : geometry_->textRects(text, start, end)) list->push(rectObject(r));
            return result;
        }), 3))));
    defineHidden(p, "__zepraCaretAt", Value::object(keep(new Function("caretAt", on<DOMDocument>("caretAt",
        [this](DOMDocument&, const Info& info) {
            const double x = info.argument(0).toNumber(), y = info.argument(1).toNumber();
            const TextPosition at = geometry_ && std::isfinite(x) && std::isfinite(y) ? geometry_->caretAt(x, y) : TextPosition{};
            if (!at.node || !isConnectedTo(at.node, document_)) return Value::null();
            auto* pair = Zepra::Runtime::collectable(new Array());
            const Value result = Value::object(pair);
            DOMNode* node = const_cast<DOMNode*>(at.node);
            const DOMNode* seen = retargeted(node, document_);
            pair->push(wrap(const_cast<DOMNode*>(seen)));
            const bool inText = seen == node && node->nodeType() == NodeType::Text;
            pair->push(Value::number(inText ? static_cast<double>(utf16Length(node->nodeValue().substr(0, at.offset))) : 0));
            return result;
        }), 2))));
    installHitTesting(p);
    method(p, "hasFocus", 0, on<DOMDocument>("hasFocus", [this](DOMDocument& d, const Info&) {
        return Value::boolean(&d == document_ && documentFocused_);
    }));
    accessor(p, "title",
        on<DOMDocument>("title", [](DOMDocument& d, const Info&) {
            std::string title = d.title();
            // Whitespace stripped and collapsed
            std::string out;
            for (char c : title) {
                bool space = std::isspace(static_cast<unsigned char>(c));
                if (space) { if (!out.empty() && out.back() != ' ') out += ' '; }
                else out += c;
            }
            if (!out.empty() && out.back() == ' ') out.pop_back();
            return str(out);
        }),
        on<DOMDocument>("title", [this](DOMDocument& d, const Info& info) {
            DOMElement* head = d.head();
            if (!head) return Value::undefined();
            DOMElement* title = nullptr;
            for (const auto& c : head->childNodes()) {
                if (DOMElement* e = asElement(c.get()); e && lower(e->tagName()) == "title") { title = e; break; }
            }
            if (!title) title = static_cast<DOMElement*>(head->appendChild(d.createElement("title")));
            setText(title, info.argument(0).toString());
            return Value::undefined();
        }));
    accessor(p, "readyState", on<DOMDocument>("readyState", [this](DOMDocument&, const Info&) { return str(readyState_); }));
    auto pageUrl = [this]() {
        Value url = vm_->getGlobal("__zepraPageUrl");
        return url.isString() ? url.toString() : std::string();
    };
    accessor(p, "URL", on<DOMDocument>("URL", [pageUrl](DOMDocument&, const Info&) { return str(pageUrl()); }));
    accessor(p, "documentURI", on<DOMDocument>("documentURI", [pageUrl](DOMDocument&, const Info&) { return str(pageUrl()); }));
    accessor(p, "referrer", on<DOMDocument>("referrer", [this](DOMDocument& d, const Info&) {
        return str(&d == document_ ? referrer_ : std::string());
    }));
    accessor(p, "defaultView", on<DOMDocument>("defaultView", [this](DOMDocument& d, const Info&) {
        // (with frames, a document that no window shows has none)
        if (frameHooks_.window && &d != document_) return Value::null();
        return Value::object(windowProxy());
    }));
    accessor(p, "location", on<DOMDocument>("location", [this](DOMDocument&, const Info&) {
        return vm_->getMember(Value::object(global_), "location");
    }), on<DOMDocument>("location", [this](DOMDocument&, const Info& info) {   // [PutForwards=href]
        vm_->setMember(Value::object(global_), "location", info.argument(0));
        return Value::undefined();
    }));
    accessor(p, "compatMode", on<DOMDocument>("compatMode", [](DOMDocument& d, const Info&) {
        return str(d.quirksMode() ? "BackCompat" : "CSS1Compat");
    }));
    accessor(p, "characterSet", on<DOMDocument>("characterSet", [](DOMDocument&, const Info&) { return str("UTF-8"); }));
    defineHidden(p, "charset", str("UTF-8"));
    defineHidden(p, "contentType", str("text/html"));
    accessor(p, "hidden", on<DOMDocument>("hidden", [this](DOMDocument&, const Info&) {
        return Value::boolean(pageHidden_);
    }));
    accessor(p, "visibilityState", on<DOMDocument>("visibilityState", [this](DOMDocument&, const Info&) {
        return str(pageHidden_ ? "hidden" : "visible");
    }));
    defineHidden(p, "doctype", Value::null());
    // The <script> whose classic script is running (null in callbacks,
    // events and module scripts)
    accessor(p, "currentScript", on<DOMDocument>("currentScript", [this](DOMDocument&, const Info&) {
        return currentScript_ ? wrap(currentScript_) : Value::null();
    }));
    // document.scripts: the <script> elements, in tree order
    accessor(p, "scripts", on<DOMDocument>("scripts", [this](DOMDocument& d, const Info&) {
        std::vector<DOMElement*> found;
        collectByTag(d, "script", found);
        return elementList(found);
    }));

    // document.all: one HTMLAllCollection per bindings. It has [[IsHTMLDDA]]
    // (falsy, typeof "undefined", == undefined) as in browsers, which is what
    // `x === document.all` sanitizer checks (YouTube's) rely on. length,
    // item() and namedItem() are live; there is no indexed access.
    {
        Object* allProto = makeInterface("HTMLAllCollection", nullptr);
        accessor(allProto, "length", [this](const FunctionCallInfo&) -> Value {
            std::vector<DOMElement*> found;
            if (document_) collectByTag(*document_, "*", found);
            return Value::number(static_cast<double>(found.size()));
        });
        method(allProto, "item", 1, [this](const FunctionCallInfo& info) -> Value {
            std::vector<DOMElement*> found;
            if (document_) collectByTag(*document_, "*", found);
            double i = info.argument(0).toNumber();
            if (i >= 0 && i < static_cast<double>(found.size())) return wrap(found[static_cast<size_t>(i)]);
            return Value::null();
        });
        method(allProto, "namedItem", 1, [this](const FunctionCallInfo& info) -> Value {
            std::vector<DOMElement*> found;
            if (document_) collectByTag(*document_, "*", found);
            std::string name = argString(info, 0);
            for (DOMElement* e : found) {
                if (e->getAttribute("id") == name || e->getAttribute("name") == name) return wrap(e);
            }
            return Value::null();
        });
        allCollection_ = new Object();
        allCollection_->setPrototype(allProto);
        allCollection_->markHTMLDDA();
        accessor(p, "all", [this](const FunctionCallInfo&) -> Value { return Value::object(allCollection_); });
    }

    // document.write()/writeln(): the arguments joined, into the page's
    // parser at its insertion point (ScriptContext::documentWrite)
    for (bool line : {false, true}) {
        method(p, line ? "writeln" : "write", 0, [this, line](const FunctionCallInfo& info) -> Value {
            std::string text;
            for (size_t i = 0; i < info.argumentCount(); i++) text += info.argument(i).toString();
            if (line) text += "\n";
            if (streamHooks_.write) streamHooks_.write(text);
            return Value::undefined();
        });
    }
    method(p, "open", 0, [this](const FunctionCallInfo& info) -> Value {
        if (streamHooks_.open) streamHooks_.open();
        return info.thisValue();
    });
    method(p, "close", 0, [this](const FunctionCallInfo&) -> Value {
        if (streamHooks_.close) streamHooks_.close();
        return Value::undefined();
    });
    auto createElement = [this](DOMDocument& d, const std::string& tag, bool svg) -> Value {
        if (tag.empty()) {
            throwDOMException("InvalidCharacterError", "Failed to execute 'createElement' on 'Document': The tag name provided ('') is not a valid name.");
        }
        // (a name in the SVG namespace keeps its case: linearGradient, clipPath)
        std::string localName = svg ? tag : lower(tag);
        // A defined custom element is made by its class
        if (!svg) {
            Value custom = customElements_->create(localName);
            if (!custom.isUndefined()) return custom;
        }
        std::unique_ptr<DOMElement> el = d.createElement(localName);
        el->setSvgNamespace(svg);
        // A script a script made is async unless it sets async = false
        if (isScriptElement(el.get())) el->setScriptForceAsync(true);
        return own(std::move(el));
    };
    method(p, "createElement", 1, on<DOMDocument>("createElement", [createElement](DOMDocument& d, const Info& info) {
        return createElement(d, argString(info, 0), false);
    }));
    method(p, "createElementNS", 2, on<DOMDocument>("createElementNS", [createElement](DOMDocument& d, const Info& info) {
        std::string name = argString(info, 1);
        size_t colon = name.find(':');
        bool svg = !info.argument(0).isNullOrUndefined() && argString(info, 0) == "http://www.w3.org/2000/svg";
        return createElement(d, colon == std::string::npos ? name : name.substr(colon + 1), svg);
    }));
    // importNode: a copy for this document (its custom elements upgraded);
    // adoptNode: the node itself, taken out of where it is
    method(p, "importNode", 1, on<DOMDocument>("importNode", [this](DOMDocument& d, const Info& info) {
        DOMNode* node = nodeArg(info, 0, "importNode", false);
        if (node->nodeType() == NodeType::Document || asShadowRoot(node)) {
            throwDOMException("NotSupportedError", "Failed to execute 'importNode' on 'Document': The node provided is a document or shadow root, which may not be imported.");
        }
        std::unique_ptr<DOMNode> clone = node->cloneNode(info.argument(1).toBoolean());
        std::function<void(DOMNode*)> adoptAll = [&](DOMNode* n) {
            n->setOwnerDocument(&d);
            if (DOMElement* el = asElement(n); el && el->existingTemplateContent()) adoptAll(el->existingTemplateContent());
            for (const auto& c : n->childNodes()) adoptAll(c.get());
        };
        adoptAll(clone.get());
        DOMNode* raw = clone.get();
        Value result = own(std::move(clone));
        customElements_->enqueueUpgrades(raw);
        return result;
    }));
    method(p, "adoptNode", 1, on<DOMDocument>("adoptNode", [this](DOMDocument&, const Info& info) {
        DOMNode* node = nodeArg(info, 0, "adoptNode", false);
        if (node->nodeType() == NodeType::Document) {
            throwDOMException("NotSupportedError", "Failed to execute 'adoptNode' on 'Document': The node provided is a document, which may not be adopted.");
        }
        if (asShadowRoot(node)) {
            throwDOMException("HierarchyRequestError", "Failed to execute 'adoptNode' on 'Document': The node provided is a shadow root, which may not be adopted.");
        }
        if (DOMNode* parent = node->parentNode()) {
            std::unique_ptr<DOMNode> removed = parent->removeChild(node);
            wrapperOf(node)->owned = std::move(removed);
        }
        if (bindingsOf(node) != this) adopt(node);
        return info.argument(0);
    }));
    auto own = [this](std::unique_ptr<DOMNode> node) -> Value {
        DOMNode* raw = node.get();
        NodeWrapper* w = wrapperOf(raw);
        w->owned = std::move(node);
        return Value::object(w);
    };
    method(p, "createTextNode", 1, on<DOMDocument>("createTextNode", [own](DOMDocument& d, const Info& info) {
        return own(d.createTextNode(argString(info, 0)));
    }));
    method(p, "createComment", 1, on<DOMDocument>("createComment", [own](DOMDocument& d, const Info& info) {
        return own(d.createComment(argString(info, 0)));
    }));
    method(p, "createDocumentFragment", 0, on<DOMDocument>("createDocumentFragment", [own](DOMDocument& d, const Info&) {
        return own(d.createDocumentFragment());
    }));
    // new Text(data), new Comment(data), new DocumentFragment(): nodes of the
    // page's document (DOM §4.7, §4.11, §4.14)
    auto nodeConstructor = [this, own](const char* name, Object* proto, std::function<std::unique_ptr<DOMNode>(const std::string&)> make) {
        auto* ctor = new Function(name, [this, own, name, make](const FunctionCallInfo& info) -> Value {
            if (!document_) throw JSError("TypeError", std::string("Illegal constructor: ") + name);
            return own(make(info.argument(0).isUndefined() ? std::string() : info.argument(0).toString()));
        }, 0);
        ctor->set("prototype", Value::object(proto));
        defineHidden(proto, "constructor", Value::object(ctor));
        vm_->setGlobal(name, Value::object(ctor));
        if (global_) defineHidden(global_, name, Value::object(ctor));
    };
    nodeConstructor("Text", textProto_, [this](const std::string& data) -> std::unique_ptr<DOMNode> { return document_->createTextNode(data); });
    nodeConstructor("Comment", commentProto_, [this](const std::string& data) -> std::unique_ptr<DOMNode> { return document_->createComment(data); });
    nodeConstructor("DocumentFragment", fragmentProto_, [this](const std::string&) -> std::unique_ptr<DOMNode> { return document_->createDocumentFragment(); });
    method(p, "createEvent", 1, on<DOMDocument>("createEvent", [this](DOMDocument&, const Info& info) {
        std::string kind = lower(argString(info, 0));
        Object* proto = kind.rfind("mouse", 0) == 0 ? mouseEventProto_ : eventProto_;
        // The legacy interface names (createEvent('CustomEvent').initCustomEvent(...))
        static const std::pair<const char*, const char*> kInterfaces[] = {
            {"customevent", "CustomEvent"}, {"uievent", "UIEvent"}, {"uievents", "UIEvent"},
            {"keyboardevent", "KeyboardEvent"}, {"focusevent", "FocusEvent"}, {"inputevent", "InputEvent"}};
        for (const auto& [legacy, name] : kInterfaces) {
            if (kind != legacy) continue;
            Value ctor = vm_->getGlobal(name);
            Value p = ctor.isObject() ? vm_->getMember(ctor, "prototype") : Value::undefined();
            if (p.isObject()) proto = p.asObject();
        }
        EventObject* e = newEvent(proto, "", Value::undefined());
        return Value::object(e);
    }));
    method(p, "getElementById", 1, on<DOMDocument>("getElementById", [this](DOMDocument& d, const Info& info) {
        return wrap(d.getElementById(argString(info, 0)));
    }));
    method(fragmentProto_, "getElementById", 1, on<DOMDocumentFragment>("getElementById", [this](DOMDocumentFragment& f, const Info& info) {
        std::string id = argString(info, 0);
        for (const auto& c : f.childNodes()) {
            if (DOMElement* e = asElement(c.get())) {
                if (DOMElement* found = e->getElementById(id)) return wrap(found);
            }
        }
        return Value::null();
    }));
    // The browser holds the cookies and knows whose page this is (setCookieAccess)
    accessor(p, "cookie",
        on<DOMDocument>("cookie", [this](DOMDocument&, const Info&) {
            if (cookieCheck_ && !cookieCheck_()) return str("");
            return str(readCookies_ ? readCookies_() : std::string());
        }),
        on<DOMDocument>("cookie", [this](DOMDocument&, const Info& info) {
            if (cookieCheck_ && !cookieCheck_()) return Value::undefined();
            const std::string cookie = argString(info, 0);
            if (writeCookie_) writeCookie_(cookie);
            return Value::undefined();
        }));
    method(p, "getElementsByName", 1, on<DOMDocument>("getElementsByName", [this](DOMDocument& d, const Info& info) {
        return liveCollection(&d, [name = argString(info, 0)](DOMNode& of) {
            std::vector<DOMElement*> found;
            collectByTag(of, "*", found);
            std::erase_if(found, [&](DOMElement* e) { return e->getAttribute("name") != name; });
            return found;
        }, nodeListProto_);
    }));
}

void DOMBindings::installDocument(DOMDocument* document) {
    document_ = document;
    if (!document_) return;
    documentOwners()[document_] = this;
    document_->setMutationSink(customElements_->sink(mutationObservers_.get()));
    Value doc = wrap(document_);
    vm_->setGlobal("document", doc);
    defineHidden(global_, "document", doc);
}

// ----------------------------------------------------------------------------
// Forms: form.submit(), requestSubmit(), reset(), elements; control.form
// ----------------------------------------------------------------------------

void DOMBindings::installForms() {
    Object* form = tagInterfaces_["form"].second;
    method(form, "submit", 0, on<DOMElement>("submit", [this](DOMElement& f, const Info&) {
        submit(&f, nullptr);
        return Value::undefined();
    }));
    method(form, "requestSubmit", 0, on<DOMElement>("requestSubmit", [this](DOMElement& f, const Info& info) {
        DOMElement* submitter = nullptr;
        if (!info.argument(0).isNullOrUndefined()) {
            submitter = asElement(nodeOf(info.argument(0).isObject() ? info.argument(0).asObject() : nullptr));
            if (!submitter || !isSubmitButton(submitter)) {
                throw JSError("TypeError", "Failed to execute 'requestSubmit' on 'HTMLFormElement': The specified element is not a submit button.");
            }
            if (formOwner(submitter) != &f) {
                throwDOMException("NotFoundError", "Failed to execute 'requestSubmit' on 'HTMLFormElement': The specified element is not owned by this form element.");
            }
        }
        requestSubmit(&f, submitter);
        return Value::undefined();
    }));
    method(form, "reset", 0, on<DOMElement>("reset", [this](DOMElement& f, const Info&) {
        resetForm(&f);
        return Value::undefined();
    }));
    // checkValidity/reportValidity: the platform shims' constraint validation
    accessor(form, "elements", on<DOMElement>("elements", [this](DOMElement& f, const Info&) {
        Value list = liveCollection(&f, [](DOMNode& of) { return formControls(static_cast<DOMElement*>(&of)); },
                                    formControlsProto_);
        static_cast<LiveList*>(list.asObject())->formControls = true;
        return list;
    }));
    accessor(form, "length", on<DOMElement>("length", [](DOMElement& f, const Info&) {
        return Value::number(static_cast<double>(formControls(&f).size()));
    }));

    // control.form: the form owner (form attribute, else the <form> around it)
    for (const char* tag : {"input", "button", "select", "textarea", "fieldset", "output", "object"}) {
        auto it = tagInterfaces_.find(tag);
        if (it == tagInterfaces_.end() || it->second.second->getOwnPropertyDescriptor("form")) continue;
        accessor(it->second.second, "form", on<DOMElement>("form", [this](DOMElement& e, const Info&) {
            DOMElement* owner = formOwner(&e);
            return owner ? wrap(owner) : Value::null();
        }));
    }
    // <select> and <option>: the live selection (not the selected attribute)
    Object* select = tagInterfaces_["select"].second;
    Object* option = tagInterfaces_["option"].second;
    accessor(select, "selectedIndex",
        on<DOMElement>("selectedIndex", [](DOMElement& e, const Info&) {
            return Value::number(static_cast<double>(selectedIndex(&e)));
        }),
        on<DOMElement>("selectedIndex", [this](DOMElement& e, const Info& info) {
            double n = info.argument(0).toNumber();
            setSelectedIndex(&e, std::isfinite(n) ? static_cast<long>(n) : -1);
            noteSubtreeStyleChange(&e);   // its options' :checked
            return Value::undefined();
        }));
    accessor(select, "options", on<DOMElement>("options", [this](DOMElement& e, const Info&) {
        Value list = liveCollection(&e, [](DOMNode& of) { return selectOptions(static_cast<DOMElement*>(&of)); },
                                    optionsProto_);
        // options[i] = option replaces or adds one, options[i] = null
        // removes it (HTML 2.6.4.3)
        auto* options = static_cast<LiveList*>(list.asObject());
        options->store = [this, options](uint32_t index, Value value) {
            auto* select = asElement(options->owner->node);
            if (!select) return;
            const std::vector<DOMElement*> now = selectOptions(select);
            DOMElement* old = index < now.size() ? now[index] : nullptr;
            if (value.isNullOrUndefined()) {
                if (old) wrapperOf(old)->owned = old->parentNode()->removeChild(old);
                return;
            }
            DOMNode* added = value.isObject() ? nodeOf(value.asObject()) : nullptr;
            if (!asElement(added) || lower(asElement(added)->tagName()) != "option") {
                throw JSError("TypeError", "Failed to set an indexed property on 'HTMLOptionsCollection': parameter 2 is not of type 'HTMLOptionElement'.");
            }
            if (added == old || index > now.size() + 100000) return;
            for (size_t n = now.size(); n < index; n++) select->appendChild(document_->createElement("option"));
            insert(old ? old->parentNode() : select, added, old, "add");
            if (old && old->parentNode()) wrapperOf(old)->owned = old->parentNode()->removeChild(old);
        };
        return list;
    }));
    accessor(select, "length", on<DOMElement>("length", [](DOMElement& e, const Info&) {
        return Value::number(static_cast<double>(selectOptions(&e).size()));
    }), on<DOMElement>("length", [this](DOMElement& e, const Info& info) {
        // Fewer: the last options go. More: empty options are added
        const double wanted = info.argument(0).toNumber();
        std::vector<DOMElement*> options = selectOptions(&e);
        if (!(wanted >= 0) || (wanted > static_cast<double>(options.size()) && wanted > 100000)) return Value::undefined();
        const size_t count = static_cast<size_t>(wanted);
        for (; options.size() > count; options.pop_back()) {
            DOMElement* last = options.back();
            if (DOMNode* parent = last->parentNode()) wrapperOf(last)->owned = parent->removeChild(last);
        }
        for (size_t i = options.size(); i < count && document_; ++i) e.appendChild(document_->createElement("option"));
        return Value::undefined();
    }));
    accessor(select, "type", on<DOMElement>("type", [](DOMElement& e, const Info&) {
        return str(isSingleSelect(&e) ? "select-one" : "select-multiple");
    }));
    accessor(select, "selectedOptions", on<DOMElement>("selectedOptions", [this](DOMElement& e, const Info&) {
        std::vector<DOMElement*> selected;
        if (isSingleSelect(&e)) {
            long index = selectedIndex(&e);
            if (index >= 0) selected.push_back(selectOptions(&e)[static_cast<size_t>(index)]);
        } else {
            for (DOMElement* o : selectOptions(&e)) if (optionSelected(o)) selected.push_back(o);
        }
        return elementList(selected);
    }));
    method(select, "item", 1, on<DOMElement>("item", [this](DOMElement& e, const Info& info) {
        std::vector<DOMElement*> options = selectOptions(&e);
        double n = info.argument(0).toNumber();
        if (!(n >= 0) || n >= static_cast<double>(options.size())) return Value::null();
        return wrap(options[static_cast<size_t>(n)]);
    }));
    // add(option, before): before is an element, an index, or null (the end)
    method(select, "add", 1, on<DOMElement>("add", [this](DOMElement& e, const Info& info) {
        DOMNode* child = nodeArg(info, 0, "add", false);
        DOMNode* before = nullptr;
        Value b = info.argument(1);
        if (b.isNumber()) {
            std::vector<DOMElement*> options = selectOptions(&e);
            double n = b.asNumber();
            if (n >= 0 && n < static_cast<double>(options.size())) before = options[static_cast<size_t>(n)];
        } else if (b.isObject()) {
            before = nodeArg(info, 1, "add", true);
        }
        DOMNode* parent = before ? before->parentNode() : &e;
        insert(parent ? parent : &e, child, before, "add");
        return Value::undefined();
    }));
    // remove(): the select itself; remove(index): that option
    method(select, "remove", 0, on<DOMElement>("remove", [this](DOMElement& e, const Info& info) {
        DOMElement* target = &e;
        if (info.argumentCount() > 0) {
            std::vector<DOMElement*> options = selectOptions(&e);
            double n = info.argument(0).toNumber();
            if (!(n >= 0) || n >= static_cast<double>(options.size())) return Value::undefined();
            target = options[static_cast<size_t>(n)];
        }
        if (DOMNode* parent = target->parentNode()) wrapperOf(target)->owned = parent->removeChild(target);
        return Value::undefined();
    }));
    accessor(option, "selected",
        on<DOMElement>("selected", [](DOMElement& e, const Info&) {
            DOMElement* owner = optionOwner(&e);
            if (owner && isSingleSelect(owner)) {
                long index = selectedIndex(owner);
                return Value::boolean(index >= 0 && selectOptions(owner)[static_cast<size_t>(index)] == &e);
            }
            return Value::boolean(optionSelected(&e));
        }),
        on<DOMElement>("selected", [this](DOMElement& e, const Info& info) {
            setOptionSelected(&e, info.argument(0).toBoolean());
            // The select's other options may lose :checked
            if (DOMElement* owner = optionOwner(&e)) noteSubtreeStyleChange(owner);
            else noteStateChange(&e, "checked");
            return Value::undefined();
        }));
    accessor(option, "defaultSelected",
        on<DOMElement>("defaultSelected", [](DOMElement& e, const Info&) { return Value::boolean(e.hasAttribute("selected")); }),
        on<DOMElement>("defaultSelected", [](DOMElement& e, const Info& info) {
            if (info.argument(0).toBoolean()) e.setAttribute("selected", "");
            else e.removeAttribute("selected");
            return Value::undefined();
        }));
    accessor(option, "index", on<DOMElement>("index", [](DOMElement& e, const Info&) {
        std::vector<DOMElement*> options = selectOptions(optionOwner(&e));
        auto it = std::find(options.begin(), options.end(), &e);
        return Value::number(it == options.end() ? 0 : static_cast<double>(it - options.begin()));
    }));
    accessor(option, "text",
        on<DOMElement>("text", [](DOMElement& e, const Info&) { return str(optionText(&e)); }),
        on<DOMElement>("text", [this](DOMElement& e, const Info& info) {
            setText(&e, argString(info, 0));
            return Value::undefined();
        }));
    accessor(option, "label",
        on<DOMElement>("label", [](DOMElement& e, const Info&) { return str(optionLabel(&e)); }),
        on<DOMElement>("label", [](DOMElement& e, const Info& info) {
            e.setAttribute("label", info.argument(0).toString());
            return Value::undefined();
        }));
    accessor(option, "form", on<DOMElement>("form", [this](DOMElement& e, const Info&) {
        DOMElement* owner = formOwner(optionOwner(&e));
        return owner ? wrap(owner) : Value::null();
    }));
    // new Option(text, value, defaultSelected, selected)
    {
        auto* ctor = new Function("Option", [this](const FunctionCallInfo& info) -> Value {
            if (!document_) throw JSError("TypeError", "Illegal constructor: Option");
            std::unique_ptr<DOMNode> el = document_->createElement("option");
            auto* e = static_cast<DOMElement*>(el.get());
            if (info.argumentCount() > 0 && !info.argument(0).isUndefined()) {
                std::string text = info.argument(0).toString();
                if (!text.empty()) e->appendChild(document_->createTextNode(text));
            }
            if (info.argumentCount() > 1 && !info.argument(1).isUndefined()) e->setAttribute("value", info.argument(1).toString());
            if (info.argument(2).toBoolean()) e->setAttribute("selected", "");
            if (info.argumentCount() > 3) e->setDirtyChecked(info.argument(3).toBoolean());
            NodeWrapper* w = wrapperOf(e);
            w->owned = std::move(el);
            return Value::object(w);
        }, 0);
        ctor->set("prototype", Value::object(option));
        vm_->setGlobal("Option", Value::object(ctor));
        if (global_) defineHidden(global_, "Option", Value::object(ctor));
    }
    // HTMLHyperlinkElementUtils (<a>, <area>): href is the resolved URL and
    // its parts read like location's. Setting a part rewrites href.
    {
        auto parsed = [this](DOMElement& e) {
            return PageUrl::resolve(documentUrl(), e.getAttribute("href"));
        };
        for (const char* tag : {"a", "area"}) {
            Object* proto = tagInterfaces_[tag].second;
            if (!proto) continue;
            accessor(proto, "href",
                on<DOMElement>("href", [parsed](DOMElement& e, const Info&) {
                    if (!e.hasAttribute("href")) return str("");
                    PageUrl url = parsed(e);
                    return str(url.valid ? url.href() : e.getAttribute("href"));
                }),
                on<DOMElement>("href", [](DOMElement& e, const Info& info) {
                    e.setAttribute("href", info.argument(0).toString());
                    return Value::undefined();
                }));
            using Part = std::string (*)(const PageUrl&);
            const std::pair<const char*, Part> parts[] = {
                {"protocol", [](const PageUrl& u) { return u.protocol; }},
                {"host", [](const PageUrl& u) { return u.host(); }},
                {"hostname", [](const PageUrl& u) { return u.hostname; }},
                {"port", [](const PageUrl& u) { return u.port; }},
                {"pathname", [](const PageUrl& u) { return u.pathname; }},
                {"search", [](const PageUrl& u) { return u.search(); }},
                {"hash", [](const PageUrl& u) { return u.hash(); }},
                {"origin", [](const PageUrl& u) { return u.origin(); }},
                {"username", [](const PageUrl& u) { return u.username; }},
                {"password", [](const PageUrl& u) { return u.password; }},
            };
            for (const auto& [name, part] : parts) {
                std::string property = name;
                BuiltinFn setter = nullptr;
                if (property != "origin") {
                    setter = on<DOMElement>(name, [parsed, property](DOMElement& e, const Info& info) {
                        PageUrl url = parsed(e);
                        if (!url.valid) return Value::undefined();
                        std::string v = info.argument(0).toString();
                        if (property == "protocol") {
                            const std::string scheme = v.substr(0, v.find(':'));
                            PageUrl changed = PageUrl::parse(scheme + ":" + url.href().substr(url.protocol.size()));
                            if (scheme.empty() || !changed.valid) return Value::undefined();
                            url = changed;
                        }
                        if (property == "host" || property == "hostname" || property == "port") {
                            PageUrl changed = PageUrl::parse(url.protocol + "//" + (property == "port" ? url.hostname + ":" + v : v));
                            if (!changed.valid || !url.hierarchical) return Value::undefined();
                            if (property != "port") url.hostname = changed.hostname;
                            if (property == "port" || (property == "host" && !changed.port.empty())) url.port = changed.port;
                        }
                        if (property == "username") url.username = v;
                        if (property == "password") url.password = v;
                        if (!v.empty() && v[0] == (property == "search" ? '?' : '#')) v.erase(0, 1);
                        if (property == "pathname") url.pathname = v.empty() || v[0] != '/' ? "/" + v : v;
                        if (property == "search") { url.query = v; url.hasQuery = !v.empty(); }
                        if (property == "hash") { url.fragment = v; url.hasFragment = !v.empty(); }
                        e.setAttribute("href", url.href());
                        return Value::undefined();
                    });
                }
                accessor(proto, name,
                    on<DOMElement>(name, [parsed, part](DOMElement& e, const Info&) {
                        if (!e.hasAttribute("href")) return str("");
                        PageUrl url = parsed(e);
                        return str(url.valid ? part(url) : "");
                    }),
                    setter);
            }
        }
    }
    // HTMLScriptElement: src reads as an absolute URL; async is true for a
    // script a script made until it says otherwise ("force async"); text is
    // the script's source. Setting src or text on a connected script that has
    // not run yet prepares it.
    {
        Object* script = tagInterfaces_["script"].second;
        accessor(script, "src",
            on<DOMElement>("src", [this](DOMElement& e, const Info&) {
                if (!e.hasAttribute("src")) return str("");
                std::string src = e.getAttribute("src");
                PageUrl url = PageUrl::resolve(documentUrl(), src);
                return str(url.valid ? url.href() : src);
            }),
            on<DOMElement>("src", [this](DOMElement& e, const Info& info) {
                e.setAttribute("src", info.argument(0).toString());
                scriptAttributeChanged(&e, "src");
                return Value::undefined();
            }));
        accessor(script, "async",
            on<DOMElement>("async", [](DOMElement& e, const Info&) {
                return Value::boolean(e.scriptForceAsync() || e.hasAttribute("async"));
            }),
            on<DOMElement>("async", [](DOMElement& e, const Info& info) {
                e.setScriptForceAsync(false);
                if (info.argument(0).toBoolean()) e.setAttribute("async", "");
                else e.removeAttribute("async");
                return Value::undefined();
            }));
        accessor(script, "text",
            on<DOMElement>("text", [](DOMElement& e, const Info&) {
                std::string text;
                for (const auto& c : e.childNodes()) {
                    if (c->nodeType() == NodeType::Text) text += c->nodeValue();
                }
                return str(text);
            }),
            on<DOMElement>("text", [this](DOMElement& e, const Info& info) {
                setText(&e, info.argument(0).toString());
                return Value::undefined();
            }));
    }
    // HTMLImageElement: src reads as an absolute URL and setting it loads
    // the image for scripts; complete, naturalWidth/Height and width/height
    // (the attribute, else the natural size). Bing's favicon loader waits
    // for the load event of an image it never puts in the document
    {
        Object* img = tagInterfaces_["img"].second;
        accessor(img, "src",
            on<DOMElement>("src", [this](DOMElement& e, const Info&) {
                if (!e.hasAttribute("src")) return str("");
                std::string src = e.getAttribute("src");
                PageUrl url = PageUrl::resolve(documentUrl(), src);
                return str(url.valid ? url.href() : src);
            }),
            on<DOMElement>("src", [this](DOMElement& e, const Info& info) {
                e.setAttribute("src", info.argument(0).toString());
                scriptAttributeChanged(&e, "src");
                return Value::undefined();
            }));
        auto imageOf = [this](DOMElement& e) { return withImage(&e); };
        accessor(img, "complete", on<DOMElement>("complete", [imageOf](DOMElement& e, const Info&) {
            NodeWrapper* w = imageOf(e);
            return Value::boolean(!w || w->imageState != NodeWrapper::ImageState::Loading);
        }));
        accessor(img, "srcset", on<DOMElement>("srcset", [](DOMElement& e, const Info&) { return str(e.getAttribute("srcset")); }),
            on<DOMElement>("srcset", [this](DOMElement& e, const Info& info) {
                e.setAttribute("srcset", info.argument(0).toString());
                scriptAttributeChanged(&e, "srcset");
                return Value::undefined();
            }));
        accessor(img, "currentSrc", on<DOMElement>("currentSrc", [this](DOMElement& e, const Info&) {
            const std::string shown = selectImageSource(&e);
            if (shown.empty()) return str("");
            const PageUrl url = PageUrl::resolve(documentUrl(), shown);
            return str(url.valid ? url.href() : shown);
        }));
        accessor(img, "naturalWidth", on<DOMElement>("naturalWidth", [imageOf](DOMElement& e, const Info&) {
            NodeWrapper* w = imageOf(e);
            return Value::number(w ? w->naturalWidth : 0);
        }));
        accessor(img, "naturalHeight", on<DOMElement>("naturalHeight", [imageOf](DOMElement& e, const Info&) {
            NodeWrapper* w = imageOf(e);
            return Value::number(w ? w->naturalHeight : 0);
        }));
        for (const char* dim : {"width", "height"}) {
            const std::string name = dim;
            const bool isWidth = name == "width";
            accessor(img, dim,
                on<DOMElement>(dim, [this, imageOf, name, isWidth](DOMElement& e, const Info&) {
                    // Its size on the page while it is shown (its content box)
                    if (geometry_ && isConnectedTo(&e, document_)) {
                        const ElementGeometry g = geometryOf(&e);
                        if (g.hasBox && !g.rects.empty()) {
                            const GeometryRect& r = g.layoutRects.empty() ? g.rects[0] : g.layoutRects[0];
                            const double size = isWidth ? r.width - g.borderLeft - g.borderRight : r.height - g.borderTop - g.borderBottom;
                            if (size > 0) return Value::number(roundPx(size));
                        }
                    }
                    if (e.hasAttribute(name)) {
                        const std::string v = e.getAttribute(name);
                        char* end = nullptr;
                        long n = std::strtol(v.c_str(), &end, 10);
                        if (end != v.c_str() && n >= 0) return Value::number(static_cast<double>(n));
                    }
                    NodeWrapper* w = imageOf(e);
                    return Value::number(w ? (isWidth ? w->naturalWidth : w->naturalHeight) : 0);
                }),
                on<DOMElement>(dim, [name](DOMElement& e, const Info& info) {
                    e.setAttribute(name, std::to_string(unsignedLong(info.argument(0))));
                    return Value::undefined();
                }));
        }
    }
    // An image from the page's HTML is loaded for scripts once one listens
    // for it: addEventListener() asks for it, and so do these two
    for (const char* handler : {"onload", "onerror"}) {
        const std::string name = handler;
        accessor(tagInterfaces_["img"].second, handler,
            on<DOMElement>(handler, [](DOMElement&, const Info&) { return Value::null(); }),
            on<DOMElement>(handler, [this, name](DOMElement& e, const Info& info) {
                NodeWrapper* w = wrapperOf(&e);
                PropertyDescriptor own;
                own.value = info.argument(0);
                own.attributes = PropertyAttribute::Writable | PropertyAttribute::Enumerable | PropertyAttribute::Configurable;
                w->defineProperty(name, own);
                if (isFunction(own.value)) withImage(&e);
                return Value::undefined();
            }));
    }
    // new Image(width, height): an <img> element (YouTube's ytcsi beacon
    // code threw "Image is not defined")
    {
        Object* image = tagInterfaces_["img"].second;
        auto* ctor = new Function("Image", [this](const FunctionCallInfo& info) -> Value {
            if (!document_) throw JSError("TypeError", "Illegal constructor: Image");
            std::unique_ptr<DOMNode> el = document_->createElement("img");
            auto* e = static_cast<DOMElement*>(el.get());
            if (info.argumentCount() > 0 && !info.argument(0).isUndefined()) {
                e->setAttribute("width", std::to_string(unsignedLong(info.argument(0))));
            }
            if (info.argumentCount() > 1 && !info.argument(1).isUndefined()) {
                e->setAttribute("height", std::to_string(unsignedLong(info.argument(1))));
            }
            NodeWrapper* w = wrapperOf(e);
            w->owned = std::move(el);
            return Value::object(w);
        }, 0);
        ctor->set("prototype", Value::object(image));
        vm_->setGlobal("Image", Value::object(ctor));
        if (global_) defineHidden(global_, "Image", Value::object(ctor));
    }

    // The text selection: selectionStart/End/Direction, select(),
    // setSelectionRange() and setRangeText(), indexed as page strings are
    auto noSelection = [this](const char* what) {
        throwDOMException("InvalidStateError", std::string("Failed to execute '") + what +
                                                   "': The input element's type does not support selection.");
    };
    auto direction = [](const TextSelection& s) { return str(s.backward ? "backward" : "forward"); };
    for (const char* tag : {"input", "textarea"}) {
        Object* proto = tagInterfaces_[tag].second;
        accessor(proto, "selectionStart",
            on<DOMElement>("selectionStart", [](DOMElement& e, const Info&) {
                if (!supportsTextSelection(&e)) return Value::null();
                return Value::number(static_cast<double>(formControlSelection(&e).start));
            }),
            on<DOMElement>("selectionStart", [noSelection](DOMElement& e, const Info& info) {
                if (!supportsTextSelection(&e)) noSelection("selectionStart");
                TextSelection s = formControlSelection(&e);
                size_t start = unsignedLong(info.argument(0));
                setFormControlSelection(&e, start, std::max(start, s.end), s.backward);
                return Value::undefined();
            }));
        accessor(proto, "selectionEnd",
            on<DOMElement>("selectionEnd", [](DOMElement& e, const Info&) {
                if (!supportsTextSelection(&e)) return Value::null();
                return Value::number(static_cast<double>(formControlSelection(&e).end));
            }),
            on<DOMElement>("selectionEnd", [noSelection](DOMElement& e, const Info& info) {
                if (!supportsTextSelection(&e)) noSelection("selectionEnd");
                TextSelection s = formControlSelection(&e);
                size_t end = unsignedLong(info.argument(0));
                setFormControlSelection(&e, std::min(s.start, end), end, s.backward);
                return Value::undefined();
            }));
        accessor(proto, "selectionDirection",
            on<DOMElement>("selectionDirection", [direction](DOMElement& e, const Info&) {
                if (!supportsTextSelection(&e)) return Value::null();
                return direction(formControlSelection(&e));
            }),
            on<DOMElement>("selectionDirection", [noSelection](DOMElement& e, const Info& info) {
                if (!supportsTextSelection(&e)) noSelection("selectionDirection");
                TextSelection s = formControlSelection(&e);
                setFormControlSelection(&e, s.start, s.end, info.argument(0).toString() == "backward");
                return Value::undefined();
            }));
        // select() also selects an email or number field's text
        method(proto, "select", 0, on<DOMElement>("select", [](DOMElement& e, const Info&) {
            if (isTextControl(&e)) setFormControlSelection(&e, 0, formControlValue(&e).size());
            return Value::undefined();
        }));
        method(proto, "setSelectionRange", 2, on<DOMElement>("setSelectionRange", [noSelection](DOMElement& e, const Info& info) {
            if (!supportsTextSelection(&e)) noSelection("setSelectionRange");
            size_t start = unsignedLong(info.argument(0)), end = unsignedLong(info.argument(1));
            bool backward = info.argumentCount() > 2 && info.argument(2).toString() == "backward";
            setFormControlSelection(&e, std::min(start, end), end, backward);
            return Value::undefined();
        }));
        method(proto, "setRangeText", 1, on<DOMElement>("setRangeText", [this, noSelection](DOMElement& e, const Info& info) {
            if (!supportsTextSelection(&e)) noSelection("setRangeText");
            std::string replacement = argString(info, 0);
            std::string value = formControlValue(&e);
            TextSelection old = formControlSelection(&e);
            size_t start = old.start, end = old.end;
            std::string mode = "preserve";
            if (info.argumentCount() >= 3) {
                start = unsignedLong(info.argument(1));
                end = unsignedLong(info.argument(2));
                if (start > end) {
                    throwDOMException("IndexSizeError", "Failed to execute 'setRangeText': The provided start value (" +
                                                            std::to_string(start) + ") is larger than the provided end value (" +
                                                            std::to_string(end) + ").");
                }
                if (info.argumentCount() > 3 && !info.argument(3).isUndefined()) mode = info.argument(3).toString();
            }
            start = characterBoundary(value, std::min(start, value.size()));
            end = characterBoundary(value, std::min(end, value.size()));
            replaceFormControlText(&e, start, end, replacement);
            // Like a value set by script: no change event for it
            if (focusedElement() == &e) valueAtFocus_ = formControlValue(&e);
            noteStateChange(&e, "value");
            size_t newEnd = start + replacement.size();
            if (mode == "select") {
                setFormControlSelection(&e, start, newEnd);
            } else if (mode == "start") {
                setFormControlSelection(&e, start, start);
            } else if (mode == "end") {
                setFormControlSelection(&e, newEnd, newEnd);
            } else {
                // preserve: offsets after the range shift with it, ones inside it
                // go to its edges
                long delta = static_cast<long>(replacement.size()) - static_cast<long>(end - start);
                auto keep = [&](size_t offset, size_t inside) {
                    if (offset > end) return static_cast<size_t>(static_cast<long>(offset) + delta);
                    return offset > start ? inside : offset;
                };
                setFormControlSelection(&e, keep(old.start, start), keep(old.end, newEnd), old.backward);
            }
            return Value::undefined();
        }));
    }
}

// ----------------------------------------------------------------------------
// Event, CustomEvent, UIEvent, MouseEvent, KeyboardEvent, ...
// ----------------------------------------------------------------------------

void DOMBindings::installEvents() {
    eventProto_ = makeInterface("Event", nullptr);
    Object* p = eventProto_;
    const std::pair<const char*, double> kPhases[] = {{"NONE", 0}, {"CAPTURING_PHASE", 1}, {"AT_TARGET", 2}, {"BUBBLING_PHASE", 3}};
    for (const auto& [name, value] : kPhases) constant(p, name, value);

    accessor(p, "type", [](const FunctionCallInfo& info) -> Value { return str(thisEvent(info, "type")->type); });
    accessor(p, "target", [](const FunctionCallInfo& info) -> Value { return thisEvent(info, "target")->target; });
    accessor(p, "srcElement", [](const FunctionCallInfo& info) -> Value { return thisEvent(info, "srcElement")->target; });
    accessor(p, "currentTarget", [](const FunctionCallInfo& info) -> Value {
        return thisEvent(info, "currentTarget")->currentTarget;
    });
    accessor(p, "eventPhase", [](const FunctionCallInfo& info) -> Value {
        return Value::number(thisEvent(info, "eventPhase")->phase);
    });
    accessor(p, "bubbles", [](const FunctionCallInfo& info) -> Value { return Value::boolean(thisEvent(info, "bubbles")->bubbles); });
    accessor(p, "cancelable", [](const FunctionCallInfo& info) -> Value {
        return Value::boolean(thisEvent(info, "cancelable")->cancelable);
    });
    accessor(p, "composed", [](const FunctionCallInfo& info) -> Value { return Value::boolean(thisEvent(info, "composed")->composed); });
    accessor(p, "isTrusted", [](const FunctionCallInfo& info) -> Value { return Value::boolean(thisEvent(info, "isTrusted")->trusted); });
    accessor(p, "timeStamp", [](const FunctionCallInfo& info) -> Value { return Value::number(thisEvent(info, "timeStamp")->timeStamp); });
    accessor(p, "defaultPrevented", [](const FunctionCallInfo& info) -> Value {
        return Value::boolean(thisEvent(info, "defaultPrevented")->canceled);
    });
    accessor(p, "returnValue", [](const FunctionCallInfo& info) -> Value {
        return Value::boolean(!thisEvent(info, "returnValue")->canceled);
    }, [](const FunctionCallInfo& info) -> Value {
        EventObject* e = thisEvent(info, "returnValue");
        if (!info.argument(0).toBoolean() && e->cancelable && !e->inPassiveListener) e->canceled = true;
        return Value::undefined();
    });
    accessor(p, "cancelBubble", [](const FunctionCallInfo& info) -> Value {
        return Value::boolean(thisEvent(info, "cancelBubble")->stopped);
    }, [](const FunctionCallInfo& info) -> Value {
        if (info.argument(0).toBoolean()) thisEvent(info, "cancelBubble")->stopped = true;
        return Value::undefined();
    });
    method(p, "preventDefault", 0, [](const FunctionCallInfo& info) -> Value {
        EventObject* e = thisEvent(info, "preventDefault");
        if (e->cancelable && !e->inPassiveListener) e->canceled = true;
        return Value::undefined();
    });
    method(p, "stopPropagation", 0, [](const FunctionCallInfo& info) -> Value {
        thisEvent(info, "stopPropagation")->stopped = true;
        return Value::undefined();
    });
    method(p, "stopImmediatePropagation", 0, [](const FunctionCallInfo& info) -> Value {
        EventObject* e = thisEvent(info, "stopImmediatePropagation");
        e->stopped = e->stoppedImmediately = true;
        return Value::undefined();
    });
    method(p, "composedPath", 0, [this](const FunctionCallInfo& info) -> Value {
        EventObject* e = thisEvent(info, "composedPath");
        auto* list = Zepra::Runtime::collectable(new Array());
        GCRoot<Object> rootedList(list);
        // Who asks: what is in a closed shadow tree is there only for listeners in it
        auto* asking = e->currentTarget.isObject() ? dynamic_cast<NodeWrapper*>(e->currentTarget.asObject()) : nullptr;
        const DOMNode* viewer = asking ? asking->node : nullptr;
        for (size_t i = 0; i < e->path.size(); i++) {
            auto* w = dynamic_cast<NodeWrapper*>(e->path[i]);
            if (!w || !w->node || !closedTreeHides(w->node, viewer)) list->push(shown(e->path[i]));
            // The path holds only nodes that can have listeners: the others
            // up to the next of them (or the end) belong in the answer
            if (!w || !w->node) continue;
            auto* next = i + 1 < e->path.size() ? dynamic_cast<NodeWrapper*>(e->path[i + 1]) : nullptr;
            std::vector<DOMNode*> between;
            DOMNode* n = eventParentOf(w->node, e->pathComposed);
            for (; n && !(next && n == next->node); n = eventParentOf(n, e->pathComposed)) between.push_back(n);
            if (next && !n) continue;   // a listener moved the nodes
            for (DOMNode* node : between) {
                if (!closedTreeHides(node, viewer)) list->push(wrap(node));
            }
        }
        return Value::object(list);
    });
    method(p, "initEvent", 3, [](const FunctionCallInfo& info) -> Value {
        EventObject* e = thisEvent(info, "initEvent");
        if (e->dispatching) return Value::undefined();
        e->type = argString(info, 0);
        e->bubbles = info.argument(1).toBoolean();
        e->cancelable = info.argument(2).toBoolean();
        e->canceled = e->stopped = e->stoppedImmediately = false;
        return Value::undefined();
    });

    // Constructors: new Event(type, { bubbles, cancelable, composed });
    // the subclasses copy the other init members (detail, clientX, key, ...)
    auto eventInterface = [this](const std::string& name, Object* parent) {
        Object* proto = parent == nullptr ? eventProto_ : makeInterface(name, parent);
        auto* ctor = new Function(name, [this, name, proto](const FunctionCallInfo& info) -> Value {
            if (info.argumentCount() == 0) {
                throw JSError("TypeError", "Failed to construct '" + name + "': 1 argument required, but only 0 present.");
            }
            return Value::object(newEvent(proto, argString(info, 0), info.argument(1)));
        }, 1);
        ctor->set("prototype", Value::object(proto));
        defineHidden(proto, "constructor", Value::object(ctor));
        vm_->setGlobal(name, Value::object(ctor));
        defineHidden(global_, name, Value::object(ctor));
        return proto;
    };
    eventInterface("Event", nullptr);
    Object* custom = eventInterface("CustomEvent", eventProto_);
    method(custom, "initCustomEvent", 4, [](const FunctionCallInfo& info) -> Value {
        EventObject* e = thisEvent(info, "initCustomEvent");
        e->type = argString(info, 0);
        e->bubbles = info.argument(1).toBoolean();
        e->cancelable = info.argument(2).toBoolean();
        e->set("detail", info.argument(3));
        return Value::undefined();
    });
    Object* ui = eventInterface("UIEvent", eventProto_);
    uiEventProto_ = ui;
    mouseEventProto_ = eventInterface("MouseEvent", ui);
    // offsetX and offsetY: the position from the target's padding edge (CSSOM
    // View §8), worked out when a script asks. In an SVG image it is from the
    // outermost <svg>.
    for (const bool horizontal : {true, false}) {
        accessor(mouseEventProto_, horizontal ? "offsetX" : "offsetY", [this, horizontal](const FunctionCallInfo& info) -> Value {
            EventObject* e = thisEvent(info, horizontal ? "offsetX" : "offsetY");
            const double client = e->get(horizontal ? "clientX" : "clientY").toNumber();
            DOMElement* target = e->target.isObject() ? asElement(nodeOf(e->target.asObject())) : nullptr;
            if (!target) return e->get(horizontal ? "pageX" : "pageY");
            ElementGeometry g = geometryOf(outermostSvg(target));
            if (!g.hasBox || g.rects.empty()) return Value::number(client);
            const GeometryRect& r = g.rects[0];
            // (a transform that turns the box is followed by its bounds only)
            const double size = horizontal ? g.boxWidth : g.boxHeight, drawn = horizontal ? r.width : r.height;
            const double scale = size > 0 && drawn > 0 ? drawn / size : 1;
            return Value::number((client - (horizontal ? r.x : r.y)) / scale - (horizontal ? g.borderLeft : g.borderTop));
        });
    }
    Object* pointer = eventInterface("PointerEvent", mouseEventProto_);
    pointerEventProto_ = pointer;
    method(pointer, "getCoalescedEvents", 0, [](const FunctionCallInfo&) -> Value {
        return Value::object(Zepra::Runtime::collectable(new Array()));
    });
    method(pointer, "getPredictedEvents", 0, [](const FunctionCallInfo&) -> Value {
        return Value::object(Zepra::Runtime::collectable(new Array()));
    });
    wheelEventProto_ = eventInterface("WheelEvent", mouseEventProto_);
    {
        const std::pair<const char*, double> kDeltaModes[] = {{"DOM_DELTA_PIXEL", 0}, {"DOM_DELTA_LINE", 1}, {"DOM_DELTA_PAGE", 2}};
        for (const auto& [name, value] : kDeltaModes) {
            constant(wheelEventProto_, name, value);
            if (Value ctor = vm_->getGlobal("WheelEvent"); ctor.isObject()) constant(ctor.asObject(), name, value);
        }
    }
    dragEventProto_ = eventInterface("DragEvent", mouseEventProto_);
    keyboardEventProto_ = eventInterface("KeyboardEvent", ui);
    focusEventProto_ = eventInterface("FocusEvent", ui);
    inputEventProto_ = eventInterface("InputEvent", ui);
    eventInterface("CompositionEvent", ui);
    touchEventProto_ = eventInterface("TouchEvent", ui);
    // new Touch({identifier, target, clientX, ...}) (Touch Events §5.1)
    {
        Object* proto = keep(new Object());
        auto* ctor = new Function("Touch", [proto](const FunctionCallInfo& info) -> Value {
            const Value init = info.argument(0);
            if (!init.isObject() || init.asObject()->get("identifier").isUndefined() || !init.asObject()->get("target").isObject()) {
                throw JSError("TypeError", "Failed to construct 'Touch': The provided value is not of type 'TouchInit'.");
            }
            auto* touch = new Object();
            touch->setPrototype(proto);
            for (const char* k : {"identifier", "clientX", "clientY", "screenX", "screenY", "pageX", "pageY", "radiusX", "radiusY",
                                  "rotationAngle", "force"}) {
                const Value v = init.asObject()->get(k);
                touch->set(k, Value::number(v.isUndefined() ? 0 : v.toNumber()));
            }
            touch->set("target", init.asObject()->get("target"));
            return Value::object(touch);
        }, 1);
        ctor->set("prototype", Value::object(proto));
        defineHidden(proto, "constructor", Value::object(ctor));
        vm_->setGlobal("Touch", Value::object(ctor));
        defineHidden(global_, "Touch", Value::object(ctor));
    }
    eventInterface("ProgressEvent", eventProto_);
    errorEventProto_ = eventInterface("ErrorEvent", eventProto_);
    promiseRejectionEventProto_ = eventInterface("PromiseRejectionEvent", eventProto_);
    eventInterface("HashChangeEvent", eventProto_);
    eventInterface("PopStateEvent", eventProto_);
    messageEventProto_ = eventInterface("MessageEvent", eventProto_);
    eventInterface("AnimationEvent", eventProto_);
    eventInterface("TransitionEvent", eventProto_);
    submitEventProto_ = eventInterface("SubmitEvent", eventProto_);
    (void)pointer;

    const std::pair<const char*, double> kLocations[] = {{"DOM_KEY_LOCATION_STANDARD", 0}, {"DOM_KEY_LOCATION_LEFT", 1},
                                                         {"DOM_KEY_LOCATION_RIGHT", 2}, {"DOM_KEY_LOCATION_NUMPAD", 3}};
    for (const auto& [name, value] : kLocations) {
        constant(keyboardEventProto_, name, value);
        if (Value ctor = vm_->getGlobal("KeyboardEvent"); ctor.isObject()) constant(ctor.asObject(), name, value);
    }
    // getModifierState("Shift") reads the event's shiftKey, ...
    auto getModifierState = [this](const FunctionCallInfo& info) -> Value {
        thisEvent(info, "getModifierState");
        static const std::pair<const char*, const char*> kModifiers[] = {
            {"Alt", "altKey"}, {"Control", "ctrlKey"}, {"Shift", "shiftKey"}, {"Meta", "metaKey"}};
        std::string key = argString(info, 0);
        for (const auto& [name, member] : kModifiers) {
            if (key == name) return Value::boolean(vm_->getMember(info.thisValue(), member).toBoolean());
        }
        return Value::boolean(false);
    };
    method(keyboardEventProto_, "getModifierState", 1, getModifierState);
    method(mouseEventProto_, "getModifierState", 1, getModifierState);
}

EventObject* DOMBindings::newEvent(Object* proto, const std::string& type, const Value& init) {
    // Native code holds the event only while it dispatches it, which is no
    // task boundary
    auto* e = Zepra::Runtime::collectable(new EventObject());
    e->setPrototype(proto);
    e->type = type;
    e->timeStamp = nowMs() - timeOriginMs_;
    // Defaults of the subclass members a page may read
    if (proto != eventProto_) {
        e->set("detail", proto == mouseEventProto_ || proto == dragEventProto_ ? Value::number(0) : Value::null());
    }
    // MouseEvent and the interfaces on top of it (UI Events §5.3, Pointer
    // Events 3 §4, UI Events §5.4): every member has a value, whatever the
    // init dictionary leaves out
    const bool mouseFamily = proto == mouseEventProto_ || proto == dragEventProto_ || proto == pointerEventProto_ ||
                             proto == wheelEventProto_;
    if (mouseFamily) {
        for (const char* k : {"clientX", "clientY", "screenX", "screenY", "pageX", "pageY", "x", "y", "movementX", "movementY", "button", "buttons", "detail"}) {
            e->set(k, Value::number(0));
        }
        for (const char* k : {"altKey", "ctrlKey", "shiftKey", "metaKey"}) e->set(k, Value::boolean(false));
        e->set("relatedTarget", Value::null());
    }
    if (proto == uiEventProto_ || proto->prototype() == uiEventProto_ || mouseFamily) e->set("view", Value::null());
    if (proto == pointerEventProto_) {
        for (const char* k : {"pointerId", "pressure", "tangentialPressure", "tiltX", "tiltY", "twist"}) e->set(k, Value::number(0));
        for (const char* k : {"width", "height"}) e->set(k, Value::number(1));
        e->set("pointerType", str(""));
        e->set("isPrimary", Value::boolean(false));
    } else if (proto == wheelEventProto_) {
        for (const char* k : {"deltaX", "deltaY", "deltaZ", "deltaMode"}) e->set(k, Value::number(0));
    }
    if (proto == touchEventProto_) {
        for (const char* k : {"touches", "targetTouches", "changedTouches"}) e->set(k, Value::object(new Array()));
        for (const char* k : {"altKey", "ctrlKey", "shiftKey", "metaKey"}) e->set(k, Value::boolean(false));
        e->set("detail", Value::number(0));
    }
    if (proto == dragEventProto_) {
        const Value given = init.isObject() ? vm_->getMember(init, "dataTransfer") : Value::undefined();
        e->set("dataTransfer", given.isObject() ? given : Value::null());
    }
    if (proto == keyboardEventProto_) {
        for (const char* k : {"key", "code"}) e->set(k, str(""));
        for (const char* k : {"keyCode", "which", "charCode", "location"}) e->set(k, Value::number(0));
        for (const char* k : {"repeat", "isComposing", "altKey", "ctrlKey", "shiftKey", "metaKey"}) e->set(k, Value::boolean(false));
        e->set("detail", Value::number(0));
    } else if (proto == inputEventProto_) {
        e->set("data", Value::null());
        e->set("inputType", str(""));
        e->set("isComposing", Value::boolean(false));
        e->set("detail", Value::number(0));
    } else if (proto == focusEventProto_) {
        e->set("relatedTarget", Value::null());
        e->set("detail", Value::number(0));
    } else if (proto == submitEventProto_) {
        e->set("submitter", Value::null());
    } else if (proto == errorEventProto_) {
        for (const char* k : {"message", "filename"}) e->set(k, str(""));
        for (const char* k : {"lineno", "colno"}) e->set(k, Value::number(0));
        e->set("error", Value::undefined());
    } else if (proto == promiseRejectionEventProto_) {
        e->set("promise", Value::undefined());
        e->set("reason", Value::undefined());
    }
    if (init.isObject()) {
        Object* o = init.asObject();
        for (const std::string& key : o->getOwnPropertyNames()) {
            Value v = vm_->getMember(init, key);
            if (key == "bubbles") e->bubbles = v.toBoolean();
            else if (key == "cancelable") e->cancelable = v.toBoolean();
            else if (key == "composed") e->composed = v.toBoolean();
            else if (mouseFamily && (key == "offsetX" || key == "offsetY")) continue;  // no member of the dictionary
            else if (proto != eventProto_) e->set(key, v);
        }
        // x, y, pageX and pageY follow the client position an init gives
        if (mouseFamily) {
            double sx = geometry_ ? geometry_->scrollX() : 0, sy = geometry_ ? geometry_->scrollY() : 0;
            const double cx = e->get("clientX").toNumber(), cy = e->get("clientY").toNumber();
            if (!o->hasOwnProperty("x")) e->set("x", Value::number(cx));
            if (!o->hasOwnProperty("y")) e->set("y", Value::number(cy));
            if (!o->hasOwnProperty("pageX")) e->set("pageX", Value::number(cx + sx));
            if (!o->hasOwnProperty("pageY")) e->set("pageY", Value::number(cy + sy));
        }
    }
    return e;
}

// ----------------------------------------------------------------------------
// CSSStyleDeclaration and getComputedStyle()
// ----------------------------------------------------------------------------

void DOMBindings::installComputedStyle() {
    // The interface of element.style and of computed styles
    styleDeclarationProto_ = makeInterface("CSSStyleDeclaration", nullptr);

    Object* methods = keep(new Object());
    method(methods, "getPropertyValue", 1, [](const FunctionCallInfo& info) -> Value {
        ComputedStyleObject* s = thisComputedStyle(info, "getPropertyValue");
        std::string name = argString(info, 0);
        return str(s->value(name.rfind("--", 0) == 0 ? name : lower(name)));
    });
    method(methods, "getPropertyPriority", 1, [](const FunctionCallInfo& info) -> Value {
        thisComputedStyle(info, "getPropertyPriority");
        return str("");
    });
    method(methods, "item", 1, [](const FunctionCallInfo& info) -> Value {
        auto v = thisComputedStyle(info, "item")->values();
        double i = info.argument(0).toNumber();
        return str(i >= 0 && i < static_cast<double>(v.size()) ? v[static_cast<size_t>(i)].first : "");
    });
    auto readOnly = [this](const char* name) {
        return [this, name](const FunctionCallInfo& info) -> Value {
            thisComputedStyle(info, name);
            throwComputedReadOnly(vm_, std::string("Failed to execute '") + name + "'", argString(info, 0));
        };
    };
    method(methods, "setProperty", 2, readOnly("setProperty"));
    method(methods, "removeProperty", 1, readOnly("removeProperty"));
    method(methods, "toString", 0, [](const FunctionCallInfo&) -> Value { return str("[object CSSStyleDeclaration]"); });

    // getComputedStyle(element[, pseudoElement]), on the window and bare
    auto* fn = new Function("getComputedStyle", [this, methods](const FunctionCallInfo& info) -> Value {
        Value target = info.argument(0);
        auto* w = target.isObject() ? dynamic_cast<NodeWrapper*>(target.asObject()) : nullptr;
        if (!w || !asElement(w->node)) {
            throw JSError("TypeError", "Failed to execute 'getComputedStyle' on 'Window': parameter 1 is not of type 'Element'.");
        }
        // The second argument (CSSOM 9.1): one not starting with a colon
        // means the element itself; "::name" (or the legacy ":before",
        // ":after", ":first-line", ":first-letter") a pseudo-element; any
        // other value an empty, read-only declaration (as Chrome gives)
        std::string pseudo;
        Value pseudoArg = info.argument(1);
        if (!pseudoArg.isNullOrUndefined()) {
            std::string text = pseudoArg.toString();
            if (!text.empty() && text[0] == ':') {
                bool doubleColon = text.size() > 1 && text[1] == ':';
                std::string name = text.substr(doubleColon ? 2 : 1);
                for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                static const std::unordered_set<std::string> kNames = {
                    "before", "after", "marker", "first-line", "first-letter", "placeholder", "selection"};
                bool legacy = name == "before" || name == "after" || name == "first-line" || name == "first-letter";
                pseudo = (kNames.count(name) && (doubleColon || legacy)) ? name : ComputedStyleObject::kInvalidPseudo;
            }
        }
        auto* style = Zepra::Runtime::collectable(new ComputedStyleObject(vm_, this, w, pseudo, methods));
        style->setPrototype(styleDeclarationProto_);
        return Value::object(style);
    }, 1);
    global_->set("getComputedStyle", Value::object(fn));
    vm_->setGlobal("getComputedStyle", Value::object(fn));

    // __zepraSetAnimatedStyle(element, cssText): what the element's script
    // animations (web_animations.cpp) apply now; "" when none. Engine-
    // internal, so a bare global and not a window property.
    auto* animated = new Function("__zepraSetAnimatedStyle", [](const FunctionCallInfo& info) -> Value {
        Value target = info.argument(0);
        auto* w = target.isObject() ? dynamic_cast<NodeWrapper*>(target.asObject()) : nullptr;
        DOMElement* element = w ? asElement(w->node) : nullptr;
        if (!element) throw JSError("TypeError", "__zepraSetAnimatedStyle: parameter 1 is not of type 'Element'.");
        Value text = info.argument(1);
        std::string css = text.isNullOrUndefined() ? std::string() : text.toString();
        // An animation of opacity or transforms only repaints the element
        bool paintOnly = false;
        if (css != element->animationStyle()) {
            CSSParser parser;
            auto before = parser.parseInlineStyle(element->animationStyle());
            auto after = parser.parseInlineStyle(css);
            paintOnly = before && after && differsInPaintOnly(*before, *after);
        }
        element->setAnimationStyle(css, paintOnly);
        return Value::undefined();
    }, 2);
    vm_->setGlobal("__zepraSetAnimatedStyle", Value::object(animated));

    // __zepraCssAnimations(what, ...): the CSS animations and transitions
    // behind CSSAnimation and CSSTransition objects (web_animations.cpp).
    //   ('list', node, subtree) -> [[id, element, transition, name, duration, delay, iterations, direction, fill,
    //                                easing, [[offset, easing, property, value, ...], ...]], ...]
    //   ('read', id) -> [currentTime, rate, paused, ended], or whether one that is gone finished
    //   ('play'|'pause'|'cancel'|'finish'|'seek'|'rate', id, value)
    auto* cssAnimations = new Function("__zepraCssAnimations", [this](const FunctionCallInfo& info) -> Value {
        const std::string what = argString(info, 0);
        const bool list = what == "list";
        auto* found = list ? Zepra::Runtime::collectable(new Array()) : nullptr;
        const Value result = list ? Value::object(found) : Value::boolean(false);
        if (!cssAnimations_ || !document_) return result;
        // A style change the script just made starts or ends some
        if (list && geometry_ && document_->documentElement()) geometry_->elementGeometry(document_->documentElement(), false);
        if (cssAnimations_->document() != document_) return result;
        const double now = cssAnimationsClock_ ? cssAnimationsClock_() : 0;
        if (list) {
            const DOMNode* root = info.argument(1).isObject() ? nodeOf(info.argument(1).asObject()) : nullptr;
            for (const CSSAnimationInfo& a : cssAnimations_->animations(root, info.argument(2).toBoolean(), now)) {
                auto* entry = Zepra::Runtime::collectable(new Array());
                found->push(Value::object(entry));
                entry->push(Value::number(static_cast<double>(a.id)));
                entry->push(wrap(a.element));
                entry->push(Value::boolean(a.transition));
                entry->push(str(a.name));
                entry->push(Value::number(a.durationMs));
                entry->push(Value::number(a.delayMs));
                entry->push(Value::number(a.iterations));
                entry->push(str(a.direction));
                entry->push(str(a.fill));
                entry->push(str(a.easing));
                auto* frames = Zepra::Runtime::collectable(new Array());
                entry->push(Value::object(frames));
                for (const auto& k : a.keyframes) {
                    auto* frame = Zepra::Runtime::collectable(new Array());
                    frames->push(Value::object(frame));
                    frame->push(Value::number(k.offset));
                    frame->push(str(k.easing));
                    for (const auto& [property, value] : k.values) {
                        frame->push(str(property));
                        frame->push(str(value));
                    }
                }
            }
            return result;
        }
        const auto id = static_cast<uint64_t>(std::max(0.0, finiteOrZero(info.argument(1).toNumber())));
        if (what == "read") {
            CSSAnimationInfo a;
            if (!cssAnimations_->read(id, now, a)) return Value::boolean(cssAnimations_->finished(id));
            auto* state = Zepra::Runtime::collectable(new Array());
            const Value kept = Value::object(state);
            state->push(Value::number(a.currentMs));
            state->push(Value::number(a.rate));
            state->push(Value::boolean(a.paused));
            state->push(Value::boolean(a.ended));
            return kept;
        }
        using Control = CSSAnimationController::Control;
        static const std::map<std::string, Control> controls = {
            {"play", Control::Play}, {"pause", Control::Pause}, {"cancel", Control::Cancel},
            {"finish", Control::Finish}, {"seek", Control::Seek}, {"rate", Control::Rate}};
        if (auto it = controls.find(what); it != controls.end()) {
            cssAnimations_->control(id, it->second, finiteOrZero(info.argument(2).toNumber()), now);
        }
        return Value::undefined();
    }, 2);
    vm_->setGlobal("__zepraCssAnimations", Value::object(cssAnimations));
}

// ----------------------------------------------------------------------------
// window.matchMedia(), MediaQueryList, MediaQueryListEvent
// ----------------------------------------------------------------------------

void DOMBindings::installMediaQueries() {
    Object* proto = makeInterface("MediaQueryList", eventTargetProto_);
    mediaQueryListEventProto_ = makeInterface("MediaQueryListEvent", eventProto_);
    auto thisList = [](const FunctionCallInfo& info, const char* what) -> MediaQueryListObject* {
        Value t = info.thisValue();
        auto* list = t.isObject() ? dynamic_cast<MediaQueryListObject*>(t.asObject()) : nullptr;
        if (!list) throw JSError("TypeError", std::string("Illegal invocation: ") + what);
        return list;
    };
    accessor(proto, "media", [thisList](const FunctionCallInfo& info) -> Value {
        return str(thisList(info, "media")->list->mediaText());
    });
    // (another frame's script may ask: the viewport is this page's)
    accessor(proto, "matches", [this, thisList](const FunctionCallInfo& info) -> Value {
        MediaQueryListObject* list = thisList(info, "matches");
        bool matches = list->reportedMatches;
        inPage([&] { matches = list->list->matches(); });
        return Value::boolean(matches);
    });
    // The legacy addListener/removeListener: addEventListener('change', ...)
    auto forward = [this, thisList](const char* legacy, const char* method) {
        return [this, thisList, legacy, method](const FunctionCallInfo& info) -> Value {
            MediaQueryListObject* list = thisList(info, legacy);
            Value callback = info.argument(0);
            if (!callback.isObject()) return Value::undefined();
            Value fn = vm_->getMember(Value::object(list), method);
            if (isFunction(fn)) {
                vm_->call(static_cast<Function*>(fn.asObject()), Value::object(list), {str("change"), callback});
            }
            return Value::undefined();
        };
    };
    accessor(proto, "onchange",
        [thisList](const FunctionCallInfo& info) -> Value { return thisList(info, "onchange")->onchange; },
        [thisList](const FunctionCallInfo& info) -> Value {
            Value v = info.argument(0);
            auto* list = thisList(info, "onchange");
            list->onchange = isFunction(v) ? v : Value::null();
            list->gcWrite(list->onchange);
            return Value::undefined();
        });
    method(proto, "addListener", 1, forward("addListener", "addEventListener"));
    method(proto, "removeListener", 1, forward("removeListener", "removeEventListener"));
    auto* fn = new Function("matchMedia", [this, proto](const FunctionCallInfo& info) -> Value {
        if (info.argumentCount() < 1) {
            throw JSError("TypeError", "Failed to execute 'matchMedia' on 'Window': 1 argument required, but only 0 present.");
        }
        auto* list = new MediaQueryListObject();
        list->setPrototype(proto);
        list->list = MediaQueryList::parse(info.argument(0).toString());
        inPage([&] { list->reportedMatches = list->list->matches(); });
        mediaQueryLists_.push_back(list);
        holdsWeakly(list);
        return Value::object(list);
    }, 1);
    global_->set("matchMedia", Value::object(fn));
    vm_->setGlobal("matchMedia", Value::object(fn));
}

void DOMBindings::evaluateMediaQueries() {
    // Results first, then events: a listener that changes the viewport does
    // not change what the others are told in this round
    std::vector<MediaQueryListObject*> changed;
    for (Object* o : mediaQueryLists_) {
        auto* list = static_cast<MediaQueryListObject*>(o);
        bool now = list->list->matches();
        if (now != list->reportedMatches) {
            list->reportedMatches = now;
            changed.push_back(list);
        }
    }
    for (MediaQueryListObject* list : changed) {
        EventObject* e = newEvent(mediaQueryListEventProto_, "change", Value::undefined());
        e->trusted = true;
        // Read-only like the interface's attributes
        PropertyDescriptor media, matches;
        media.value = str(list->list->mediaText());
        matches.value = Value::boolean(list->reportedMatches);
        media.attributes = matches.attributes = PropertyAttribute::Enumerable | PropertyAttribute::Configurable;
        e->defineProperty("media", media);
        e->defineProperty("matches", matches);
        dispatch(list, e);
    }
}

// width and height resolve to the used size of a rendered box (CSSOM
// §9 "resolved value"): the content box, or the border box under
// box-sizing: border-box. A non-replaced inline box, an element without a
// box (display: none, not laid out) and a page without layout keep the
// computed value.
void DOMBindings::resolveUsedSizes(DOMElement* element,
                                   std::vector<std::pair<std::string, std::string>>& values) const {
    if (!geometry_ || !element || values.empty()) return;
    auto find = [&](const char* name) -> std::string* {
        for (auto& [n, v] : values) if (n == name) return &v;
        return nullptr;
    };
    std::string* width = find("width");
    std::string* height = find("height");
    std::string* display = find("display");
    if (!width || !height || !display || *display == "none" || *display == "contents") return;
    std::string boxSizing = find("box-sizing") ? *find("box-sizing") : std::string("content-box");
    auto px = [&](const char* name) {
        std::string* v = find(name);
        if (!v || v->size() < 3 || v->compare(v->size() - 2, 2, "px") != 0) return 0.0;
        try { return std::stod(v->substr(0, v->size() - 2)); } catch (...) { return 0.0; }
    };
    // Percentages of margins and padding, and auto margins, are used values
    // too: of the containing block's width, here the parent's content box
    // (a box taken out of the flow has another one, and keeps them)
    std::string* placed = find("position");
    if (DOMElement* parent = flatTreeParentElement(element);
        parent && computedStyleSource_ && placed && *placed != "absolute" && *placed != "fixed") {
        static const char* const kBoxSides[] = {"margin-top",  "margin-right",  "margin-bottom",  "margin-left",
                                                "padding-top", "padding-right", "padding-bottom", "padding-left"};
        std::string *left = find("margin-left"), *right = find("margin-right");
        bool percent = false;
        for (const char* side : kBoxSides) {
            const std::string* v = find(side);
            percent = percent || (v && !v->empty() && v->back() == '%');
        }
        const bool autoLeft = left && *left == "auto", autoRight = right && *right == "auto";
        // (of a block in the flow: an auto margin of anything else is 0, or
        // takes the free space of a flex line)
        static const std::unordered_set<std::string> kBlocks = {"block", "flex", "grid", "table", "flow-root", "list-item"};
        const std::string* floated = find("float");
        const bool spare = (autoLeft || autoRight) && kBlocks.count(*display) && (!floated || *floated == "none");
        ElementGeometry pg;
        // (laid out first: that may restyle the page, freeing styles)
        if (percent || spare) pg = geometry_->elementGeometry(parent, false);
        const CSSComputedStyle* ps = pg.hasBox && !pg.inlineBox ? computedStyleSource_(parent) : nullptr;
        // (a grid item's percentages are of its grid area)
        if (ps && ps->display != DisplayValue::Grid && ps->display != DisplayValue::InlineGrid && ps->paddingLeft.unit == CSSLength::Unit::Px && ps->paddingRight.unit == CSSLength::Unit::Px) {
            const double around = pg.boxWidth - pg.borderLeft - pg.borderRight - ps->paddingLeft.value - ps->paddingRight.value;
            for (const char* side : kBoxSides) {
                std::string* v = find(side);
                if (v && !v->empty() && v->back() == '%')
                    *v = computedNumberText((float)(std::strtod(v->c_str(), nullptr) / 100 * around)) + "px";
            }
            if (spare && ps->display == DisplayValue::Block) {
                const ElementGeometry own = geometry_->elementGeometry(element, false);
                if (own.hasBox && !own.inlineBox) {
                    // (px() of an auto margin is 0)
                    const double free = std::max(0.0, around - own.boxWidth - px("margin-left") - px("margin-right"));
                    const std::string share = computedNumberText((float)(autoLeft && autoRight ? free / 2 : free)) + "px";
                    if (autoLeft) *left = share;
                    if (autoRight) *right = share;
                }
            }
        }
    }
    const double padding[4] = {px("padding-top"), px("padding-right"), px("padding-bottom"), px("padding-left")};
    static const std::unordered_set<std::string> kReplaced = {
        "img", "video", "canvas", "iframe", "embed", "object", "input", "textarea", "select", "button", "svg",
    };
    const bool replaced = kReplaced.count(lower(element->tagName())) > 0;
    ElementGeometry g = geometry_->elementGeometry(element, false);
    if (!g.hasBox || g.rects.empty() || (g.inlineBox && !replaced)) return;
    if (g.gridTracks && (*display == "grid" || *display == "inline-grid")) {
        auto list = [&](const char* name, const GridTracks::Axis& axis) {
            std::string text;
            auto add = [&](const std::string& part) { text += (text.empty() ? "" : " ") + part; };
            for (size_t i = 0; i <= axis.sizes.size(); i++) {
                if (i < axis.names.size() && !axis.names[i].empty()) {
                    std::string names;
                    for (const std::string& n : axis.names[i]) names += (names.empty() ? "" : " ") + n;
                    add("[" + names + "]");
                }
                if (i < axis.sizes.size()) add(computedNumberText(axis.sizes[i]) + "px");
            }
            if (text.empty()) text = "none";
            if (std::string* v = find(name)) *v = text;
            else values.push_back({name, text});
        };
        list("grid-template-columns", g.gridTracks->columns);
        list("grid-template-rows", g.gridTracks->rows);
    }
    double w = g.rects[0].width, h = g.rects[0].height;
    if (boxSizing != "border-box") {
        w -= g.borderLeft + g.borderRight + padding[1] + padding[3];
        h -= g.borderTop + g.borderBottom + padding[0] + padding[2];
    }
    // The origins are points of the border box, in px (CSS Transforms 1 §11)
    for (const char* name : {"transform-origin", "perspective-origin"}) {
        std::string* origin = find(name);
        if (!origin) continue;
        float x = 0, y = 0;
        ZepraBrowser::parseTransformOrigin(*origin, (float)g.boxWidth, (float)g.boxHeight, (float)px("font-size"), x, y);
        const size_t depth = origin->find(' ', origin->find(' ') + 1);
        const std::string z = origin->find(' ') != std::string::npos && depth != std::string::npos ? origin->substr(depth) : "";
        *origin = computedNumberText(x) + "px " + computedNumberText(y) + "px" + (z == " 0px" || z == " 0" ? "" : z);
    }
    *width = computedNumberText((float)std::max(0.0, w)) + "px";
    *height = computedNumberText((float)std::max(0.0, h)) + "px";
}

// top, right, bottom and left are used values on a positioned element with a
// box (CSSOM 1 §9): how far the margin box is from the containing block's
// padding box, or how far a relatively positioned box is moved. False leaves
// the computed value (static and sticky boxes, no box).
bool DOMBindings::usedInset(DOMElement* element, const std::string& side,
                            const std::vector<std::pair<std::string, std::string>>& values, std::string& out) const {
    if (!geometry_ || !element) return false;
    auto value = [&](const std::string& name) -> std::string {
        for (const auto& [n, v] : values) if (n == name) return v;
        return "";
    };
    auto px = [](const std::string& v) { return std::strtod(v.c_str(), nullptr); };
    const std::string position = value("position"), own = value(side);
    const bool given = own != "auto" && !own.empty() && own.back() != '%';
    const bool vertical = side == "top" || side == "bottom";
    if (position == "relative") {
        if (given) return false;
        const std::string opposite = value(side == "top" ? "bottom" : side == "bottom" ? "top" : side == "left" ? "right" : "left");
        if (own == "auto" && opposite.size() > 2 && opposite.compare(opposite.size() - 2, 2, "px") == 0) {
            out = computedNumberText(static_cast<float>(0 - px(opposite))) + "px";
            return true;
        }
        if (own == "auto" && opposite == "auto") { out = "0px"; return true; }
        return false;
    }
    if (given || (position != "absolute" && position != "fixed")) return false;
    const ElementGeometry g = geometry_->elementGeometry(element, false);
    if (!g.hasBox || g.rects.empty()) return false;
    // (all in viewport coordinates, before transforms)
    auto place = [](const ElementGeometry& e) { return e.layoutRects.empty() ? e.rects[0] : e.layoutRects[0]; };
    const GeometryRect box = place(g);
    double left = 0, top = 0, right = geometry_->viewportWidth(), bottom = geometry_->viewportHeight();
    if (position == "absolute") {
        left = -geometry_->scrollX();
        top = -geometry_->scrollY();
        right += left;
        bottom += top;
        for (DOMElement* up = flatTreeParentElement(element); up; up = flatTreeParentElement(up)) {
            const ElementGeometry u = geometry_->elementGeometry(up, false);
            if (!u.hasBox || u.rects.empty() || (u.position == 0 && u.layoutRects.empty())) continue;
            if (u.position == 0) {
                // (a transform of its own makes it the containing block)
                const CSSComputedStyle* style = computedStyleSource_ ? computedStyleSource_(up) : nullptr;
                if (!style || style->transform.empty() || style->transform == "none") continue;
            }
            const GeometryRect r = place(u);
            left = r.x + u.borderLeft - u.scrollLeft;
            top = r.y + u.borderTop - u.scrollTop;
            right = left + r.width - u.borderLeft - u.borderRight;
            bottom = top + r.height - u.borderTop - u.borderBottom;
            break;
        }
    }
    if (own.size() > 1 && own.back() == '%') {
        out = computedNumberText(static_cast<float>(px(own) / 100 * (vertical ? bottom - top : right - left))) + "px";
        return true;
    }
    const double margin = px(value("margin-" + side));
    const double distance = side == "left" ? box.x - margin - left : side == "top" ? box.y - margin - top
                          : side == "right" ? right - (box.x + box.width + margin) : bottom - (box.y + box.height + margin);
    out = computedNumberText(static_cast<float>(distance)) + "px";
    return true;
}

std::vector<std::pair<std::string, std::string>> DOMBindings::computedValues(DOMElement* element,
                                                                         const std::string& pseudo, bool everything,
                                                                         bool used) const {
    if (!element || !isConnectedTo(element, document_)) return {};
    if (!pseudo.empty()) {
        const CSSComputedStyle* style = pseudoStyleSource_ ? pseudoStyleSource_(element, pseudo) : nullptr;
        return style ? computedStyleProperties(*style, everything) : std::vector<std::pair<std::string, std::string>>{};
    }
    if (!computedStyleSource_) return {};
    const CSSComputedStyle* style = computedStyleSource_(element);
    if (!style) return {};
    auto values = computedStyleProperties(*style, everything);
    // A transform's percentages are of the element's border box: resolve
    // them against its laid-out size (no box: none apply)
    // (copied first: laying the page out may restyle it, freeing `style`)
    if (used && style->transform.find('%') != std::string::npos && geometry_) {
        const std::string transform = style->transform;
        const float fontSize = style->fontSize;
        ElementGeometry g = geometry_->elementGeometry(element, false);
        for (auto& [name, value] : values) {
            if (name == "transform")
                value = ZepraBrowser::resolvedTransformValue(transform, (float)g.boxWidth, (float)g.boxHeight, fontSize);
        }
    }
    // min-width/min-height: auto resolves to 0px, except on a flex or grid
    // item, which keeps auto (CSS Sizing 3 §5.2, as browsers report it)
    bool item = false;
    if (DOMElement* parent = flatTreeParentElement(element)) {
        if (const CSSComputedStyle* ps = computedStyleSource_(parent)) {
            DisplayValue d = ps->display;
            item = d == DisplayValue::Flex || d == DisplayValue::InlineFlex || d == DisplayValue::Grid ||
                   d == DisplayValue::InlineGrid;
        }
    }
    if (!item) {
        for (auto& [name, value] : values)
            if ((name == "min-width" || name == "min-height") && value == "auto") value = "0px";
    }
    return values;
}

// url() reads as an absolute URL (CSSOM §9); the ones of a stylesheet file
// are resolved against it when they are applied
void DOMBindings::resolveUrls(std::vector<std::pair<std::string, std::string>>& values) const {
    std::string base;
    for (auto& [name, value] : values) {
        if (value.find("url(") == std::string::npos || name.compare(0, 2, "--") == 0) continue;
        if (base.empty() && (base = documentUrl()).empty()) return;
        value = withAbsoluteUrls(value, base);
    }
}

// ============================================================================
// Shadow DOM, <template> contents and <slot>
// ============================================================================

void DOMBindings::installShadowDOM() {
    shadowRootProto_ = makeInterface("ShadowRoot", fragmentProto_);
    Object* p = shadowRootProto_;
    installHitTesting(p);
    accessor(p, "host", on<DOMShadowRoot>("host", [this](DOMShadowRoot& r, const Info&) { return wrap(r.host()); }));
    accessor(p, "mode", on<DOMShadowRoot>("mode", [](DOMShadowRoot& r, const Info&) {
        return str(r.isOpen() ? "open" : "closed");
    }));
    defineHidden(p, "delegatesFocus", Value::boolean(false));
    defineHidden(p, "slotAssignment", str("named"));
    defineHidden(p, "clonable", Value::boolean(false));
    defineHidden(p, "serializable", Value::boolean(false));
    accessor(p, "innerHTML",
        on<DOMShadowRoot>("innerHTML", [](DOMShadowRoot& r, const Info&) { return str(serializeChildNodes(&r)); }),
        on<DOMShadowRoot>("innerHTML", [this](DOMShadowRoot& r, const Info& info) {
            Value v = info.argument(0);
            auto nodes = parseFragment(v.isNull() ? "" : v.toString(), r.host());
            MutationObservers::ReplaceScope replacing(mutationObservers_.get(), &r);
            removeAllChildren(&r);
            for (auto& node : nodes) r.appendChild(std::move(node));
            return Value::undefined();
        }));
    // adoptedStyleSheets (script_context.cpp) hands the sheets' text over
    method(p, "__zepraSetAdoptedStyles", 1, on<DOMShadowRoot>("adoptedStyleSheets", [this](DOMShadowRoot& r, const Info& info) {
        DOMShadowRoot::AdoptedStyles styles;
        if (info.argument(0).isObject()) {
            Object* list = info.argument(0).asObject();
            const size_t count = std::min<size_t>(list->length(), 1 << 16);   // (a page may call this with any object)
            for (uint32_t i = 0; i < count; i++) {
                if (const Value css = list->get(i); css.isString()) styles.push_back(sharedSheetText(css.asString()->value()));
            }
        }
        if (styles == r.adoptedStyles()) return Value::undefined();   // (equal texts are one string)
        r.setAdoptedStyles(std::move(styles));
        noteSubtreeStyleChange(r.host());
        return Value::undefined();
    }));
    accessor(p, "activeElement", on<DOMShadowRoot>("activeElement", [this](DOMShadowRoot& r, const Info&) {
        // The focused element retargeted to this tree: itself or a host in it
        for (DOMNode* n = focusedElement(); n;) {
            DOMNode* root = treeRoot(n);
            if (root == &r) return wrap(n);
            DOMShadowRoot* shadow = asShadowRoot(root);
            if (!shadow) break;
            n = shadow->host();
        }
        return Value::null();
    }));

    // Element: attachShadow(), shadowRoot, assignedSlot
    Object* e = elementProto_;
    method(e, "attachShadow", 1, on<DOMElement>("attachShadow", [this](DOMElement& el, const Info& info) {
        static const std::unordered_set<std::string> kHosts = {
            "article", "aside", "blockquote", "body", "div", "footer", "h1", "h2", "h3", "h4", "h5", "h6",
            "header", "main", "nav", "p", "section", "span"};
        Value init = info.argument(0);
        std::string mode = init.isObject() ? vm_->getMember(init, "mode").toString() : "";
        if (mode != "open" && mode != "closed") {
            throw JSError("TypeError", "Failed to execute 'attachShadow' on 'Element': The provided value '" + mode +
                          "' is not a valid enum value of type ShadowRootMode.");
        }
        std::string name = lower(el.tagName());
        if (svgInterfaceOf(&el) || (!kHosts.count(name) && !isValidCustomElementName(name))) {
            throwDOMException("NotSupportedError", "Failed to execute 'attachShadow' on 'Element': This element does not support attachShadow");
        }
        if (el.shadowRoot()) {
            throwDOMException("NotSupportedError", "Failed to execute 'attachShadow' on 'Element': Shadow root cannot be created on a host which already hosts a shadow tree.");
        }
        return wrap(el.attachShadow(mode == "open"));
    }));
    accessor(e, "shadowRoot", on<DOMElement>("shadowRoot", [this](DOMElement& el, const Info&) {
        DOMShadowRoot* shadow = el.shadowRoot();
        return shadow && shadow->isOpen() ? wrap(shadow) : Value::null();
    }));
    auto assignedSlotOf = [this](DOMNode& n, const Info&) {
        // Only slots of open shadow trees are revealed
        DOMElement* slot = assignedSlot(&n);
        DOMShadowRoot* shadow = slot ? asShadowRoot(treeRoot(slot)) : nullptr;
        return shadow && shadow->isOpen() ? wrap(slot) : Value::null();
    };
    accessor(e, "assignedSlot", on<DOMNode>("assignedSlot", assignedSlotOf));
    accessor(textProto_, "assignedSlot", on<DOMNode>("assignedSlot", assignedSlotOf));

    // HTMLSlotElement
    Object* slot = tagInterfaces_["slot"].second;
    auto assigned = [this](DOMElement& s, const Info& info, bool elementsOnly) {
        Value options = info.argument(0);
        bool flatten = options.isObject() && vm_->getMember(options, "flatten").toBoolean();
        std::vector<DOMNode*> nodes = assignedNodes(&s, flatten);
        if (!flatten && !asShadowRoot(treeRoot(&s))) nodes.clear();
        if (elementsOnly) {
            nodes.erase(std::remove_if(nodes.begin(), nodes.end(), [](DOMNode* n) { return !asElement(n); }), nodes.end());
        }
        return nodeList(nodes);
    };
    method(slot, "assignedNodes", 0, on<DOMElement>("assignedNodes", [assigned](DOMElement& s, const Info& info) {
        return assigned(s, info, false);
    }));
    method(slot, "assignedElements", 0, on<DOMElement>("assignedElements", [assigned](DOMElement& s, const Info& info) {
        return assigned(s, info, true);
    }));

    // HTMLTemplateElement.content: the template's own fragment
    Object* tmpl = tagInterfaces_["template"].second;
    accessor(tmpl, "content", on<DOMElement>("content", [this](DOMElement& t, const Info&) {
        return wrap(t.templateContent());
    }));
    defineHidden(tmpl, "shadowRootMode", str(""));
}

// ============================================================================
// TreeWalker, NodeFilter (DOM §6) and document.implementation
// ============================================================================

namespace {
/// A TreeWalker: root and current node held by their wrappers (which
/// outlive their nodes and know when a node is gone)
class TreeWalkerObject final : public Object {
public:
    Object* root = nullptr;
    Object* current = nullptr;
    uint32_t whatToShow = 0xFFFFFFFF;
    Value filter = Value::null();
    bool active = false;

    // Every cell and value this object holds (the GC traces through it)
    void trace(Zepra::Runtime::Tracer& tracer) const override {
        Object::trace(tracer);
        tracer.cell(root);
        tracer.cell(current);
        tracer.value(filter);
    }
};
}  // namespace

void DOMBindings::installTraversal() {
    // Node interfaces no node here ever has, which polyfills patch
    // (ShadyDOM walks Text, Comment, CDATASection, ProcessingInstruction)
    makeInterface("CDATASection", textProto_);
    makeInterface("ProcessingInstruction", characterDataProto_);
    makeInterface("DocumentType", nodeProto_);
    makeInterface("Attr", nodeProto_);

    // NodeFilter: constants, and the callback interface's name
    auto* nodeFilter = new Object();
    nodeFilter->setPrototype(vm_->intrinsic(VM::Intrinsic::Object));
    const std::pair<const char*, double> kFilter[] = {
        {"FILTER_ACCEPT", 1}, {"FILTER_REJECT", 2}, {"FILTER_SKIP", 3}, {"SHOW_ALL", 4294967295.0},
        {"SHOW_ELEMENT", 0x1}, {"SHOW_ATTRIBUTE", 0x2}, {"SHOW_TEXT", 0x4}, {"SHOW_CDATA_SECTION", 0x8},
        {"SHOW_PROCESSING_INSTRUCTION", 0x40}, {"SHOW_COMMENT", 0x80}, {"SHOW_DOCUMENT", 0x100},
        {"SHOW_DOCUMENT_TYPE", 0x200}, {"SHOW_DOCUMENT_FRAGMENT", 0x400}};
    for (const auto& [name, value] : kFilter) constant(nodeFilter, name, value);
    vm_->setGlobal("NodeFilter", Value::object(nodeFilter));
    defineHidden(global_, "NodeFilter", Value::object(nodeFilter));

    Object* proto = makeInterface("TreeWalker", nullptr);
    auto self = [](const Info& info) {
        Value t = info.thisValue();
        auto* w = t.isObject() ? dynamic_cast<TreeWalkerObject*>(t.asObject()) : nullptr;
        if (!w) illegalInvocation("TreeWalker");
        return w;
    };
    auto nodeOfObj = [](Object* o) { return o ? DOMBindings::nodeOf(o) : nullptr; };
    // 1 accept, 2 reject, 3 skip
    auto accept = [this](TreeWalkerObject* w, DOMNode* node) -> int {
        int type = static_cast<int>(node->nodeType());
        if (!(w->whatToShow & (1u << (type - 1)))) return 3;
        if (w->filter.isNullOrUndefined()) return 1;
        if (w->active) throwDOMException("InvalidStateError", "The TreeWalker's filter is already running.");
        w->active = true;
        Value result;
        try {
            Value fn = w->filter;
            Value thisArg = Value::undefined();
            if (!isFunction(fn)) {
                thisArg = w->filter;
                fn = vm_->getMember(w->filter, "acceptNode");
            }
            if (!isFunction(fn)) throw JSError("TypeError", "NodeFilter has no acceptNode function");
            result = vm_->call(static_cast<Function*>(fn.asObject()), thisArg, {wrap(node)});
        } catch (...) {
            w->active = false;
            throw;
        }
        w->active = false;
        return static_cast<int>(result.toNumber());
    };
    auto setCurrent = [this](TreeWalkerObject* w, DOMNode* n) {
        w->current = wrap(n).asObject();
        w->gcWrite(w->current);
        return Value::object(w->current);
    };

    accessor(proto, "root", [self](const Info& info) -> Value {
        Object* r = self(info)->root;
        return r ? Value::object(r) : Value::null();
    });
    accessor(proto, "whatToShow", [self](const Info& info) -> Value { return Value::number(self(info)->whatToShow); });
    accessor(proto, "filter", [self](const Info& info) -> Value { return self(info)->filter; });
    accessor(proto, "currentNode", [self](const Info& info) -> Value {
        Object* c = self(info)->current;
        return c ? Value::object(c) : Value::null();
    }, [this, self](const Info& info) -> Value {
        TreeWalkerObject* w = self(info);
        DOMNode* n = nodeArg(info, 0, "currentNode", false);
        w->current = wrap(n).asObject();
        w->gcWrite(w->current);
        return Value::undefined();
    });
    method(proto, "parentNode", 0, [self, nodeOfObj, accept, setCurrent](const Info& info) -> Value {
        TreeWalkerObject* w = self(info);
        DOMNode* root = nodeOfObj(w->root);
        DOMNode* node = nodeOfObj(w->current);
        while (node && node != root) {
            node = node->parentNode();
            if (node && accept(w, node) == 1) return setCurrent(w, node);
        }
        return Value::null();
    });
    auto traverseChildren = [self, nodeOfObj, accept, setCurrent](const Info& info, bool first) -> Value {
        TreeWalkerObject* w = self(info);
        DOMNode* root = nodeOfObj(w->root);
        DOMNode* current = nodeOfObj(w->current);
        if (!current) return Value::null();
        DOMNode* node = first ? current->firstChild() : current->lastChild();
        while (node) {
            int result = accept(w, node);
            if (result == 1) return setCurrent(w, node);
            if (result == 3) {
                DOMNode* child = first ? node->firstChild() : node->lastChild();
                if (child) { node = child; continue; }
            }
            while (node) {
                DOMNode* sibling = first ? node->nextSibling() : node->previousSibling();
                if (sibling) { node = sibling; break; }
                DOMNode* parent = node->parentNode();
                if (!parent || parent == root || parent == current) return Value::null();
                node = parent;
            }
        }
        return Value::null();
    };
    method(proto, "firstChild", 0, [traverseChildren](const Info& info) { return traverseChildren(info, true); });
    method(proto, "lastChild", 0, [traverseChildren](const Info& info) { return traverseChildren(info, false); });
    auto traverseSiblings = [self, nodeOfObj, accept, setCurrent](const Info& info, bool next) -> Value {
        TreeWalkerObject* w = self(info);
        DOMNode* root = nodeOfObj(w->root);
        DOMNode* node = nodeOfObj(w->current);
        if (!node || node == root) return Value::null();
        for (;;) {
            DOMNode* sibling = next ? node->nextSibling() : node->previousSibling();
            while (sibling) {
                node = sibling;
                int result = accept(w, node);
                if (result == 1) return setCurrent(w, node);
                sibling = next ? node->firstChild() : node->lastChild();
                if (result == 2 || !sibling) sibling = next ? node->nextSibling() : node->previousSibling();
            }
            node = node->parentNode();
            if (!node || node == root) return Value::null();
            if (accept(w, node) == 1) return Value::null();
        }
    };
    method(proto, "nextSibling", 0, [traverseSiblings](const Info& info) { return traverseSiblings(info, true); });
    method(proto, "previousSibling", 0, [traverseSiblings](const Info& info) { return traverseSiblings(info, false); });
    method(proto, "nextNode", 0, [self, nodeOfObj, accept, setCurrent](const Info& info) -> Value {
        TreeWalkerObject* w = self(info);
        DOMNode* root = nodeOfObj(w->root);
        DOMNode* node = nodeOfObj(w->current);
        if (!node) return Value::null();
        int result = 1;
        for (;;) {
            while (result != 2 && node->firstChild()) {
                node = node->firstChild();
                result = accept(w, node);
                if (result == 1) return setCurrent(w, node);
            }
            DOMNode* sibling = nullptr;
            for (DOMNode* temp = node; temp; temp = temp->parentNode()) {
                if (temp == root) return Value::null();
                sibling = temp->nextSibling();
                if (sibling) break;
            }
            if (!sibling) return Value::null();
            node = sibling;
            result = accept(w, node);
            if (result == 1) return setCurrent(w, node);
        }
    });
    method(proto, "previousNode", 0, [self, nodeOfObj, accept, setCurrent](const Info& info) -> Value {
        TreeWalkerObject* w = self(info);
        DOMNode* root = nodeOfObj(w->root);
        DOMNode* node = nodeOfObj(w->current);
        while (node && node != root) {
            DOMNode* sibling = node->previousSibling();
            while (sibling) {
                node = sibling;
                int result = accept(w, node);
                while (result != 2 && node->lastChild()) {
                    node = node->lastChild();
                    result = accept(w, node);
                }
                if (result == 1) return setCurrent(w, node);
                sibling = node->previousSibling();
            }
            if (node == root || !node->parentNode()) return Value::null();
            node = node->parentNode();
            if (accept(w, node) == 1) return setCurrent(w, node);
        }
        return Value::null();
    });

    method(documentProto_, "createTreeWalker", 1, on<DOMDocument>("createTreeWalker", [this, proto](DOMDocument&, const Info& info) {
        DOMNode* root = nodeArg(info, 0, "createTreeWalker", false);
        auto* w = new TreeWalkerObject();
        w->setPrototype(proto);
        w->root = w->current = wrap(root).asObject();
        w->gcWrite(w->root);
        if (!info.argument(1).isUndefined()) w->whatToShow = static_cast<uint32_t>(unsignedLong(info.argument(1)));
        if (info.argumentCount() > 2) w->filter = info.argument(2);
        w->gcWrite(w->filter);
        return Value::object(w);
    }));

    // document.implementation: createHTMLDocument() makes an inert document
    // (no scripts, no rendering, no custom element upgrades)
    Object* implProto = makeInterface("DOMImplementation", nullptr);
    auto* implementation = keep(new Object());
    implementation->setPrototype(implProto);
    method(implProto, "createHTMLDocument", 0, [this](const Info& info) -> Value {
        auto doc = std::make_unique<DOMDocument>();
        doc->setScriptingDisabled(true);   // (it has no browsing context)
        auto html = doc->createElement("html");
        DOMElement* htmlEl = html.get();
        doc->appendChild(std::move(html));
        doc->setDocumentElement(htmlEl);
        DOMElement* head = static_cast<DOMElement*>(htmlEl->appendChild(doc->createElement("head")));
        if (!info.argument(0).isUndefined()) {
            DOMNode* title = head->appendChild(doc->createElement("title"));
            title->appendChild(doc->createTextNode(argString(info, 0)));
        }
        htmlEl->appendChild(doc->createElement("body"));
        DOMDocument* raw = doc.get();
        documentOwners()[raw] = this;
        extraDocuments_.push_back(std::move(doc));
        return wrap(raw);
    });
    // DOMParser's text/html parsing (platform shims): a whole document from
    // markup, built by the page parser; its scripts never run
    method(implProto, "__zepraParseHTML", 1, [this](const Info& info) -> Value {
        HTMLParser parser;
        std::unique_ptr<DOMDocument> doc;
        if (info.argumentCount() > 1 && argString(info, 1) == "image/svg+xml") {
            // An SVG document: its root element is the documentElement (icon
            // loaders import doc.documentElement), its elements are SVG
            // elements with SVG's names, "/>" closes them. Markup without a
            // root element gives the <parsererror> document.
            doc = std::make_unique<DOMDocument>();
            doc->setScriptingDisabled(true);
            std::unique_ptr<DOMNode> root;
            for (auto& node : parser.parseFragmentNodes(argString(info, 0), "svg", true)) {
                if (node->nodeType() == NodeType::Element) { root = std::move(node); break; }
            }
            if (!root) root = doc->createElement("parsererror");
            std::function<void(DOMNode*)> adopt = [&](DOMNode* n) {
                n->setOwnerDocument(doc.get());
                for (const auto& c : n->childNodes()) adopt(c.get());
            };
            adopt(root.get());
            DOMElement* rootElement = static_cast<DOMElement*>(root.get());
            doc->appendChild(std::move(root));
            doc->setDocumentElement(rootElement);
        } else {
            doc = parser.parse(argString(info, 0));
        }
        if (!doc) return Value::null();
        std::vector<DOMElement*> scripts;
        collectScripts(doc.get(), scripts);
        for (DOMElement* script : scripts) script->setScriptAlreadyStarted(true);
        DOMDocument* raw = doc.get();
        documentOwners()[raw] = this;
        extraDocuments_.push_back(std::move(doc));
        return wrap(raw);
    });
    method(implProto, "hasFeature", 0, [](const Info&) -> Value { return Value::boolean(true); });
    accessor(documentProto_, "implementation", [implementation](const Info&) -> Value {
        return Value::object(implementation);
    });
}

// ============================================================================
// SVG element interfaces (so instanceof SVGElement and feature tests work)
// ============================================================================

void DOMBindings::installSVG() {
    svgElementProto_ = makeInterface("SVGElement", elementProto_);
    // HTMLOrSVGElement and ElementCSSInlineStyle members are shared with HTML elements
    for (const char* name : {"style", "dataset", "tabIndex", "focus", "blur"}) {
        if (auto desc = htmlElementProto_->getOwnPropertyDescriptor(name)) svgElementProto_->defineProperty(name, *desc);
    }
    Object* graphics = makeInterface("SVGGraphicsElement", svgElementProto_);
    method(graphics, "getBBox", 0, on<DOMElement>("getBBox", [this](DOMElement& el, const Info&) {
        // In the element's own user units, before its transform (SVG 2 §4.6.4)
        const DOMElement* outer = outermostSvg(&el);
        const SvgGeometry::Box size = svgContentBox(outer, nullptr);
        SvgGeometry::Box box;
        if (outer == &el) {
            // The content of the <svg> itself, in the units its viewBox makes
            SvgGeometry::boundingBox(&el, svgStyles(), size, box);
        } else {
            SvgGeometry::boundingBox(&el, svgStyles(),
                                     SvgGeometry::viewportOf(SvgGeometry::viewportElement(&el), size), box);
        }
        return rectObject({box.x, box.y, box.width, box.height});
    }));
    method(graphics, "getCTM", 0, on<DOMElement>("getCTM", [this](DOMElement& el, const Info&) {
        const SvgGeometry::Box size = svgContentBox(outermostSvg(&el), nullptr);
        return matrixObject(SvgGeometry::toViewport(&el, svgStyles(), size));
    }));
    method(graphics, "getScreenCTM", 0, on<DOMElement>("getScreenCTM", [this](DOMElement& el, const Info&) {
        ZepraBrowser::Affine toClient;
        const SvgGeometry::Box size = svgContentBox(outermostSvg(&el), &toClient);
        return matrixObject(toClient * SvgGeometry::toRoot(&el, svgStyles(), size));
    }));
    for (const char* name : {"ownerSVGElement", "viewportElement"}) {
        accessor(svgElementProto_, name, on<DOMElement>(name, [this](DOMElement& el, const Info&) {
            return wrap(const_cast<DOMElement*>(SvgGeometry::viewportElement(&el)));
        }));
    }
    Object* geometry = makeInterface("SVGGeometryElement", graphics);
    method(geometry, "getTotalLength", 0, on<DOMElement>("getTotalLength", [this](DOMElement& el, const Info&) {
        return Value::number(SvgGeometry::totalLength(svgOutline(el)));
    }));
    method(geometry, "getPointAtLength", 1, on<DOMElement>("getPointAtLength", [this](DOMElement& el, const Info& info) {
        const double distance = finiteOrZero(info.argument(0).toNumber());
        const SvgGeometry::Point p = SvgGeometry::pointAtLength(svgOutline(el), distance);
        return pointObject(p.x, p.y);
    }));
    Object* gradient = makeInterface("SVGGradientElement", svgElementProto_);
    Object* textContent = makeInterface("SVGTextContentElement", graphics);
    // SVGTextContentElement (SVG 2 §11.10.1): the advance of the text, and its characters
    for (const bool length : {true, false}) {
        const char* name = length ? "getComputedTextLength" : "getNumberOfChars";
        method(textContent, name, 0, on<DOMElement>(name, [this, length](DOMElement& el, const Info&) {
            const SvgGeometry::Box size = svgContentBox(outermostSvg(&el), nullptr);
            SvgGeometry::Box box;
            double advance = 0;
            size_t characters = 0;
            SvgGeometry::textExtent(&el, svgStyles(), SvgGeometry::viewportOf(SvgGeometry::viewportElement(&el), size), box,
                                    advance, characters);
            return Value::number(length ? advance : static_cast<double>(characters));
        }));
    }

    struct SvgInterface { const char* tag; const char* name; Object* parent; };
    const SvgInterface kSvg[] = {
        {"svg", "SVGSVGElement", graphics}, {"g", "SVGGElement", graphics},
        {"path", "SVGPathElement", geometry}, {"circle", "SVGCircleElement", geometry},
        {"rect", "SVGRectElement", geometry}, {"ellipse", "SVGEllipseElement", geometry},
        {"line", "SVGLineElement", geometry}, {"polyline", "SVGPolylineElement", geometry},
        {"polygon", "SVGPolygonElement", geometry}, {"text", "SVGTextElement", textContent},
        {"tspan", "SVGTSpanElement", textContent}, {"use", "SVGUseElement", graphics},
        {"image", "SVGImageElement", graphics}, {"defs", "SVGDefsElement", graphics},
        {"foreignobject", "SVGForeignObjectElement", graphics}, {"a", "SVGAElement", graphics},
        {"switch", "SVGSwitchElement", graphics}, {"symbol", "SVGSymbolElement", svgElementProto_},
        {"lineargradient", "SVGLinearGradientElement", gradient},
        {"radialgradient", "SVGRadialGradientElement", gradient},
        {"stop", "SVGStopElement", svgElementProto_}, {"clippath", "SVGClipPathElement", svgElementProto_},
        {"mask", "SVGMaskElement", svgElementProto_}, {"pattern", "SVGPatternElement", svgElementProto_},
        {"marker", "SVGMarkerElement", svgElementProto_}, {"filter", "SVGFilterElement", svgElementProto_},
        {"title", "SVGTitleElement", svgElementProto_}, {"desc", "SVGDescElement", svgElementProto_},
        {"metadata", "SVGMetadataElement", svgElementProto_}, {"style", "SVGStyleElement", svgElementProto_},
        {"script", "SVGScriptElement", svgElementProto_},
    };
    for (const auto& i : kSvg) svgInterfaces_[i.tag] = {i.name, makeInterface(i.name, i.parent)};
    svgInterfaces_["*"] = {"SVGElement", svgElementProto_};
}

const std::pair<std::string, Object*>* DOMBindings::svgInterfaceOf(const DOMElement* element) const {
    if (svgInterfaces_.empty()) return nullptr;
    std::string tag = lower(element->tagName());
    auto found = svgInterfaces_.find(tag);
    bool svg = element->svgNamespace() || tag == "svg";
    if (!svg && found != svgInterfaces_.end()) {
        // Parsed SVG content: an element under <svg> (not inside foreignObject)
        for (DOMNode* p = element->parentNode(); p && p->nodeType() == NodeType::Element; p = p->parentNode()) {
            std::string ptag = lower(static_cast<DOMElement*>(p)->tagName());
            if (ptag == "foreignobject") break;
            if (ptag == "svg") { svg = true; break; }
        }
    }
    if (!svg) return nullptr;
    if (found != svgInterfaces_.end()) return &found->second;
    auto generic = svgInterfaces_.find("*");  // any other SVG element
    return generic != svgInterfaces_.end() ? &generic->second : nullptr;
}

// ============================================================================
// Wrappers and node ownership
// ============================================================================

Object* DOMBindings::prototypeFor(const DOMNode* node) const {
    switch (node->nodeType()) {
        case NodeType::Element: {
            auto* element = static_cast<const DOMElement*>(node);
            if (const auto* svg = svgInterfaceOf(element)) return svg->second;
            auto found = tagInterfaces_.find(lower(element->tagName()));
            return found != tagInterfaces_.end() ? found->second.second : htmlElementProto_;
        }
        case NodeType::Text: return textProto_;
        case NodeType::Comment: return commentProto_;
        case NodeType::Document: return htmlDocumentProto_;
        case NodeType::DocumentFragment: return asShadowRoot(node) ? shadowRootProto_ : fragmentProto_;
    }
    return nodeProto_;
}

std::string DOMBindings::interfaceName(const DOMNode* node) const {
    switch (node->nodeType()) {
        case NodeType::Element: {
            auto* element = static_cast<const DOMElement*>(node);
            if (const auto* svg = svgInterfaceOf(element)) return svg->first;
            auto found = tagInterfaces_.find(lower(element->tagName()));
            return found != tagInterfaces_.end() ? found->second.first : "HTMLElement";
        }
        case NodeType::Text: return "Text";
        case NodeType::Comment: return "Comment";
        case NodeType::Document: return "HTMLDocument";
        case NodeType::DocumentFragment: return asShadowRoot(node) ? "ShadowRoot" : "DocumentFragment";
    }
    return "Node";
}

Value DOMBindings::own(std::unique_ptr<DOMNode> node) {
    DOMNode* raw = node.get();
    NodeWrapper* w = wrapperOf(raw);
    w->owned = std::move(node);
    return Value::object(w);
}

void DOMBindings::holdsWeakly(const Zepra::Runtime::GCCell* cell) {
    if (!wrapperTable_) wrapperTable_ = kept_.keep(new WrapperTable(this));
    wrapperTable_->gcWrite(cell);  // a minor collection sweeps the table too
}

size_t DOMBindings::mutationObserverCount() const { return mutationObservers_ ? mutationObservers_->count() : 0; }

Value DOMBindings::wrap(DOMNode* node) {
    if (!node) return Value::null();
    // One wrapper per node, whichever frame's script asks: its document's
    // bindings make it
    if (NodeBinding* bound = node->binding()) return Value::object(static_cast<NodeWrapper*>(bound));
    if (node->ownerDocument() != document_ || !document_) {
        if (DOMBindings* home = bindingsOf(node); home && home != this) return home->wrap(node);
    }
    // Alive while its node is (traceRoots) or JS holds it
    auto* w = new NodeWrapper(node);
    w->bindings = this;
    w->setPrototype(prototypeFor(node));
    if (const DOMElement* e = asElement(node)) w->pageImage = e->pageImage();
    node->setBinding(w);
    wrappers_.insert(w);
    holdsWeakly(w);
    return Value::object(w);
}

void DOMBindings::setCanvases(CanvasRegistry* canvases) {
    canvases_ = canvases;
    auto canvas = tagInterfaces_.find("canvas");
    if (canvases_ && canvas != tagInterfaces_.end()) canvases_->installElement(canvas->second.second);
}

void DOMBindings::keepWithNode(Object* wrapper, const Zepra::Runtime::GCCell* cell) {
    auto* w = dynamic_cast<NodeWrapper*>(wrapper);
    if (!w || !cell) return;
    w->kept.push_back(cell);
    w->gcWrite(cell);
}

DOMNode* DOMBindings::nodeOf(const Object* object) {
    const auto* w = dynamic_cast<const NodeWrapper*>(object);
    return w ? w->node : nullptr;
}

NodeWrapper* DOMBindings::wrapperOf(DOMNode* node) {
    return static_cast<NodeWrapper*>(wrap(node).asObject());
}

DOMNode* DOMBindings::nodeArg(const Info& info, size_t index, const char* method, bool nullable) {
    Value v = info.argument(index);
    if (nullable && v.isNullOrUndefined()) return nullptr;
    auto* w = v.isObject() ? dynamic_cast<NodeWrapper*>(v.asObject()) : nullptr;
    if (!w || !w->node) {
        throw JSError("TypeError", std::string("Failed to execute '") + method + "' on 'Node': parameter " +
                      std::to_string(index + 1) + " is not of type 'Node'.");
    }
    return w->node;
}

// Takes a node out of where it is (its parent, or the wrapper or graveyard
// keeping it) so it can go elsewhere; null for the document or a root the
// bindings do not own
std::unique_ptr<DOMNode> DOMBindings::take(DOMNode* node) {
    if (DOMNode* parent = node->parentNode()) return parent->removeChild(node);
    if (NodeBinding* bound = node->binding()) {
        auto* w = static_cast<NodeWrapper*>(bound);
        if (w->owned.get() == node) return std::move(w->owned);
    }
    for (auto it = graveyard_.begin(); it != graveyard_.end(); ++it) {
        if (it->get() == node) {
            std::unique_ptr<DOMNode> found = std::move(*it);
            graveyard_.erase(it);
            return found;
        }
    }
    return nullptr;
}

// Keeps a removed subtree: in the wrapper of its root when a script can still
// reach a node of it, otherwise until releaseDetachedNodes()
void DOMBindings::park(std::unique_ptr<DOMNode> root) {
    if (!root) return;
    std::function<bool(const DOMNode*)> reachable = [&](const DOMNode* n) {
        if (n->binding()) return true;
        for (const auto& c : n->childNodes()) if (reachable(c.get())) return true;
        return false;
    };
    if (reachable(root.get())) {
        DOMNode* raw = root.get();
        wrapperOf(raw)->owned = std::move(root);
    } else {
        graveyard_.push_back(std::move(root));
    }
}

void DOMBindings::removeAllChildren(DOMNode* parent) {
    while (DOMNode* last = parent->lastChild()) park(parent->removeChild(last));
}

Value DOMBindings::documentObject() { return wrap(document_); }

void DOMBindings::adopt(DOMNode* node) {
    if (node->nodeType() == NodeType::Document || !document_) {
        throwDOMException("NotSupportedError", "The node may not be moved to this document.");
    }
    node->setOwnerDocument(document_);
    if (auto* w = static_cast<NodeWrapper*>(node->binding()); w && w->bindings != this) {
        if (DOMBindings* from = w->bindings) {
            // What the old page remembers of the node
            for (DOMElement** p : {&from->pressed_, &from->pointer_, &from->currentScript_}) {
                if (*p == node) *p = nullptr;
            }
            if (DOMElement* element = asElement(node)) from->pendingPopoverToggles_.erase(element);
            if (from->canvases_) from->canvases_->forget(node);
            from->wrappers_.erase(w);
            // (a custom element keeps the prototype of its class)
            if (w->prototype() == from->prototypeFor(node)) w->setPrototype(prototypeFor(node));
        }
        w->bindings = this;
        wrappers_.insert(w);
        holdsWeakly(w);
    }
    if (DOMElement* element = asElement(node)) {
        if (DOMShadowRoot* shadow = element->shadowRoot()) adopt(shadow);
        if (DOMNode* content = element->existingTemplateContent()) adopt(content);
    }
    for (const auto& c : node->childNodes()) adopt(c.get());
}

void DOMBindings::setFrameHooks(FrameHooks hooks) {
    frameHooks_ = std::move(hooks);
    for (const char* tag : {"iframe", "frame"}) {
        Object* proto = tagInterfaces_[tag].second;
        if (!proto) continue;
        accessor(proto, "contentWindow", on<DOMElement>("contentWindow", [this](DOMElement& e, const Info&) {
            return frameHooks_.window ? frameHooks_.window(&e) : Value::null();
        }));
        accessor(proto, "contentDocument", on<DOMElement>("contentDocument", [this](DOMElement& e, const Info&) {
            return frameHooks_.document ? frameHooks_.document(&e) : Value::null();
        }));
        if (std::strcmp(tag, "iframe") != 0) continue;
        method(proto, "getSVGDocument", 0, on<DOMElement>("getSVGDocument", [this](DOMElement& e, const Info&) {
            return frameHooks_.document ? frameHooks_.document(&e) : Value::null();
        }));
    }
}

void DOMBindings::insert(DOMNode* parent, DOMNode* child, DOMNode* before, const char* method) {
    // Into another frame's document: its own bindings look after it
    if (DOMBindings* home = bindingsOf(parent); home && home != this) {
        home->insert(parent, child, before, method);
        return;
    }
    auto fail = [method](const std::string& name, const std::string& why) {
        return std::make_pair(name, std::string("Failed to execute '") + method + "' on 'Node': " + why);
    };
    std::pair<std::string, std::string> error;
    if (parent->nodeType() == NodeType::Text || parent->nodeType() == NodeType::Comment) {
        error = fail("HierarchyRequestError", "This node type does not support this method.");
    } else if (child->nodeType() == NodeType::Document) {
        error = fail("HierarchyRequestError", "Nodes of type '#document' may not be inserted inside nodes of type '" +
                     parent->nodeName() + "'.");
    } else if (before && before->parentNode() != parent) {
        error = fail("NotFoundError", "The node before which the new node is to be inserted is not a child of this node.");
    } else {
        for (DOMNode* p = parent; p; p = p->parentNode()) {
            if (p == child) {
                error = fail("HierarchyRequestError", "The new child element contains the parent.");
                break;
            }
        }
    }
    if (!error.first.empty()) throwDOMException(error.first, error.second);

    if (DOMBindings* from = bindingsOf(child); from && from != this) {
        // Taken out of the other frame's page first
        if (DOMNode* old = child->parentNode()) {
            std::unique_ptr<DOMNode> removed = old->removeChild(child);
            from->wrapperOf(child)->owned = std::move(removed);
        }
        adopt(child);
    }
    if (child->nodeType() == NodeType::DocumentFragment) {
        std::vector<DOMNode*> moved;
        while (DOMNode* first = child->firstChild()) {
            moved.push_back(first);
            parent->insertBefore(child->removeChild(first), before);
        }
        nodesInserted(parent, moved);
        return;
    }
    if (before == child) before = child->nextSibling();
    std::unique_ptr<DOMNode> owned = take(child);
    if (!owned) throwDOMException("HierarchyRequestError", std::string("Failed to execute '") + method + "' on 'Node': The node cannot be inserted here.");
    parent->insertBefore(std::move(owned), before);
    nodesInserted(parent, {child});
}

// After an insertion (the HTML "children changed" and "post-connection"
// steps): a <script> whose text just arrived, and every <script> the inserted
// nodes brought into the document, get prepared. This runs once the whole
// insertion is done, so a script that runs here sees the final tree.
void DOMBindings::nodesInserted(DOMNode* parent, const std::vector<DOMNode*>& nodes) {
    if (frameHooks_.inserted && mayHaveFrameElements(document_) && isConnectedTo(parent, document_)) {
        std::vector<DOMElement*> frames;
        for (DOMNode* n : nodes) collectFrames(n, frames);
        // (a load listener of an earlier one may have taken a later one out)
        for (DOMElement* frame : frames) if (isConnectedTo(frame, document_)) frameHooks_.inserted(frame);
    }
    if (!scriptHook_) return;
    if (isScriptElement(parent)) scriptChildrenChanged(parent);
    if (!isConnectedTo(parent, document_)) return;
    std::vector<DOMElement*> scripts;
    for (DOMNode* n : nodes) collectScripts(n, scripts);
    for (DOMElement* script : scripts) {
        // An earlier script may have moved a later one out of the document
        if (isConnectedTo(script, document_)) scriptHook_(script);
    }
}

void DOMBindings::scriptChildrenChanged(DOMNode* node) {
    if (scriptHook_ && isScriptElement(node) && isConnectedTo(node, document_)) {
        scriptHook_(static_cast<DOMElement*>(node));
    }
}

void DOMBindings::frameSourceSet(DOMElement* element) {
    if (!frameHooks_.sourceSet || !element || !isConnectedTo(element, document_)) return;
    const std::string tag = lower(element->tagName());
    if (tag == "iframe" || tag == "frame") frameHooks_.sourceSet(element);
}

// A src (or async) attribute set on a <script>: one that is connected and has
// not run yet gets prepared, as setting src on an empty connected script does
void DOMBindings::scriptAttributeChanged(DOMElement* element, const std::string& name) {
    if ((name == "src" || name == "srcset") && element && element->tagName() == "img") imageSourceChanged(element);
    if (name == "src") frameSourceSet(element);
    if (!isScriptElement(element)) return;
    if (name == "async") element->setScriptForceAsync(false);
    if (name == "src") scriptChildrenChanged(element);
}

// A script set an <img>'s src: load it for the script's sake (the page's
// own image loading is the layout's, and knows nothing of elements)
// The wrapper of an <img> a script asks about. One that came with HTML has
// been loaded for painting only: its first use by a script loads it for them.
// Before the window's load event that is a load like any other (complete is
// false, a load event follows). After it the page may take the images of its
// HTML as there, so the answer is waited for (it is in the HTTP cache as a
// rule; ScriptContext::awaitImage limits the wait) and no event follows.
NodeWrapper* DOMBindings::withImage(DOMElement* element) {
    NodeWrapper* w = wrapperOf(element);
    const auto waitFor = [this, w] {
        if (imageWaiter_ && !imageWaiter_(w, false)) w->imageQuiet = false;
    };
    if (w->imageState == NodeWrapper::ImageState::Loading && w->imageQuiet) waitFor();
    if (w->imageState != NodeWrapper::ImageState::None || !imageLoader_) return w;
    if (selectImageSource(element).empty()) return w;
    const bool late = readyState() == "complete" && w->pageImage;
    const auto lazy = [](const DOMElement& e) { return lower(e.getAttribute("loading")) == "lazy"; };
    if (!late || lazy(*element)) {
        loadImage(element, false);
        return w;
    }
    // Together: a page that asks about one asks about the others next
    std::vector<DOMElement*> images;
    for (NodeWrapper* other : wrappers_) {
        if (other->gcSwept() || !other->node) continue;
        DOMElement* e = other->pageImage && other->imageState == NodeWrapper::ImageState::None ? asElement(other->node) : nullptr;
        if (e && !lazy(*e) && !selectImageSource(e).empty()) images.push_back(e);
    }
    for (DOMElement* e : images) loadImage(e, true);
    if (w->imageState == NodeWrapper::ImageState::Loading) waitFor();
    return w;
}

void DOMBindings::pageParsed() {
    if (!document_) return;
    std::vector<DOMElement*> images;
    collectImages(document_, images);
    for (DOMElement* image : images) {
        image->setPageImage(true);
        if (auto* w = static_cast<NodeWrapper*>(image->binding())) w->pageImage = true;
        // (its handlers in the HTML hear of it as well)
        if (image->hasAttribute("onload") || image->hasAttribute("onerror")) withImage(image);
    }
}

void DOMBindings::imageSourceChanged(DOMElement* element) {
    loadImage(element, false);
}

void DOMBindings::loadImage(DOMElement* element, bool quiet) {
    NodeWrapper* w = wrapperOf(element);
    if (!w) return;
    w->imageRequest++;
    w->imageQuiet = quiet;
    w->naturalWidth = w->naturalHeight = 0;
    w->imageFile.clear();
    w->imagePixels.reset();
    std::string src = element->getAttribute("src");
    // <picture>, srcset and sizes: the candidate that is shown
    if (element->hasAttribute("srcset") || element->parentNode()) {
        if (std::string shown = selectImageSource(element); !shown.empty()) src = std::move(shown);
    }
    std::string url;
    if (!src.empty()) {
        PageUrl resolved = PageUrl::resolve(documentUrl(), src);
        url = resolved.valid ? resolved.href() : src;
    }
    w->imageState = NodeWrapper::ImageState::Loading;
    if (imageLoader_) {
        imageLoader_(w, w->imageRequest, url);
        // The page shows it already: its file comes for the pixels alone
        int width = 0, height = 0;
        if (quiet && paintedImageSize_ && paintedImageSize_(url, width, height)) {
            w->imageState = NodeWrapper::ImageState::Loaded;
            w->naturalWidth = width;
            w->naturalHeight = height;
        }
    } else {
        w->imageState = NodeWrapper::ImageState::Broken;
    }
}

void DOMBindings::imageLoaded(Object* wrapper, uint64_t request, bool ok, int width, int height, const std::string& file) {
    auto* w = wrapper ? dynamic_cast<NodeWrapper*>(wrapper) : nullptr;
    if (!w || !w->node || w->imageRequest != request) return;
    if (!ok && w->imageQuiet && w->imageState == NodeWrapper::ImageState::Loaded) return;   // (shown all the same)
    w->imageState = ok ? NodeWrapper::ImageState::Loaded : NodeWrapper::ImageState::Broken;
    w->naturalWidth = ok ? width : 0;
    w->naturalHeight = ok ? height : 0;
    if (ok) w->imageFile = file;
    if (w->imageQuiet) return;
    fireEvent(w->node, ok ? "load" : "error", false, false);
}

bool DOMBindings::imagePixels(Object* wrapper, std::shared_ptr<const ImagePixels>& out) {
    auto* w = wrapper ? dynamic_cast<NodeWrapper*>(wrapper) : nullptr;
    auto* element = w ? asElement(w->node) : nullptr;
    if (!element || lower(element->tagName()) != "img") return false;
    withImage(element);
    if (w->imageQuiet && w->imageState == NodeWrapper::ImageState::Loaded && w->imageFile.empty() && !w->imagePixels &&
        imageWaiter_) {
        imageWaiter_(w, true);
    }
    if (!w->imageFile.empty()) {
        w->imagePixels = decodeImage(w->imageFile);
        w->imageFile = std::string();
    }
    out = w->imagePixels;
    return true;
}

std::string DOMBindings::readSelector(const Info& info, const char* method, const DOMNode& on) {
    const std::string selector = argString(info, 0);
    if (selectorValid(selector)) return selector;
    const char* owner = on.nodeType() == NodeType::Element ? "Element"
                          : on.nodeType() == NodeType::Document ? "Document" : "DocumentFragment";
    throwDOMException("SyntaxError", std::string("Failed to execute '") + method + "' on '" + owner + "': " +
                      (selector.empty() ? "The provided selector is empty."
                                        : "'" + selector + "' is not a valid selector."));
    return selector;
}

bool DOMBindings::selectorAsksInteraction(const std::string& selector) {
    if (selector.find(':') == std::string::npos) return false;
    const std::string text = lower(selector);
    for (const char* name : {":hover", ":active", ":focus"}) {
        if (text.find(name) != std::string::npos) return true;
    }
    return false;
}

std::string DOMBindings::documentUrl() const {
    return documentUrlSource_ ? documentUrlSource_() : std::string();
}

// append(), prepend(), before(), after(), replaceWith(): nodes, and strings as text
void DOMBindings::insertNodes(DOMNode* parent, const Info& info, DOMNode* before, const char* method) {
    for (size_t i = 0; i < info.argumentCount(); i++) {
        Value v = info.argument(i);
        if (auto* w = v.isObject() ? dynamic_cast<NodeWrapper*>(v.asObject()) : nullptr) {
            if (!w->node) continue;
            if (w->node == before) before = before->nextSibling();
            insert(parent, w->node, before, method);
        } else {
            if (parent->nodeType() == NodeType::Text || parent->nodeType() == NodeType::Comment) continue;
            parent->insertBefore(std::make_unique<DOMText>(v.toString()), before);
            scriptChildrenChanged(parent);
        }
    }
}

std::vector<std::unique_ptr<DOMNode>> DOMBindings::parseFragment(const std::string& html, DOMNode* context) {
    DOMElement* el = asElement(context);
    HTMLParser parser;
    const DOMDocument* owner = context ? context->ownerDocument() : nullptr;
    std::vector<std::unique_ptr<DOMNode>> nodes =
        parser.parseFragmentNodes(html, el ? el->tagName() : "div", HTMLParser::isSvgFragmentContext(el),
                                  !owner || !owner->scriptingDisabled());
    // Scripts from innerHTML, outerHTML and insertAdjacentHTML never run
    std::vector<DOMElement*> scripts;
    for (const auto& n : nodes) collectScripts(n.get(), scripts);
    for (DOMElement* script : scripts) script->setScriptAlreadyStarted(true);
    // <img onload>, <img onerror>: they are loaded for their handlers
    std::vector<DOMElement*> images;
    for (const auto& n : nodes) {
        if (n->nodeType() != NodeType::Element) continue;
        if (auto* e = static_cast<DOMElement*>(n.get()); e->tagName() == "img") images.push_back(e);
        else collectImages(n.get(), images);
    }
    // Parsed custom elements with a definition are upgraded when the DOM
    // call returns, connected or not; not inside template contents (inert)
    DOMNode* root = context ? treeRoot(context) : nullptr;
    bool inert = (el && el->tagName() == "template") ||
                 (root && root->nodeType() == NodeType::DocumentFragment &&
                  static_cast<DOMDocumentFragment*>(root)->templateHost());
    if (customElements_ && !inert) {
        for (auto& node : nodes) customElements_->enqueueUpgrades(node.get());
    }
    if (!inert) {
        for (DOMElement* e : images) {
            if (e->hasAttribute("onload") || e->hasAttribute("onerror")) withImage(e);
        }
    }
    return nodes;
}

void DOMBindings::setText(DOMNode* node, const std::string& text) {
    switch (node->nodeType()) {
        case NodeType::Text:
        case NodeType::Comment:
            node->setNodeValue(text);
            return;
        case NodeType::Document:
            return;
        default:
            break;
    }
    // One text child nobody holds: change it in place
    const auto& kids = node->childNodes();
    if (kids.size() == 1 && kids[0]->nodeType() == NodeType::Text && !kids[0]->binding() && !text.empty()) {
        if (kids[0]->nodeValue() != text) kids[0]->setNodeValue(text);
        scriptChildrenChanged(node);
        return;
    }
    MutationObservers::ReplaceScope replacing(mutationObservers_.get(), node);
    removeAllChildren(node);
    if (!text.empty()) node->appendChild(std::make_unique<DOMText>(text));
    scriptChildrenChanged(node);
}

Value DOMBindings::nodeList(const std::vector<DOMNode*>& nodes) {
    auto* list = Zepra::Runtime::collectable(new Array());
    for (DOMNode* n : nodes) list->push(wrap(n));
    defineHidden(list, "item", Value::object(listItemFn_));
    defineHidden(list, Zepra::Runtime::symbolPropertyKey(Zepra::Runtime::WellKnownSymbols::ToStringTag), str("NodeList"));
    return Value::object(list);
}

std::shared_ptr<const std::string> DOMBindings::sharedSheetText(const std::string& css) {
    const size_t hash = std::hash<std::string>{}(css);
    if (auto it = sheetTexts_.find(hash); it != sheetTexts_.end()) {
        if (auto text = it->second.lock(); text && *text == css) return text;
    }
    if (sheetTexts_.size() >= sheetTextsLimit_) {
        std::erase_if(sheetTexts_, [](const auto& entry) { return entry.second.expired(); });
        sheetTextsLimit_ = std::max<size_t>(64, sheetTexts_.size() * 2);
    }
    auto text = std::make_shared<const std::string>(css);
    sheetTexts_[hash] = text;
    return text;
}

bool DOMBindings::namedGlobal(const std::string& name, Value& out) {
    // Child frames come before elements (HTML 7.2.2.3)
    // (frame names are among the names mayNameAnElement() knows)
    if (name.empty() || !mayNameAnElement(name)) return false;
    if (frameHooks_.named && frameHooks_.named(name, out)) return true;
    if (!document_ || !document_->documentElement()) return false;
    if (namedElementsOf_ != document_ || namedElementsVersion_ != domMutationVersion()) {
        namedElementsOf_ = document_;
        namedElementsVersion_ = domMutationVersion();
        namedElements_.clear();
        std::vector<DOMElement*> pending{document_->documentElement()};
        while (!pending.empty()) {
            DOMElement* el = pending.back();
            pending.pop_back();
            const std::string id = el->id();
            if (!id.empty()) namedElements_[id].push_back(el);
            const std::string byName = el->getAttribute("name");
            if (!byName.empty() && byName != id) {
                const std::string tag = lower(el->tagName());
                if (tag == "embed" || tag == "form" || tag == "img" || tag == "object") namedElements_[byName].push_back(el);
            }
            // Tree order: the first child is looked at next
            const auto& children = el->childNodes();
            for (auto child = children.rbegin(); child != children.rend(); ++child) {
                if (DOMElement* inner = asElement(child->get())) pending.push_back(inner);
            }
        }
    }
    auto found = namedElements_.find(name);
    if (found == namedElements_.end()) return false;
    out = found->second.size() == 1 ? wrap(found->second.front()) : elementList(found->second);
    return true;
}

Value DOMBindings::elementList(const std::vector<DOMElement*>& elements) {
    auto* list = Zepra::Runtime::collectable(new Array());
    for (DOMElement* e : elements) list->push(wrap(e));
    defineHidden(list, "item", Value::object(listItemFn_));
    defineHidden(list, "namedItem", Value::object(listNamedItemFn_));
    defineHidden(list, Zepra::Runtime::symbolPropertyKey(Zepra::Runtime::WellKnownSymbols::ToStringTag), str("NodeList"));
    return Value::object(list);
}

Value DOMBindings::liveCollection(DOMNode* owner, std::function<std::vector<DOMElement*>(DOMNode&)> find, Object* proto) {
    auto* list = Zepra::Runtime::collectable(new LiveList(wrapperOf(owner), std::move(find)));
    list->setPrototype(proto ? proto : collectionProto_);
    return Value::object(list);
}

const char* DOMBindings::liveListName(const Object* object) {
    auto* list = dynamic_cast<const LiveList*>(object);
    if (!list) return nullptr;
    return list->prototype() == (list->owner->bindings ? list->owner->bindings->nodeListProto_ : nullptr) ? "NodeList" : "HTMLCollection";
}

bool LiveList::namedProperty(const std::string& name, Value& out) const {
    return owner->bindings && owner->bindings->liveListItem(this, name, out);
}

bool DOMBindings::liveListItem(const Object* object, const std::string& name, Value& out) {
    const auto* list = static_cast<const LiveList*>(object);
    if (!list->find || name.empty() || list->prototype() == nodeListProto_ || !mayNameAnElement(name)) return false;
    if (list->formControls) {
        DOMElement* form = asElement(list->owner->node);
        return form && namedControl(form, name, out);
    }
    for (DOMElement* e : list->elements()) {
        if (e->attributeRef("id") != name && e->attributeRef("name") != name) continue;
        out = wrap(e);
        return true;
    }
    return false;
}

void DOMBindings::installLiveLists() {
    nodeListProto_ = makeInterface("NodeList", nullptr);
    collectionProto_ = makeInterface("HTMLCollection", nullptr);
    formControlsProto_ = makeInterface("HTMLFormControlsCollection", collectionProto_);
    optionsProto_ = makeInterface("HTMLOptionsCollection", collectionProto_);
    const std::string tag = Zepra::Runtime::symbolPropertyKey(Zepra::Runtime::WellKnownSymbols::ToStringTag);
    const std::string iterator = Zepra::Runtime::symbolPropertyKey(Zepra::Runtime::WellKnownSymbols::Iterator);
    defineHidden(nodeListProto_, tag, str("NodeList"));
    defineHidden(collectionProto_, tag, str("HTMLCollection"));
    defineHidden(formControlsProto_, tag, str("HTMLFormControlsCollection"));
    defineHidden(optionsProto_, tag, str("HTMLOptionsCollection"));
    // The iteration methods are the ones of arrays (Web IDL 3.7.9)
    const Value array = Value::object(vm_->intrinsic(VM::Intrinsic::Array));
    for (const char* name : {"forEach", "entries", "keys", "values"}) defineHidden(nodeListProto_, name, vm_->getMember(array, name));
    for (Object* proto : {nodeListProto_, collectionProto_}) {
        defineHidden(proto, iterator, vm_->getMember(array, "values"));
        accessor(proto, "length", [](const FunctionCallInfo& info) -> Value {
            return Value::number(static_cast<double>(thisLiveList(info, "length")->length()));
        });
        defineHidden(proto, "item", Value::object(listItemFn_));
    }
    defineHidden(collectionProto_, "namedItem", Value::object(listNamedItemFn_));

    // form.elements.namedItem("r"): the radio buttons of that name together
    method(formControlsProto_, "namedItem", 1, [](const FunctionCallInfo& info) -> Value {
        Value out;
        return thisLiveList(info, "namedItem")->namedProperty(argString(info, 0), out) ? out : Value::null();
    });

    // select.options also changes the select: length, selectedIndex, add()
    // and remove() are the select's own
    auto selectOf = [](const FunctionCallInfo& info, const char* name) { return Value::object(thisLiveList(info, name)->owner); };
    for (const char* name : {"length", "selectedIndex"}) {
        accessor(optionsProto_, name, [this, selectOf, name](const FunctionCallInfo& info) -> Value {
            return vm_->getMember(selectOf(info, name), name);
        }, [this, selectOf, name](const FunctionCallInfo& info) -> Value {
            vm_->setMember(selectOf(info, name), name, info.argument(0));
            return Value::undefined();
        });
    }
    for (const char* name : {"add", "remove"}) {
        method(optionsProto_, name, 1, [this, selectOf, name](const FunctionCallInfo& info) -> Value {
            const Value select = selectOf(info, name);
            const Value fn = vm_->getMember(select, name);
            std::vector<Value> args;
            for (size_t i = 0; i < info.argumentCount(); i++) args.push_back(info.argument(i));
            // (without an index, select.remove() would remove the select)
            if (args.empty()) args.push_back(Value::number(-1));
            return vm_->call(static_cast<Function*>(fn.asObject()), select, args);
        });
    }
}

Value NodeWrapper::get(uint32_t index) const {
    if (DOMElement* el = bindings ? asElement(node) : nullptr) {
        const bool form = el->tagName() == "form";
        if (form || el->tagName() == "select") {
            const std::vector<DOMElement*> items = form ? formControls(el) : selectOptions(el);
            if (index < items.size()) return bindings->wrap(items[index]);
        }
    }
    return Object::get(index);
}

bool NodeWrapper::namedProperty(const std::string& name, Value& out) const {
    DOMElement* el = bindings ? asElement(node) : nullptr;
    return el && el->tagName() == "form" && !name.empty() && mayNameAnElement(name) &&
           bindings->namedControl(el, name, out);
}

bool DOMBindings::namedControl(DOMElement* form, const std::string& name, Value& out) {
    std::vector<DOMElement*> found;
    for (DOMElement* control : formControls(form)) {
        if (control->attributeRef("id") == name || control->attributeRef("name") == name) found.push_back(control);
    }
    if (found.empty()) return false;
    out = controlsValue(found);
    return true;
}

Value DOMBindings::controlsValue(const std::vector<DOMElement*>& found) {
    if (found.size() == 1) return wrap(found.front());
    Value out = elementList(found);
    // RadioNodeList.value: the checked button's
    std::string checked;
    for (DOMElement* control : found) {
        if (lower(control->getAttribute("type")) != "radio" || !formControlChecked(control)) continue;
        checked = control->hasAttribute("value") ? control->getAttribute("value") : "on";
        break;
    }
    defineHidden(out.asObject(), "value", str(checked));
    return out;
}

void DOMBindings::throwDOMException(const std::string& name, const std::string& message) {
    throwDOMError(vm_, name, message);
}

bool DOMBindings::pickOption(DOMElement* select, long index) {
    if (!select || !isConnected(select) || isDisabledControl(select)) return false;
    std::vector<DOMElement*> options = selectOptions(select);
    if (index < 0 || index >= static_cast<long>(options.size()) || isOptionDisabled(options[index])) return false;
    if (isSingleSelect(select) && selectedIndex(select) == index) return false;
    if (isSingleSelect(select)) setSelectedIndex(select, index);
    else setOptionSelected(options[index], !optionSelected(options[index]));
    select->setUserEdited();
    noteSubtreeStyleChange(select);
    fireEvent(select, "input", true, false);
    fireEvent(select, "change", true, false);
    return true;
}

void DOMBindings::releaseDetachedNodes() {
    if (graveyard_.empty()) return;
    // Hover and focus must not point into what goes away
    InteractionState& state = interactionState();
    for (const auto& root : graveyard_) {
        for (DOMElement** p : {&pressed_, &pointer_}) {
            if (*p && root->contains(*p)) *p = nullptr;
        }
        for (DOMElement** p : {&state.hovered, &state.active, &state.focused, &state.focusStart}) {
            if (*p && root->contains(*p)) *p = nullptr;
        }
        auto& forced = state.forced;
        forced.erase(std::remove_if(forced.begin(), forced.end(),
                                    [&](const InteractionState::ForcedEntry& e) { return root->contains(e.element); }),
                     forced.end());
    }
    graveyard_.clear();
}

// ============================================================================
// Events
// ============================================================================

bool DOMBindings::fireEvent(DOMNode* target, const std::string& type, bool bubbles, bool cancelable) {
    EventObject* e = newEvent(eventProto_, type, Value::undefined());
    e->bubbles = bubbles;
    e->cancelable = cancelable;
    e->trusted = true;
    Object* t = target ? wrap(target).asObject() : global_;
    return dispatch(t, e);
}

bool DOMBindings::fireEvent(DOMNode* target, const std::string& type, bool bubbles, bool cancelable,
                            const std::vector<std::pair<std::string, Value>>& fields) {
    EventObject* e = newEvent(eventProto_, type, Value::undefined());
    e->bubbles = bubbles;
    e->cancelable = cancelable;
    e->trusted = true;
    for (const auto& field : fields) e->set(field.first, field.second);
    Object* t = target ? wrap(target).asObject() : global_;
    return dispatch(t, e);
}

bool DOMBindings::fireMouseEvent(DOMElement* target, const std::string& type, double clientX, double clientY) {
    MouseEventInit init;
    init.detail = 1;
    init.buttons = type == "mousedown" ? 1 : 0;
    return fireMouseEvent(target, type, clientX, clientY, init);
}

bool DOMBindings::fireMouseEvent(DOMElement* target, const std::string& type, double clientX, double clientY,
                                 const MouseEventInit& init) {
    if (!target || (!init.anywhere && !isConnectedTo(target, document_))) return true;
    // How far the mouse went since the last move (0 for the other events)
    double movementX = 0, movementY = 0;
    if (type == "mousemove") {
        if (mouseMoved_) {
            movementX = clientX - lastMouseX_;
            movementY = clientY - lastMouseY_;
        }
        mouseMoved_ = true;
        lastMouseX_ = clientX;
        lastMouseY_ = clientY;
    }
    // What every event of the mouse carries
    auto fill = [&](EventObject* e) {
        e->bubbles = init.bubbles;
        e->cancelable = init.cancelable;
        e->composed = true;
        e->trusted = true;
        // pageX/Y count from the document's origin: the client position plus the page scroll
        double sx = geometry_ ? geometry_->scrollX() : 0, sy = geometry_ ? geometry_->scrollY() : 0;
        for (const char* k : {"clientX", "screenX", "x"}) e->set(k, Value::number(clientX));
        for (const char* k : {"clientY", "screenY", "y"}) e->set(k, Value::number(clientY));
        e->set("movementX", Value::number(movementX));
        e->set("movementY", Value::number(movementY));
        e->set("pageX", Value::number(clientX + sx));
        e->set("pageY", Value::number(clientY + sy));
        e->set("view", Value::object(windowProxy()));
        e->set("detail", Value::number(init.detail));
        e->set("button", Value::number(init.button));
        e->set("buttons", Value::number(init.buttons));
        e->set("which", Value::number(init.button + 1));
        for (const char* k : {"altKey", "ctrlKey", "shiftKey", "metaKey"}) e->set(k, Value::boolean(false));
        DOMElement* related = init.relatedTarget && isConnectedTo(init.relatedTarget, document_) ? init.relatedTarget : nullptr;
        e->set("relatedTarget", related ? wrap(related) : Value::null());
    };
    // The pointer event of the mouse goes first (Pointer Events 3 §11: the
    // mouse is pointer 1, the primary one). Canceling pointerdown keeps the
    // mousedown, mousemove and mouseup of that press from being fired.
    static const std::pair<const char*, const char*> kPointerTypes[] = {
        {"mousedown", "pointerdown"}, {"mouseup", "pointerup"},     {"mousemove", "pointermove"},
        {"mouseover", "pointerover"}, {"mouseout", "pointerout"},   {"mouseenter", "pointerenter"},
        {"mouseleave", "pointerleave"}};
    const char* pointerType = nullptr;
    if (!init.dataTransfer) {
        for (const auto& [mouse, pointer] : kPointerTypes) if (type == mouse) pointerType = pointer;
    }
    if (pointerType && pointerEventProto_) {
        const bool down = type == "mousedown", up = type == "mouseup";
        EventObject* p = newEvent(pointerEventProto_, pointerType, Value::undefined());
        fill(p);
        p->set("detail", Value::number(0));
        // (button is -1 when no button changed with this event)
        if (!down && !up) p->set("button", Value::number(-1));
        p->set("pointerId", Value::number(1));
        p->set("pointerType", str("mouse"));
        p->set("isPrimary", Value::boolean(true));
        p->set("pressure", Value::number(init.buttons ? 0.5 : 0));
        const bool pointerNotCanceled = dispatch(wrap(target).asObject(), p);
        if (down) compatMouseSuppressed_ = !pointerNotCanceled;
        const bool suppressed = compatMouseSuppressed_ && (down || up || type == "mousemove");
        if (up) compatMouseSuppressed_ = false;
        // (a pointer listener may have taken the target out of the page)
        if (suppressed || !isConnectedTo(target, document_)) return true;
    }
    EventObject* e = newEvent(init.dataTransfer ? dragEventProto_ : mouseEventProto_, type, Value::undefined());
    if (init.dataTransfer) e->set("dataTransfer", Value::object(init.dataTransfer));
    fill(e);
    return dispatch(wrap(target).asObject(), e);
}

bool DOMBindings::fireWheelEvent(DOMElement* target, double clientX, double clientY, double deltaX, double deltaY) {
    if (!target || !isConnectedTo(target, document_) || !wheelEventProto_) return true;
    EventObject* e = newEvent(wheelEventProto_, "wheel", Value::undefined());
    e->bubbles = true;
    e->cancelable = true;
    e->composed = true;
    e->trusted = true;
    double sx = geometry_ ? geometry_->scrollX() : 0, sy = geometry_ ? geometry_->scrollY() : 0;
    for (const char* k : {"clientX", "screenX", "x"}) e->set(k, Value::number(clientX));
    for (const char* k : {"clientY", "screenY", "y"}) e->set(k, Value::number(clientY));
    e->set("pageX", Value::number(clientX + sx));
    e->set("pageY", Value::number(clientY + sy));
    e->set("view", Value::object(windowProxy()));
    e->set("which", Value::number(0));
    // The distance in CSS pixels the browser would scroll (deltaMode 0)
    e->set("deltaX", Value::number(deltaX));
    e->set("deltaY", Value::number(deltaY));
    // The legacy mousewheel values: 120 per notch, positive away from the user
    e->set("wheelDeltaX", Value::number(-deltaX * 3));
    e->set("wheelDeltaY", Value::number(-deltaY * 3));
    e->set("wheelDelta", Value::number(deltaY != 0 ? -deltaY * 3 : -deltaX * 3));
    return dispatch(wrap(target).asObject(), e);
}

bool DOMBindings::isConnected(const DOMElement* element) const {
    return element && isConnectedTo(element, document_);
}

bool DOMBindings::click(DOMElement* target, double clientX, double clientY, ClickRun* run) {
    if (!target || (!(run && run->anywhere) && !isConnectedTo(target, document_))) return true;
    if (isDisabledControl(target)) return true;   // disabled controls get no click
    if (run) run->fired = true;
    // The element whose activation behavior runs: the target or the nearest
    // one with one on the event's way (out of shadow trees, through slots)
    DOMElement* activator = nullptr;
    bool inControl = false;   // a link or control in a <summary> takes the click itself
    for (DOMNode* n = target; n && !activator; n = eventParentOf(n, true)) {
        DOMElement* e = asElement(n);
        if (!e) continue;
        if (isCheckable(e) || isSubmitButton(e) || isResetButton(e) || lower(e->tagName()) == "label") activator = e;
        else if (isDetailsSummary(e)) {
            if (inControl) break;
            activator = e;
        } else inControl = inControl || isFocusable(e);
    }
    if (activator && isDisabledControl(activator)) activator = nullptr;

    // Checkbox / radio: the new state is visible to click listeners
    bool checkable = activator && isCheckable(activator);
    bool radio = checkable && inputType(activator) == "radio";
    bool wasChecked = checkable && formControlChecked(activator);
    DOMElement* previousRadio = nullptr;
    if (radio) {
        for (DOMElement* r : radioGroup(activator)) if (r != activator && formControlChecked(r)) previousRadio = r;
    }
    if (checkable) {
        setFormControlChecked(activator, radio ? true : !wasChecked);
        noteCheckedChange(activator);   // (now: a listener may take it out of its group)
    }

    MouseEventInit init;
    init.detail = 1;
    init.anywhere = run && run->anywhere;
    bool notCanceled = fireMouseEvent(target, "click", clientX, clientY, init);
    if (!activator) return notCanceled;
    if (checkable) {
        if (!notCanceled) {
            setFormControlChecked(activator, wasChecked);
            if (previousRadio) setFormControlChecked(previousRadio, true);
            noteCheckedChange(activator);
        } else if (formControlChecked(activator) != wasChecked) {
            activator->setUserEdited();
            fireEvent(activator, "input", true, false);
            fireEvent(activator, "change", true, false);
        }
        noteStateChange(activator, "value");   // edited by the user: :user-valid, :user-invalid
        return notCanceled;
    }
    if (!notCanceled) return false;
    if (isDetailsSummary(activator)) {
        toggleDetails(activator);
        return true;
    }
    if (lower(activator->tagName()) == "label") {
        // The labeled control: for="id", else the first one inside
        DOMElement* control = nullptr;
        if (activator->hasAttribute("for")) {
            control = document_ ? document_->getElementById(activator->getAttribute("for")) : nullptr;
            static const std::unordered_set<std::string> labelable = {"button", "input", "meter", "output",
                                                                      "progress", "select", "textarea"};
            if (control && !labelable.count(lower(control->tagName()))) control = nullptr;   // (HTML 4.10.4)
        } else {
            for (DOMElement* e : selectDescendants(activator, "input, button, select, textarea", true)) control = e;
        }
        // (a click in the control itself has done what it does)
        bool inside = false;
        for (DOMNode* n = target; n && !inside; n = eventParentOf(n, true)) inside = n == control;
        if (control && !inside) {
            setFocus(control);
            click(control, clientX, clientY);
        }
        return true;
    }
    if (DOMElement* form = formOwner(activator)) {
        if (isSubmitButton(activator)) requestSubmit(form, activator);
        else resetForm(form);
    }
    return true;
}

void DOMBindings::toggleDetails(DOMElement* summary) {
    DOMElement* details = asElement(summary->parentNode());
    if (!details) return;
    const bool open = !details->hasAttribute("open");
    if (open) details->setAttribute("open", "");
    else details->removeAttribute("open");
    // Its toggle event comes after the click's listeners
    Value wrapper = Value::object(wrapperOf(details));
    vm_->enqueueJob([this, wrapper, open]() {
        DOMNode* node = nodeOf(wrapper.asObject());
        if (!node) return;
        fireEvent(node, "toggle", false, false, {{"oldState", str(open ? "closed" : "open")}, {"newState", str(open ? "open" : "closed")}});
    }, {wrapper.asObject()});
}

DOMElement* DOMBindings::linkElementOf(DOMElement* target, bool bubbles) const {
    // The nearest element with an activation behavior decides, along the
    // event's way: out of shadow trees, and through slots
    for (DOMNode* n = target; n; n = bubbles ? eventParentOf(n, true) : nullptr) {
        DOMElement* e = asElement(n);
        if (!e) continue;
        // (a button without a form, or a label without a control, does nothing: the link around it is followed)
        if (isCheckable(e) || ((isSubmitButton(e) || isResetButton(e)) && formOwner(e))) return nullptr;
        const std::string tag = lower(e->tagName());
        if (tag == "label" && (e->hasAttribute("for") || !selectDescendants(e, "input, button, select, textarea", true).empty()))
            return nullptr;
        if ((tag == "a" || tag == "area") && (e->hasAttribute("href") || e->hasAttribute("xlink:href"))) return e;
    }
    return nullptr;
}

DOMBindings::ClickedLink DOMBindings::linkOf(DOMElement* link) const {
    if (!link) return {};
    const char* href = link->hasAttribute("href") ? "href" : "xlink:href";
    if (!link->hasAttribute(href)) return {};   // (a listener took it away)
    // HTML "cannot navigate": of a document that is not shown, or an <area> outside of one
    DOMNode* root = link;
    for (;;) {
        if (DOMShadowRoot* shadow = asShadowRoot(root)) root = shadow->host();
        else if (root->parentNode()) root = root->parentNode();
        else break;
        if (!root) return {};
    }
    if (root != document_) {
        auto* fragment = dynamic_cast<DOMDocumentFragment*>(root);
        if (link->ownerDocument() != document_ || (fragment && fragment->templateHost()) || lower(link->tagName()) != "a") return {};
    }
    return {true, link->getAttribute(href), link->getAttribute("target"),
            link->hasAttribute("download") ? std::optional<std::string>(link->getAttribute("download")) : std::nullopt};
}

void DOMBindings::followLink(DOMElement* link) {
    if (!link || !linkHandler_) return;
    const ClickedLink clicked = linkOf(link);
    if (clicked.found) linkHandler_(clicked.href, clicked.target, clicked.download);
}

void DOMBindings::scriptClick(DOMElement* element) {
    // "click in progress": a listener that clicks the element again gets nothing
    if (!clicking_.insert(element).second) return;
    struct Done {
        std::unordered_set<DOMElement*>& set;
        DOMElement* element;
        ~Done() { set.erase(element); }
    } done{clicking_, element};
    DOMElement* link = linkElementOf(element, true);
    ClickRun run;
    run.anywhere = true;
    if (click(element, 0, 0, &run) && run.fired) followLink(link);
}

bool DOMBindings::fireKeyboardEvent(DOMElement* target, const std::string& type, const KeyEventInit& key) {
    if (!target || !isConnectedTo(target, document_)) return true;
    EventObject* e = newEvent(keyboardEventProto_, type, Value::undefined());
    e->bubbles = e->cancelable = e->composed = true;
    e->trusted = true;
    e->set("view", Value::object(windowProxy()));
    e->set("key", str(key.key));
    e->set("code", str(key.code));
    e->set("location", Value::number(key.location));
    e->set("repeat", Value::boolean(key.repeat));
    e->set("altKey", Value::boolean(key.altKey));
    e->set("ctrlKey", Value::boolean(key.ctrlKey));
    e->set("shiftKey", Value::boolean(key.shiftKey));
    e->set("metaKey", Value::boolean(key.metaKey));
    // keypress carries the character code in all three legacy members;
    // keydown/keyup carry the key code and no charCode
    int charCode = 0;
    if (type == "keypress") {
        charCode = key.key == "Enter" ? 13 : (key.key.size() == 1 ? static_cast<unsigned char>(key.key[0]) : 0);
    }
    e->set("keyCode", Value::number(type == "keypress" ? charCode : key.keyCode));
    e->set("which", Value::number(type == "keypress" ? charCode : key.keyCode));
    e->set("charCode", Value::number(charCode));
    return dispatch(wrap(target).asObject(), e);
}

bool DOMBindings::fireInputEvent(DOMElement* target, const std::string& type, const std::string& inputType,
                                 const std::string& data) {
    if (!target || !isConnectedTo(target, document_)) return true;
    EventObject* e = newEvent(inputEventProto_, type, Value::undefined());
    e->bubbles = e->composed = true;
    e->cancelable = type == "beforeinput";
    e->trusted = true;
    e->set("view", Value::object(windowProxy()));
    e->set("inputType", str(inputType));
    e->set("data", data.empty() ? Value::null() : str(data));
    return dispatch(wrap(target).asObject(), e);
}

bool DOMBindings::fireFocusEvent(DOMElement* target, const std::string& type, DOMElement* related) {
    if (!target || !isConnectedTo(target, document_)) return true;
    EventObject* e = newEvent(focusEventProto_, type, Value::undefined());
    // focus and blur stay on the element; focusin and focusout bubble
    e->bubbles = type == "focusin" || type == "focusout";
    e->composed = true;
    e->trusted = true;
    e->set("view", Value::object(windowProxy()));
    e->set("relatedTarget", related ? wrap(related) : Value::null());
    return dispatch(wrap(target).asObject(), e);
}

void DOMBindings::fireWindowFocus(bool gained, bool withElement) {
    // (a frame's element has no event: the focus is in the frame)
    auto focusEvents = [&](const char* type, const char* bubbling) {
        DOMElement* focused = withElement ? focusedElement() : nullptr;
        const std::string tag = focused ? lower(focused->tagName()) : std::string();
        if (!focused || tag == "iframe" || tag == "frame") return;
        fireFocusEvent(focused, type, nullptr);
        if (focusedElement() == focused) fireFocusEvent(focused, bubbling, nullptr);
    };
    if (!gained) focusEvents("blur", "focusout");
    EventObject* e = newEvent(focusEventProto_, gained ? "focus" : "blur", Value::undefined());
    e->trusted = true;
    e->set("view", Value::object(windowProxy()));
    e->set("relatedTarget", Value::null());
    dispatch(global_, e);
    if (gained) focusEvents("focus", "focusin");
}

DOMElement* DOMBindings::focusedElement() const {
    DOMElement* focused = nullptr;
    inPage([&] { focused = interactionState().focused; });
    return focused && isConnectedTo(focused, document_) ? focused : nullptr;
}

void DOMBindings::setFocus(DOMElement* element) {
    inPage([&] { moveFocus(element); });
}

void DOMBindings::focusByScript(DOMElement* element) {
    // (the function may be one of another frame's realm)
    DOMBindings* home = bindingsOf(element);
    if (!home) return;
    home->setFocus(element);
    // The frame gets the keyboard, also when the element had focus in it before
    if (home->frameHooks_.focused && home->focusedElement() == element) home->frameHooks_.focused(element);
}

void DOMBindings::moveFocus(DOMElement* element) {
    if (element && (!isFocusable(element) || !isConnectedTo(element, document_))) return;
    DOMElement* old = focusedElement();
    if (old == element) return;
    if (old) {
        // The page has focus while the old element hears that it lost it
        interactionState().focused = nullptr;
        if (isTextControl(old) && formControlValue(old) != valueAtFocus_) fireEvent(old, "change", true, false);
        fireFocusEvent(old, "blur", element);
        fireFocusEvent(old, "focusout", element);
        // A listener moved focus somewhere else: that move wins
        if (interactionState().focused) return;
    }
    if (!element || !isConnectedTo(element, document_)) return;
    InteractionState& state = interactionState();
    state.focused = state.focusStart = element;
    // (in a frame the focus is on something of its page: that has the ring, not the frame)
    const std::string tag = lower(element->tagName());
    state.focusVisible = tag != "iframe" && tag != "frame" &&
                         (!focusByMouse_ || isTextControl(element) || element->hasAttribute("contenteditable"));
    valueAtFocus_ = formControlValue(element);
    fireFocusEvent(element, "focus", old);
    if (interactionState().focused == element) fireFocusEvent(element, "focusin", old);
}

void DOMBindings::commitFocusedValue() {
    DOMElement* focused = focusedElement();
    if (!focused || !isTextControl(focused) || formControlValue(focused) == valueAtFocus_) return;
    valueAtFocus_ = formControlValue(focused);
    fireEvent(focused, "change", true, false);
}

bool DOMBindings::requestSubmit(DOMElement* form, DOMElement* submitter) {
    if (!form || !isConnectedTo(form, document_)) return false;
    EventObject* e = newEvent(submitEventProto_, "submit", Value::undefined());
    e->bubbles = e->cancelable = true;
    e->trusted = true;
    e->set("submitter", submitter ? wrap(submitter) : Value::null());
    if (!dispatch(wrap(form).asObject(), e)) return false;
    submit(form, submitter);
    return true;
}

void DOMBindings::submit(DOMElement* form, DOMElement* submitter) {
    if (!form || !isConnectedTo(form, document_)) return;
    FormSubmission plan = planFormSubmission(form, submitter);
    if (plan.method == "dialog") return;   // closes a <dialog>: there are none yet
    if (submitHandler_) submitHandler_(plan);
}

bool DOMBindings::resetForm(DOMElement* form) {
    if (!form || !isConnectedTo(form, document_)) return false;
    if (!fireEvent(form, "reset", true, true)) return false;
    resetFormControls(form);
    if (DOMElement* focused = focusedElement(); focused && formOwner(focused) == form) {
        valueAtFocus_ = formControlValue(focused);
    }
    for (DOMElement* control : formControls(form)) {
        if (lower(control->tagName()) == "select") {
            noteSubtreeStyleChange(control);
        } else {
            noteStateChange(control, "value");
            noteStateChange(control, "checked");
        }
    }
    return true;
}

bool DOMBindings::dispatch(Object* target, EventObject* e) {
    // Listeners and handlers run scripts: the event (and through it the
    // path) and the target are roots while it is dispatched
    GCRoot<EventObject> rootedEvent(e);
    GCRoot<Object> rootedTarget(target);
    if (e->dispatching) {
        throwDOMException("InvalidStateError", "Failed to execute 'dispatchEvent' on 'EventTarget': The event is already being dispatched.");
    }
    e->dispatching = true;
    e->target = shown(target);
    e->gcWrite(e->target);
    // window.event while its listeners run
    struct CurrentEvent {
        EventObject*& slot;
        EventObject* outer;
        ~CurrentEvent() { slot = outer; }
    } current{currentEvent_, currentEvent_};
    currentEvent_ = e;

    // The path: the target, its ancestors that can have listeners (wrapped,
    // or with an on<type> attribute), and the window above a connected node.
    // A slotted node's parent is its slot; a composed event goes on from a
    // shadow root to its host (UI events the browser fires are composed).
    static const std::unordered_set<std::string> kNotComposed = {
        "load", "error", "abort", "change", "submit", "reset", "scroll", "select", "toggle", "slotchange",
        "readystatechange", "DOMContentLoaded", "invalid", "cancel", "close"};
    const bool composed = e->composed || (e->trusted && !kNotComposed.count(e->type));
    e->pathComposed = composed;
    auto eventParent = [composed](DOMNode* n) { return eventParentOf(n, composed); };
    std::vector<Object*> path{target};
    std::vector<DOMNode*> pathNodes{nullptr};
    DOMNode* targetNode = nullptr;
    if (auto* w = dynamic_cast<NodeWrapper*>(target); w && w->node) {
        targetNode = w->node;
        pathNodes[0] = w->node;
        const std::string attr = "on" + e->type;
        DOMNode* root = w->node;
        for (DOMNode* p = eventParent(w->node); p; p = eventParent(p)) {
            root = p;
            DOMElement* el = asElement(p);
            if (p->binding() || (el && el->hasAttribute(attr))) {
                path.push_back(wrap(p).asObject());
                pathNodes.push_back(p);
            }
        }
        if (document_ && root == document_ && e->type != "load") {
            path.push_back(global_);
            pathNodes.push_back(document_);
        }
    }
    e->path = path;
    for (const Object* o : path) e->gcWrite(o);
    // Retargeting (DOM §4.8): only when the target is in a shadow tree
    e->pathTargets.assign(path.size(), e->target);
    if (targetNode && asShadowRoot(treeRoot(targetNode))) {
        auto inclusiveAncestor = [](const DOMNode* ancestor, const DOMNode* node) {
            for (const DOMNode* n = node; n;) {
                if (n == ancestor) return true;
                const DOMShadowRoot* shadow = asShadowRoot(n);
                n = shadow ? shadow->host() : n->parentNode();
            }
            return false;
        };
        for (size_t i = 1; i < path.size(); i++) {
            DOMNode* t = targetNode;
            while (DOMShadowRoot* shadow = asShadowRoot(treeRoot(t))) {
                if (inclusiveAncestor(shadow, pathNodes[i])) break;
                t = shadow->host();
            }
            if (t != targetNode) {
                e->pathTargets[i] = wrap(t);
                e->gcWrite(e->pathTargets[i]);
            }
        }
    }

    const Value originalTarget = e->target;
    auto isTargetAt = [&](size_t i) { return e->pathTargets[i].isObject() && e->pathTargets[i].asObject() == shown(path[i]).asObject(); };
    for (size_t i = path.size(); i-- > 1 && !e->stopped;) {
        // A host whose shadow tree the event came from is a target too
        e->phase = isTargetAt(i) ? 2 : 1;
        e->target = e->pathTargets[i];
        invokeListeners(path[i], e, true);
    }
    e->target = originalTarget;
    if (!e->stopped) {
        e->phase = 2;
        invokeListeners(path[0], e, true);
        if (!e->stopped) invokeListeners(path[0], e, false);
    }
    {
        for (size_t i = 1; i < path.size() && !e->stopped; i++) {
            if (!e->bubbles && !isTargetAt(i)) continue;
            e->phase = isTargetAt(i) ? 2 : 3;
            e->target = e->pathTargets[i];
            invokeListeners(path[i], e, false);
        }
    }
    // After dispatch the event shows its original target (a node in a
    // shadow tree is hidden once more only by retargeting above)
    e->target = originalTarget;
    e->pathTargets.clear();

    e->phase = 0;
    e->currentTarget = Value::null();
    e->path.clear();
    e->dispatching = false;
    e->stopped = e->stoppedImmediately = false;
    return !e->canceled;
}

void DOMBindings::invokeListeners(Object* target, EventObject* e, bool capturePhase) {
    const Value self = shown(target);
    e->currentTarget = self;
    e->gcWrite(self);
    auto* et = dynamic_cast<EventTargetObject*>(target);
    if (et && !et->listeners.empty()) {
        // Listeners added while this runs wait for the next event
        std::vector<std::shared_ptr<Listener>> listeners = et->listeners;
        for (const auto& l : listeners) {
            if (e->stoppedImmediately) return;
            if (l->removed || l->type != e->type || l->capture != capturePhase) continue;
            if (signalAborted(vm_, l->signal)) {
                l->removed = true;
                et->listeners.erase(std::remove(et->listeners.begin(), et->listeners.end(), l), et->listeners.end());
                continue;
            }
            if (l->once) {
                l->removed = true;
                et->listeners.erase(std::remove(et->listeners.begin(), et->listeners.end(), l), et->listeners.end());
            }
            e->inPassiveListener = l->passive;
            try {
                if (isFunction(l->callback)) {
                    vm_->call(static_cast<Function*>(l->callback.asObject()), self, {Value::object(e)});
                } else {
                    Value handle = vm_->getMember(l->callback, "handleEvent");
                    if (isFunction(handle)) {
                        vm_->call(static_cast<Function*>(handle.asObject()), l->callback, {Value::object(e)});
                    }
                }
            } catch (const ThrownException& ex) {
                reportException(ex);
            } catch (const JSError& ex) {
                reportException(ex);
            }
            e->inPassiveListener = false;
        }
    }
    if (!capturePhase && !e->stoppedImmediately) callHandler(target, e, capturePhase);
}

// The on<type> handler: a function property (el.onclick = fn), else the
// element's on<type> attribute compiled to a function. Returning false
// cancels the event.
void DOMBindings::callHandler(Object* target, EventObject* e, bool) {
    const std::string name = "on" + e->type;
    Value handler = Value::undefined();
    if (auto own = target->getOwnPropertyDescriptor(name); own && isFunction(own->value)) handler = own->value;
    if (auto* mql = dynamic_cast<MediaQueryListObject*>(target); mql && handler.isUndefined() && isFunction(mql->onchange)) {
        if (e->type == "change") handler = mql->onchange;
    }
    if (handler.isUndefined() && target == global_) {
        Value global = vm_->getGlobal(name);
        if (isFunction(global)) handler = global;
    }
    if (handler.isUndefined()) {
        // <body onload="..."> and <body onstorage="..."> are the window's handlers
        DOMElement* source = nullptr;
        NodeWrapper* w = dynamic_cast<NodeWrapper*>(target);
        if (w) source = asElement(w->node);
        else if (target == global_ && (e->type == "load" || e->type == "storage") && document_) source = document_->body();
        if (source && source->hasAttribute(name) && compileFunction_) {
            NodeWrapper* holder = w ? w : wrapperOf(source);
            const std::string code = source->getAttribute(name);
            auto& cached = holder->inlineHandlers[name];
            if (cached.first != code || !isFunction(cached.second)) {
                Value fn;
                if (!compileFunction_("(function(event) {\n" + code + "\n})", fn) || !isFunction(fn)) return;
                cached = {code, fn};
                holder->gcWrite(fn);
            }
            handler = cached.second;
        }
    }
    if (!isFunction(handler)) return;
    try {
        // window.onerror for an ErrorEvent (HTML 8.1.8.1, OnErrorEventHandler):
        // called with (message, source, lineno, colno, error); returning
        // true says the error was handled
        if (target == global_ && e->type == "error" && e->prototype() == errorEventProto_) {
            Value result = vm_->call(static_cast<Function*>(handler.asObject()), shown(target),
                                     {e->get("message"), e->get("filename"), e->get("lineno"), e->get("colno"),
                                      e->get("error")});
            if (result.isBoolean() && result.toBoolean() && e->cancelable) e->canceled = true;
            return;
        }
        Value result = vm_->call(static_cast<Function*>(handler.asObject()), shown(target), {Value::object(e)});
        if (result.isBoolean() && !result.toBoolean() && e->cancelable) e->canceled = true;
    } catch (const ThrownException& ex) {
        reportException(ex);
    } catch (const JSError& ex) {
        reportException(ex);
    }
}

void DOMBindings::reportException(const std::exception& ex) {
    // ZEPRA_JS_STACKS=1: the thrown value's stack on stderr
    static const bool printStacks = std::getenv("ZEPRA_JS_STACKS") != nullptr;
    if (printStacks) {
        if (const auto* thrown = dynamic_cast<const ThrownException*>(&ex); thrown && thrown->value().isObject()) {
            Value stack = Zepra::Runtime::dataPropertyOf(thrown->value(), "stack");
            if (stack.isString()) std::cerr << "[JS stack] " << stack.toString() << std::endl;
        }
    }
    const std::string message = std::string("Uncaught ") + ex.what();
    // The page's own error handling comes first (window.onerror, 'error' listeners)
    if (const auto* thrown = dynamic_cast<const ThrownException*>(&ex); thrown && uncaughtHandler_) {
        if (uncaughtHandler_(message, thrown->value(), thrown->muted())) return;
    }
    if (reportError_) reportError_(message);
}

bool DOMBindings::windowListensFor(const std::string& type) const {
    if (!global_) return false;
    if (const auto* et = dynamic_cast<const EventTargetObject*>(global_)) {
        for (const auto& l : et->listeners) {
            if (!l->removed && l->type == type) return true;
        }
    }
    const std::string name = "on" + type;
    if (auto own = global_->getOwnPropertyDescriptor(name); own && isFunction(own->value)) return true;
    return isFunction(vm_->getGlobal(name));
}

Value DOMBindings::shown(Object* target) const {
    return Value::object(target == global_ ? windowProxy() : target);
}

void DOMBindings::markTrusted(Object* event) {
    if (auto* e = dynamic_cast<EventObject*>(event)) e->trusted = true;
}

void DOMBindings::fireMessageEvent(const Value& data, const Value& origin, const Value& source, const Value& ports) {
    EventObject* e = newEvent(messageEventProto_, "message", Value::undefined());
    e->trusted = true;
    e->set("data", data);
    e->set("origin", origin);
    e->set("lastEventId", str(""));
    e->set("source", source);
    e->set("ports", ports);
    dispatch(global_, e);
}

void DOMBindings::setStorageObjects(Object* local, Object* session) {
    localStorage_ = keep(local);
    sessionStorage_ = keep(session);
}

void DOMBindings::rememberStorageEvent() {
    const Value constructor = vm_->getGlobal("StorageEvent");
    const Value proto = constructor.isObject() ? constructor.asObject()->get("prototype") : Value::undefined();
    if (proto.isObject()) storageEventProto_ = keep(proto.asObject());
}

void DOMBindings::fireStorageEvent(const StorageChange& change) {
    const auto text = [](const std::shared_ptr<const std::string>& value) { return value ? str(*value) : Value::null(); };
    Object* area = change.kind == StorageKind::Local ? localStorage_ : sessionStorage_;
    EventObject* e = newEvent(storageEventProto_ ? storageEventProto_ : eventProto_, "storage", Value::undefined());
    e->trusted = true;
    e->set("key", change.cleared ? Value::null() : str(change.key));
    e->set("oldValue", change.cleared ? Value::null() : text(change.oldValue));
    e->set("newValue", change.cleared ? Value::null() : text(change.newValue));
    e->set("url", str(change.url));
    e->set("storageArea", area ? Value::object(area) : Value::null());
    dispatch(global_, e);
}

bool DOMBindings::fireErrorEvent(const std::string& message, const Value& error, const std::string& file,
                                 uint32_t line) {
    // "In error reporting mode": an error thrown by an error handler goes
    // to the console only
    if (reportingError_ || !errorEventProto_ || !windowListensFor("error")) return false;
    reportingError_ = true;
    struct Done {
        bool& flag;
        ~Done() { flag = false; }
    } done{reportingError_};
    try {
        EventObject* e = newEvent(errorEventProto_, "error", Value::undefined());
        e->cancelable = true;
        e->trusted = true;
        e->set("message", str(message));
        e->set("filename", str(file));
        e->set("lineno", Value::number(line));
        e->set("error", error);
        return !dispatch(global_, e);
    } catch (const std::exception&) {
        return false;   // the run was stopped (its limits): the console has the error
    }
}

bool DOMBindings::fireUnhandledRejection(const Value& promise, const Value& reason) {
    if (reportingError_ || !promiseRejectionEventProto_ || !windowListensFor("unhandledrejection")) return false;
    reportingError_ = true;
    struct Done {
        bool& flag;
        ~Done() { flag = false; }
    } done{reportingError_};
    try {
        EventObject* e = newEvent(promiseRejectionEventProto_, "unhandledrejection", Value::undefined());
        e->cancelable = true;
        e->trusted = true;
        e->set("promise", promise);
        e->set("reason", reason);
        return !dispatch(global_, e);
    } catch (const std::exception&) {
        return false;
    }
}

} // namespace Zepra::WebCore
