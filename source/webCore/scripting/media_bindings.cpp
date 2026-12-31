// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

#include "scripting/media_bindings.hpp"
#include "scripting/dom_bindings.hpp"
#include "scripting/script_context.hpp"
#include "browser/dom.hpp"

#include "nxmedia/decoder.h"
#include "nxmedia/media_element.h"

#include "runtime/execution/vm.hpp"
#include "runtime/execution/js_error.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>
#include <mutex>

namespace Zepra::WebCore {

using namespace Zepra::Runtime;
using Args = std::vector<Value>;

namespace {

void method(Object* obj, const char* name, size_t arity, NativeFn fn) {
    PropertyDescriptor desc;
    desc.value = Value::object(createNativeFunction(name, std::move(fn), arity));
    desc.attributes = PropertyAttribute::Writable | PropertyAttribute::Configurable;
    obj->defineProperty(name, desc);
}

Value str(const std::string& s) { return Value::string(Zepra::Runtime::collectable(new String(s))); }

std::string lower(std::string s) {
    for (auto& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\n\r\f");
    if (a == std::string::npos) return {};
    size_t b = s.find_last_not_of(" \t\n\r\f");
    return s.substr(a, b - a + 1);
}

bool isMediaTag(const DOMElement* el, bool* isVideo = nullptr) {
    if (!el) return false;
    std::string t = lower(el->tagName());
    if (isVideo) *isVideo = t == "video";
    return t == "video" || t == "audio";
}

bool connected(const DOMNode* n) {
    while (n) {
        if (n->nodeType() == NodeType::Document) return true;
        n = n->parentNode();
    }
    return false;
}

} // namespace


// ------------------------------------------------------------------ setup

MediaRegistry::MediaRegistry(VM* vm, DOMBindings* dom, TaskRunner runTask)
    : vm_(vm), dom_(dom), runTask_(std::move(runTask)) {
    root_ = new Object();
    if (vm_) vm_->setGlobal("__zepraMediaRoot__", Value::object(root_));
    installNatives();
}

MediaRegistry::~MediaRegistry() {
    for (auto& [el, item] : items_) {
        if (releaseTexture_ && item->paint.textureId) releaseTexture_(item->paint.textureId);
    }
    items_.clear();   // players stop and join their threads
}

nxmedia::MediaElement* MediaRegistry::find(const DOMElement* element) {
    auto it = items_.find(element);
    return it == items_.end() ? nullptr : it->second->media.get();
}

nxmedia::MediaElement* MediaRegistry::ensure(DOMElement* element) {
    if (auto* m = find(element)) return m;
    bool isVideo = false;
    if (!isMediaTag(element, &isVideo) || !dom_) return nullptr;
    auto item = std::make_unique<Item>();
    item->element = element;
    item->id = nextId_++;
    Value w = dom_->wrap(element);
    if (!w.isObject()) return nullptr;
    item->wrapper = w.asObject();
    // a playing element stays alive even when the page drops it (new Audio())
    root_->set("m" + std::to_string(item->id), w);
    item->media = std::make_unique<nxmedia::MediaElement>(
        isVideo, [this](const std::string& url, std::function<void(nxmedia::FetchResult)> done) {
            if (auto stream = streamFor(url)) {
                nxmedia::FetchResult r;
                r.ok = true;
                r.url = url;
                r.stream = std::move(stream);
                done(std::move(r));
            } else if (fetcher_) {
                fetcher_(url, std::move(done));
            } else {
                nxmedia::FetchResult r;
                r.error = "no network in this page";
                done(std::move(r));
            }
        });
    item->media->setDefaultMuted(element->hasAttribute("muted"));
    item->media->setInDocument(connected(element));
    if (tabMuted_) item->media->setTabGain(0.0);
    nxmedia::MediaElement* m = item->media.get();
    Item& ref = *item;
    items_[element] = std::move(item);
    order_.push_back(element);
    syncMarkup(ref);
    return m;
}

void MediaRegistry::forget(const DOMElement* element) {
    auto it = items_.find(element);
    if (it == items_.end()) return;
    if (releaseTexture_ && it->second->paint.textureId) releaseTexture_(it->second->paint.textureId);
    root_->set("m" + std::to_string(it->second->id), Value::undefined());
    if (pipElement_ == element) pipElement_ = nullptr;
    queued_.erase(std::remove_if(queued_.begin(), queued_.end(),
                                 [element](const QueuedEvent& e) { return e.element == element; }),
                  queued_.end());
    items_.erase(it);
    order_.erase(std::remove(order_.begin(), order_.end(), element), order_.end());
}

std::vector<MediaRegistry::Entry> MediaRegistry::elements() {
    std::vector<Entry> out;
    for (const DOMElement* el : order_) {
        auto it = items_.find(el);
        if (it != items_.end()) out.push_back({it->second->element, it->second->media.get()});
    }
    return out;
}

MediaRegistry::PaintState* MediaRegistry::paintState(const DOMElement* element) {
    auto it = items_.find(element);
    return it == items_.end() ? nullptr : &it->second->paint;
}

MediaRegistry::Item* MediaRegistry::itemFor(const Object* wrapper) {
    DOMNode* node = DOMBindings::nodeOf(wrapper);
    auto* el = dynamic_cast<DOMElement*>(node);
    if (!el || !isMediaTag(el)) return nullptr;
    ensure(el);
    auto it = items_.find(el);
    return it == items_.end() ? nullptr : it->second.get();
}

// ------------------------------------------------------------------ markup

void MediaRegistry::syncMarkup(Item& item) {
    DOMElement* el = item.element;
    std::vector<nxmedia::MediaElement::Source> sources;
    bool fromSrc = el->hasAttribute("src");
    if (fromSrc) {
        sources.push_back({trim(el->getAttribute("src")), ""});
    } else {
        for (const auto& child : el->childNodes()) {
            auto* s = dynamic_cast<DOMElement*>(child.get());
            if (!s || lower(s->tagName()) != "source" || !s->hasAttribute("src")) continue;
            sources.push_back({trim(s->getAttribute("src")), trim(s->getAttribute("type"))});
        }
    }
    item.media->setAutoplay(el->hasAttribute("autoplay"));
    item.media->setAutoplayAllowed(mayPlay(*item.media));
    item.media->setLoop(el->hasAttribute("loop"));
    item.media->setPreloadNone(lower(trim(el->getAttribute("preload"))) == "none");
    item.media->setSources(sources, fromSrc);
}

void MediaRegistry::scanDocument() {
    if (!vm_) return;
    Value docValue = vm_->getGlobal("document");
    DOMNode* doc = docValue.isObject() ? DOMBindings::nodeOf(docValue.asObject()) : nullptr;
    std::vector<const DOMElement*> seen;
    if (doc) {
        std::vector<DOMNode*> stack{doc};
        while (!stack.empty()) {
            DOMNode* n = stack.back();
            stack.pop_back();
            if (auto* el = dynamic_cast<DOMElement*>(n); el && isMediaTag(el)) {
                ensure(el);
                seen.push_back(el);
            }
            const auto& kids = n->childNodes();
            for (auto it = kids.rbegin(); it != kids.rend(); ++it) stack.push_back(it->get());
        }
    }
    for (auto& [el, item] : items_) {
        bool in = std::find(seen.begin(), seen.end(), el) != seen.end();
        item->media->setInDocument(in);
    }
}

// ------------------------------------------------------------------ pump

void MediaRegistry::dispatch(DOMElement* element, const std::string& type) {
    auto it = items_.find(element);
    if (it == items_.end()) return;
    Value fn = root_->get("dispatch");
    if (!fn.isObject()) return;
    auto* f = dynamic_cast<Function*>(fn.asObject());
    if (!f) return;
    Object* wrapper = it->second->wrapper;
    runTask_([&] { vm_->call(f, Value::undefined(), {Value::object(wrapper), str(type)}); }, "media event");
}

void MediaRegistry::queueEvent(DOMElement* element, const std::string& type) {
    if (items_.count(element)) queued_.push_back({element, type});
}

namespace {
bool soundOn(const nxmedia::MediaElement& m) { return !m.muted() && m.volume() > 0; }
}

bool MediaRegistry::mayPlay(const nxmedia::MediaElement& media) const {
    if (!audiblePolicy_ || !soundOn(media)) return true;
    return policyDuringPump_ >= 0 ? policyDuringPump_ == 1 : audiblePolicy_();
}

bool MediaRegistry::audible() {
    for (auto& [el, item] : items_) {
        const nxmedia::MediaElement& m = *item->media;
        if (m.paused() || m.ended() || !soundOn(m)) continue;
        if (m.readyState() >= nxmedia::MediaElement::HAVE_METADATA && !m.player().info().hasAudio) continue;
        return true;
    }
    return false;
}

bool MediaRegistry::playing() {
    for (auto& [el, item] : items_) {
        if (!item->media->paused() && !item->media->ended()) return true;
    }
    return false;
}

void MediaRegistry::setTabMuted(bool muted) {
    if (muted == tabMuted_) return;
    tabMuted_ = muted;
    for (auto& [el, item] : items_) item->media->setTabGain(muted ? 0.0 : 1.0);
}

void MediaRegistry::notePictureInPicture(DOMElement* element, bool entered, int width, int height) {
    if (entered) {
        if (pipElement_ && pipElement_ != element && pipElement_ != answering_) queueEvent(pipElement_, "leavepictureinpicture");
        pipElement_ = element;
        notePipSize(width, height);
    } else {
        if (pipElement_ != element) return;   // it was not (or no longer is) the page's
        pipElement_ = nullptr;
    }
    if (element != answering_) queueEvent(element, entered ? "enterpictureinpicture" : "leavepictureinpicture");
}

void MediaRegistry::pump() {
    uint64_t v = domMutationVersion();
    if (v != scannedVersion_) {
        scannedVersion_ = v;
        scanDocument();
    }
    std::vector<QueuedEvent> queued;
    queued.swap(queued_);
    for (const QueuedEvent& e : queued) {
        auto it = items_.find(e.element);
        if (it != items_.end()) dispatch(it->second->element, e.type);
    }
    // Sound needs a user gesture: an element the page unmutes without one stops
    const bool soundAllowed = !audiblePolicy_ || audiblePolicy_();
    policyDuringPump_ = soundAllowed ? 1 : 0;   // asked once per pump, not per element
    pumpStreams(false);
    std::vector<const DOMElement*> elements = order_;
    for (const DOMElement* key : elements) {
        auto it = items_.find(key);
        if (it == items_.end()) continue;
        Item* item = it->second.get();
        if (!DOMBindings::nodeOf(item->wrapper)) {   // the node was destroyed
            forget(key);
            continue;
        }
        syncMarkup(*item);
        if (!soundAllowed && !item->media->paused() && soundOn(*item->media)) item->media->pause();
        std::vector<std::string> events = item->media->tick();
        for (const auto& ev : events) {
            if (items_.find(key) == items_.end()) break;   // a listener removed it
            if (ev == "resize") noteSubtreeStyleChange(item->element);   // a video's intrinsic size changed: lay out again
            dispatch(item->element, ev);
        }
    }
    pumpStreams(true);
    policyDuringPump_ = -1;
}

// ------------------------------------------------------------------ natives

void MediaRegistry::installNatives() {
    auto* api = new Object();
    root_->set("api", Value::object(api));
    if (vm_) vm_->setGlobal("__zepraMedia", Value::object(api));

    method(api, "canPlayType", 1, [](Context*, const Args& a) -> Value {
        return str(nxmedia::canPlayType(a.empty() ? std::string() : a[0].toString()));
    });

    installStreamNatives(api);

    method(api, "setDispatcher", 1, [this](Context*, const Args& a) -> Value {
        if (!a.empty()) root_->set("dispatch", a[0]);
        return Value::undefined();
    });

    method(api, "get", 2, [this](Context*, const Args& a) -> Value {
        if (a.size() < 2 || !a[0].isObject()) return Value::undefined();
        Item* item = itemFor(a[0].asObject());
        if (!item) return Value::undefined();
        const nxmedia::MediaElement& m = *item->media;
        const std::string name = a[1].toString();
        if (name == "paused") return Value::boolean(m.paused());
        if (name == "ended") return Value::boolean(m.ended());
        if (name == "seeking") return Value::boolean(m.seeking());
        if (name == "currentTime") return Value::number(m.currentTime());
        if (name == "duration") return Value::number(m.duration());
        if (name == "readyState") return Value::number(m.readyState());
        if (name == "networkState") return Value::number(m.networkState());
        if (name == "volume") return Value::number(m.volume());
        if (name == "muted") return Value::boolean(m.muted());
        if (name == "playbackRate") return Value::number(m.playbackRate());
        if (name == "defaultPlaybackRate") return Value::number(m.defaultPlaybackRate());
        if (name == "currentSrc") return str(m.currentSrc());
        if (name == "errorCode") return Value::number(m.errorCode());
        if (name == "errorMessage") return str(m.errorMessage());
        if (name == "videoWidth") return Value::number(m.videoWidth());
        if (name == "videoHeight") return Value::number(m.videoHeight());
        if (name == "bufferedEnd") return Value::number(m.bufferedEnd());
        if (name == "played" || name == "quality" || name == "buffered" || name == "seekable") {
            // flat [start0, end0, start1, end1, ...] / [total, dropped]
            std::vector<double> flat;
            if (name != "quality") {
                for (auto& r : name == "played" ? m.played() : name == "buffered" ? m.buffered() : m.seekable()) { flat.push_back(r.first); flat.push_back(r.second); }
            } else {
                auto s = m.player().stats();
                flat = {double(s.videoFramesDecoded), double(s.videoFramesDropped)};
            }
            Value arrayCtor = vm_->getGlobal("Array");
            Value arr = vm_->call(static_cast<Function*>(arrayCtor.asObject()), Value::undefined(), {});
            Value push = vm_->getMember(arr, "push");
            for (double d : flat) vm_->call(static_cast<Function*>(push.asObject()), arr, {Value::number(d)});
            return arr;
        }
        return Value::undefined();
    });

    method(api, "set", 3, [this](Context*, const Args& a) -> Value {
        if (a.size() < 3 || !a[0].isObject()) return Value::undefined();
        Item* item = itemFor(a[0].asObject());
        if (!item) return Value::undefined();
        nxmedia::MediaElement& m = *item->media;
        const std::string name = a[1].toString();
        if (name == "currentTime") m.setCurrentTime(a[2].toNumber());
        else if (name == "volume") m.setVolume(a[2].toNumber());
        else if (name == "muted") m.setMuted(a[2].toBoolean());
        else if (name == "playbackRate") m.setPlaybackRate(a[2].toNumber());
        else if (name == "defaultPlaybackRate") m.setDefaultPlaybackRate(a[2].toNumber());
        return Value::undefined();
    });

    method(api, "call", 2, [this](Context*, const Args& a) -> Value {
        if (a.size() < 2 || !a[0].isObject()) return Value::undefined();
        Item* item = itemFor(a[0].asObject());
        if (!item) return str("NotSupportedError");
        nxmedia::MediaElement& m = *item->media;
        const std::string name = a[1].toString();
        syncMarkup(*item);   // a src set just now counts
        if (name == "load") m.load();
        else if (name == "play") return str(mayPlay(m) ? m.play() : std::string("NotAllowedError"));
        else if (name == "pause") m.pause();
        else if (name == "requestPip" || name == "exitPip") {
            const bool enter = name == "requestPip";
            if (!pipHandler_) return str("NotSupportedError");
            if (enter && item->element->hasAttribute("disablepictureinpicture")) return str("InvalidStateError");
            if (enter && m.readyState() == nxmedia::MediaElement::HAVE_NOTHING) return str("InvalidStateError");
            if (enter && pipElement_ == item->element) return str("");
            answering_ = item->element;
            PipAnswer answer = pipHandler_(item->element, enter);
            answering_ = nullptr;
            if (answer.error.empty() && enter) {
                // the page's previous one, if the browser did not say so
                if (pipElement_ && pipElement_ != item->element) queueEvent(pipElement_, "leavepictureinpicture");
                pipElement_ = item->element;
                notePipSize(answer.width, answer.height);
            } else if (answer.error.empty() && pipElement_ == item->element) {
                pipElement_ = nullptr;
            }
            return str(answer.error);
        }
        return str("");
    });

    method(api, "pipEnabled", 0, [this](Context*, const Args&) -> Value { return Value::boolean((bool)pipHandler_); });
    method(api, "pipElement", 0, [this](Context*, const Args&) -> Value {
        auto it = pipElement_ ? items_.find(pipElement_) : items_.end();
        return it == items_.end() ? Value::null() : Value::object(it->second->wrapper);
    });
    method(api, "pipWidth", 0, [this](Context*, const Args&) -> Value { return Value::number(pipWidth_); });
    method(api, "pipHeight", 0, [this](Context*, const Args&) -> Value { return Value::number(pipHeight_); });
}

// ------------------------------------------------------------------ fetching

namespace {
std::mutex g_stashMutex;
std::string g_stashUrl, g_stashBody, g_stashMime;
}

void MediaRegistry::stashResource(const std::string& url, const std::string& body, const std::string& mimeType) {
    std::lock_guard<std::mutex> g(g_stashMutex);
    g_stashUrl = url;
    g_stashBody = body;
    g_stashMime = mimeType;
}

bool MediaRegistry::takeStashed(const std::string& url, std::string& body, std::string& mimeType) {
    std::lock_guard<std::mutex> g(g_stashMutex);
    if (url.empty() || url != g_stashUrl) return false;
    body = g_stashBody;   // kept: the page may load the element again
    mimeType = g_stashMime;
    return true;
}

void ScriptContext::fetchMedia(const std::string& url, std::function<void(nxmedia::FetchResult)> done) {
    // The page of a media file has its bytes already; any other page asks for them
    const auto file = [](const std::string& of) { return of.substr(0, of.find('#')); };
    std::string stashed, stashedType;
    if (file(url) == file(originUrl()) && MediaRegistry::takeStashed(url, stashed, stashedType)) {
        nxmedia::FetchResult r;
        r.ok = true;
        r.status = 200;
        r.url = url;
        r.mimeType = stashedType;
        r.data = std::make_shared<std::vector<uint8_t>>(stashed.begin(), stashed.end());
        done(std::move(r));
        return;
    }
    if (!fetchHandler_) {
        nxmedia::FetchResult r;
        r.error = "no network in this page";
        done(std::move(r));
        return;
    }
    FetchRequest req;
    req.url = url;
    req.initiator = initiatorUrl();
    req.pageUrl = originUrl();
    req.media = true;
    req.mode = "no-cors";
    req.credentials = "include";
    fetchHandler_(req, [done = std::move(done)](FetchResponse resp) {
        nxmedia::FetchResult r;
        r.status = resp.status;
        r.url = resp.url;   // (currentSrc: of another origin the URL asked for, not where a redirect went)
        r.error = resp.error;
        r.ok = resp.error.empty() && (resp.status == 0 || (resp.status >= 200 && resp.status < 300));
        for (const auto& [k, v] : resp.headers) {
            std::string key = k;
            for (auto& c : key) c = char(std::tolower(static_cast<unsigned char>(c)));
            if (key == "content-type") r.mimeType = v;
        }
        r.data = std::make_shared<std::vector<uint8_t>>(resp.body.begin(), resp.body.end());
        done(std::move(r));
    });
}

// ------------------------------------------------------------------ JS layer

const char* MediaRegistry::shimSource() {
    return R"JS(
(function () {
  // Kept from here on: a page may put its own class in their place (old
  // polyfills do), and what is made below still has to be the browser's
  var Event = globalThis.Event;
  if (typeof HTMLMediaElement === 'undefined' || typeof __zepraMedia === 'undefined') return;
  var N = __zepraMedia;
  var MP = HTMLMediaElement.prototype;
  var def = function (obj, name, desc) {
    desc.configurable = true;
    desc.enumerable = true;
    Object.defineProperty(obj, name, desc);
  };
  var fn = function (obj, name, f) {
    Object.defineProperty(obj, name, { value: f, writable: true, configurable: true, enumerable: true });
  };
  var hidden = function (obj, name, v) {
    Object.defineProperty(obj, name, { value: v, writable: true, configurable: true, enumerable: false });
  };

  ['NETWORK_EMPTY', 'NETWORK_IDLE', 'NETWORK_LOADING', 'NETWORK_NO_SOURCE'].forEach(function (k, i) {
    Object.defineProperty(MP, k, { value: i, enumerable: true });
    Object.defineProperty(HTMLMediaElement, k, { value: i, enumerable: true });
  });
  ['HAVE_NOTHING', 'HAVE_METADATA', 'HAVE_CURRENT_DATA', 'HAVE_FUTURE_DATA', 'HAVE_ENOUGH_DATA'].forEach(function (k, i) {
    Object.defineProperty(MP, k, { value: i, enumerable: true });
    Object.defineProperty(HTMLMediaElement, k, { value: i, enumerable: true });
  });

  // TimeRanges
  var TimeRanges = function TimeRanges() { throw new TypeError('Illegal constructor'); };
  var rangeIndex = function (r, i, what) {
    i = Number(i) >>> 0;
    if (i >= r.length) throw new DOMException("Failed to execute '" + what + "' on 'TimeRanges': The index provided (" + i + ") is greater than or equal to the maximum bound (" + r.length + ").", 'IndexSizeError');
    return i;
  };
  fn(TimeRanges.prototype, 'start', function (i) { return this.__zepraRanges[2 * rangeIndex(this, i, 'start')]; });
  fn(TimeRanges.prototype, 'end', function (i) { return this.__zepraRanges[2 * rangeIndex(this, i, 'end') + 1]; });
  var ranges = function (flat) {
    var r = Object.create(TimeRanges.prototype);
    hidden(r, '__zepraRanges', flat);
    Object.defineProperty(r, 'length', { value: flat.length / 2, enumerable: true });
    return r;
  };
  if (typeof window.TimeRanges === 'undefined') __zepraDefineGlobal('TimeRanges', TimeRanges);

  // the element's MediaError: the same object until the error changes
  var mediaError = function (el) {
    var code = N.get(el, 'errorCode');
    if (!code) return null;
    var e = el.__zepraMediaError;
    if (!e || e.code !== code) {
      e = Object.create(typeof MediaError === 'function' ? MediaError.prototype : Object.prototype);
      Object.defineProperty(e, 'code', { value: code, enumerable: true });
      Object.defineProperty(e, 'message', { value: N.get(el, 'errorMessage'), enumerable: true });
      hidden(el, '__zepraMediaError', e);
    }
    return e;
  };

  ['paused', 'ended', 'seeking', 'duration', 'readyState', 'networkState', 'currentSrc'].forEach(function (k) {
    def(MP, k, { get: function () { return N.get(this, k); } });
  });
  def(MP, 'error', { get: function () { return mediaError(this); } });
  def(MP, 'buffered', { get: function () { return ranges(N.get(this, 'buffered')); } });
  def(MP, 'seekable', { get: function () { return ranges(N.get(this, 'seekable')); } });
  N.ranges = ranges;   // for SourceBuffer.buffered
  def(MP, 'played', { get: function () { return ranges(N.get(this, 'played')); } });
  ['currentTime', 'playbackRate', 'defaultPlaybackRate'].forEach(function (k) {
    def(MP, k, {
      get: function () { return N.get(this, k); },
      set: function (v) {
        v = Number(v);
        if (!isFinite(v)) throw new TypeError("Failed to set the '" + k + "' property on 'HTMLMediaElement': The provided double value is non-finite.");
        N.set(this, k, v);
      }
    });
  });
  def(MP, 'volume', {
    get: function () { return N.get(this, 'volume'); },
    set: function (v) {
      v = Number(v);
      if (!(v >= 0 && v <= 1)) throw new DOMException("Failed to set the 'volume' property on 'HTMLMediaElement': The volume provided (" + v + ") is outside the range [0, 1].", 'IndexSizeError');
      N.set(this, 'volume', v);
    }
  });
  def(MP, 'muted', { get: function () { return N.get(this, 'muted'); }, set: function (v) { N.set(this, 'muted', !!v); } });
  def(MP, 'defaultMuted', {
    get: function () { return this.hasAttribute('muted'); },
    set: function (v) { if (v) this.setAttribute('muted', ''); else this.removeAttribute('muted'); }
  });
  var reflect = function (name, attr, fallback) {
    if (Object.getOwnPropertyDescriptor(MP, name)) return;
    def(MP, name, {
      get: function () { return this.hasAttribute(attr) ? this.getAttribute(attr) : fallback; },
      set: function (v) { if (v === null && fallback === null) this.removeAttribute(attr); else this.setAttribute(attr, String(v)); }
    });
  };
  reflect('preload', 'preload', 'metadata');
  reflect('crossOrigin', 'crossorigin', null);
  ['src', 'autoplay', 'loop', 'controls'].forEach(function (k) {
    if (Object.getOwnPropertyDescriptor(MP, k)) return;
    if (k === 'src') reflect('src', 'src', '');
    else def(MP, k, {
      get: function () { return this.hasAttribute(k); },
      set: function (v) { if (v) this.setAttribute(k, ''); else this.removeAttribute(k); }
    });
  });
  def(MP, 'srcObject', {
    get: function () { return this.__zepraSrcObject || null; },
    set: function (v) { hidden(this, '__zepraSrcObject', v); }   // MediaStream/MediaSource: not supported
  });
  def(MP, 'preservesPitch', {
    get: function () { return this.__zepraPreservesPitch !== false; },
    set: function (v) { hidden(this, '__zepraPreservesPitch', !!v); }
  });
  def(MP, 'sinkId', { get: function () { return ''; } });
  ['textTracks', 'audioTracks', 'videoTracks'].forEach(function (k) {
    def(MP, k, {
      get: function () {
        var key = '__zepra_' + k;
        if (!this[key]) {
          var list = [];
          list.addEventListener = function () {};
          list.removeEventListener = function () {};
          list.getTrackById = function () { return null; };
          hidden(this, key, list);
        }
        return this[key];
      }
    });
  });

  fn(MP, 'canPlayType', function (type) { return N.canPlayType(String(type)); });
  fn(MP, 'load', function () { N.call(this, 'load'); });
  fn(MP, 'play', function () {
    var el = this;
    var wasPaused = N.get(el, 'paused');
    var r = N.call(el, 'play');
    if (r) return Promise.reject(new DOMException(
      r === 'NotSupportedError' ? 'The element has no supported sources.'
      : r === 'NotAllowedError' ? "play() failed because the user didn't interact with the document first."
      : 'play() failed.', r));
    if (!wasPaused) return Promise.resolve();
    return new Promise(function (resolve, reject) {
      if (!el.__zepraPlayPromises) hidden(el, '__zepraPlayPromises', []);
      el.__zepraPlayPromises.push([resolve, reject]);
    });
  });
  fn(MP, 'pause', function () { N.call(this, 'pause'); });
  fn(MP, 'fastSeek', function (t) { this.currentTime = t; });
  fn(MP, 'getStartDate', function () { return new Date(NaN); });
  fn(MP, 'setSinkId', function () { return Promise.resolve(); });
  fn(MP, 'captureStream', function () { throw new DOMException('captureStream is not supported', 'NotSupportedError'); });
  fn(MP, 'addTextTrack', function (kind, label, language) {
    var t = { kind: kind, label: label || '', language: language || '', mode: 'hidden', cues: [], activeCues: [],
              addCue: function (c) { this.cues.push(c); }, removeCue: function () {},
              addEventListener: function () {}, removeEventListener: function () {} };
    this.textTracks.push(t);
    return t;
  });

  // Picture-in-picture: one window per page, opened by the browser
  var pipMessages = {
    NotAllowedError: 'Picture-in-Picture requires a user gesture.',
    NotSupportedError: 'Picture-in-Picture is not available.',
    InvalidStateError: 'The video cannot enter Picture-in-Picture now.'
  };
  var PictureInPictureWindow = function PictureInPictureWindow() { throw new TypeError('Illegal constructor'); };
  def(PictureInPictureWindow.prototype, 'width', { get: function () { return N.pipElement() ? N.pipWidth() : 0; } });
  def(PictureInPictureWindow.prototype, 'height', { get: function () { return N.pipElement() ? N.pipHeight() : 0; } });
  hidden(PictureInPictureWindow.prototype, 'onresize', null);
  fn(PictureInPictureWindow.prototype, 'addEventListener', function () {});
  fn(PictureInPictureWindow.prototype, 'removeEventListener', function () {});
  var currentPipWindow = null;
  var pipWindow = function () {
    if (!currentPipWindow) currentPipWindow = Object.create(PictureInPictureWindow.prototype);
    return currentPipWindow;
  };
  var pipEvent = function (el, type, win) {
    var e = new Event(type, { bubbles: true });
    Object.defineProperty(e, 'pictureInPictureWindow', { value: win, enumerable: true });
    el.dispatchEvent(e);
  };
  if (typeof window.PictureInPictureWindow === 'undefined') __zepraDefineGlobal('PictureInPictureWindow', PictureInPictureWindow);
  var DP = typeof Document !== 'undefined' ? Document.prototype : Object.getPrototypeOf(document);
  def(DP, 'pictureInPictureEnabled', { get: function () { return N.pipEnabled(); } });
  def(DP, 'pictureInPictureElement', { get: function () { return N.pipElement(); } });
  fn(DP, 'exitPictureInPicture', function () {
    var el = N.pipElement();
    if (!el) return Promise.reject(new DOMException('There is no Picture-in-Picture element in this document.', 'InvalidStateError'));
    var r = N.call(el, 'exitPip');
    if (r) return Promise.reject(new DOMException(pipMessages[r] || 'Picture-in-Picture failed.', r));
    pipEvent(el, 'leavepictureinpicture', pipWindow());
    return Promise.resolve();
  });

  if (typeof HTMLVideoElement !== 'undefined') {
    var VP = HTMLVideoElement.prototype;
    def(VP, 'videoWidth', { get: function () { return N.get(this, 'videoWidth'); } });
    def(VP, 'videoHeight', { get: function () { return N.get(this, 'videoHeight'); } });
    if (!Object.getOwnPropertyDescriptor(VP, 'poster')) {
      def(VP, 'poster', { get: function () { return this.getAttribute('poster') || ''; }, set: function (v) { this.setAttribute('poster', String(v)); } });
    }
    def(VP, 'playsInline', {
      get: function () { return this.hasAttribute('playsinline'); },
      set: function (v) { if (v) this.setAttribute('playsinline', ''); else this.removeAttribute('playsinline'); }
    });
    def(VP, 'disablePictureInPicture', {
      get: function () { return this.hasAttribute('disablepictureinpicture'); },
      set: function (v) { if (v) this.setAttribute('disablepictureinpicture', ''); else this.removeAttribute('disablepictureinpicture'); }
    });
    fn(VP, 'getVideoPlaybackQuality', function () {
      var q = N.get(this, 'quality') || [0, 0];
      return { creationTime: performance.now(), totalVideoFrames: q[0], droppedVideoFrames: q[1], corruptedVideoFrames: 0 };
    });
    fn(VP, 'requestPictureInPicture', function () {
      var r = N.call(this, 'requestPip');
      if (r) return Promise.reject(new DOMException(pipMessages[r] || 'Picture-in-Picture failed.', r));
      var win = pipWindow();
      pipEvent(this, 'enterpictureinpicture', win);
      return Promise.resolve(win);
    });
    fn(VP, 'requestVideoFrameCallback', function (cb) {
      var el = this;
      return requestAnimationFrame(function (now) {
        cb(now, { presentationTime: now, expectedDisplayTime: now, width: el.videoWidth, height: el.videoHeight,
                  mediaTime: el.currentTime, presentedFrames: (N.get(el, 'quality') || [0])[0], processingDuration: 0 });
      });
    });
    fn(VP, 'cancelVideoFrameCallback', function (id) { cancelAnimationFrame(id); });
  }

  // Events from the player, and the play() promises they settle
  var settle = function (el, ok, name, message) {
    var list = el.__zepraPlayPromises;
    if (!list || !list.length) return;
    hidden(el, '__zepraPlayPromises', []);
    list.forEach(function (p) { if (ok) p[0](); else p[1](new DOMException(message, name)); });
  };
  N.setDispatcher(function (el, type) {
    if (type === 'enterpictureinpicture' || type === 'leavepictureinpicture') { pipEvent(el, type, pipWindow()); return; }
    el.dispatchEvent(new Event(type));
    if (type === 'playing') settle(el, true);
    else if (type === 'pause') settle(el, false, 'AbortError', 'The play() request was interrupted by a call to pause().');
    else if (type === 'emptied') settle(el, false, 'AbortError', 'The play() request was interrupted by a new load request.');
    else if (type === 'error') settle(el, false, 'NotSupportedError', 'Failed to load because no supported source was found.');
  });
})();
)JS";
}

} // namespace Zepra::WebCore
