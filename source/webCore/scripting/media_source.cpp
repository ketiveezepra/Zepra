// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// Media Source Extensions: MediaSource, SourceBuffer and SourceBufferList
// over nxmedia::StreamSource. The script layer keeps the objects, their
// states and events; the bytes go straight to the source.

#include "scripting/media_bindings.hpp"

#include "builtins/data_view.hpp"
#include "builtins/typed_array.hpp"
#include "nxmedia/media_element.h"
#include "nxmedia/stream_source.h"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"

#include <cctype>
#include <cmath>
#include <utility>

namespace Zepra::WebCore {

using namespace Zepra::Runtime;
using Args = std::vector<Value>;
using nxmedia::StreamSource;

namespace {

void method(Object* obj, const char* name, size_t arity, NativeFn fn) {
    PropertyDescriptor desc;
    desc.value = Value::object(createNativeFunction(name, std::move(fn), arity));
    desc.attributes = PropertyAttribute::Writable | PropertyAttribute::Configurable;
    obj->defineProperty(name, desc);
}

Value str(const std::string& s) { return Value::string(Zepra::Runtime::collectable(new String(s))); }

/// The bytes of an ArrayBuffer or a view of one
bool bytesOf(const Value& v, const uint8_t*& data, size_t& size) {
    if (!v.isObject()) return false;
    Object* o = v.asObject();
    if (auto* typed = dynamic_cast<Builtins::TypedArrayObject*>(o)) {
        data = typed->data();
        size = typed->byteLength();
        return true;
    }
    if (auto* buffer = dynamic_cast<Builtins::ArrayBufferObject*>(o)) {
        data = buffer->data();
        size = buffer->byteLength();
        return true;
    }
    if (auto* view = dynamic_cast<Builtins::DataViewObject*>(o)) {
        if (!view->buffer()) return false;
        data = view->buffer()->data() + view->byteOffset();
        size = view->byteLength();
        return true;
    }
    return false;
}

} // namespace

std::shared_ptr<StreamSource> MediaRegistry::streamFor(const std::string& url) const {
    auto it = streamUrls_.find(url);
    if (it == streamUrls_.end()) return nullptr;
    auto stream = streams_.find(it->second);
    // One element at a time: an attached source cannot be attached again
    if (stream == streams_.end() || stream->second->state() != StreamSource::State::Closed) return nullptr;
    return stream->second;
}

// The sources' own events, to the script layer
// (and, once elements have looked at their src, let go of revoked URLs)
void MediaRegistry::pumpStreams(bool elementsLoaded) {
    std::vector<std::pair<int, std::string>> events;
    if (elementsLoaded) for (const std::string& url : std::exchange(revokedStreamUrls_, {})) {
        auto it = streamUrls_.find(url);
        if (it == streamUrls_.end()) continue;
        events.push_back({it->second, "revoked"});
        streamUrls_.erase(it);
    }
    for (auto& [id, stream] : streams_) {
        for (auto& e : stream->takeEvents()) events.push_back({id, std::move(e)});
    }
    for (const auto& [id, type] : events) {
        Value fn = root_->get("streamDispatch");
        auto* f = fn.isObject() ? dynamic_cast<Function*>(fn.asObject()) : nullptr;
        if (!f) return;
        const Value stream = Value::number(id);
        const std::string name = type;
        runTask_([&] { vm_->call(f, Value::undefined(), {stream, str(name)}); }, "media source event");
    }
}

void MediaRegistry::installStreamNatives(Object* api) {
    auto streamOf = [this](const Args& a) -> StreamSource* {
        if (a.empty()) return nullptr;
        auto it = streams_.find(int(a[0].toNumber()));
        return it == streams_.end() ? nullptr : it->second.get();
    };
    auto array = [this](const nxmedia::TimeRangeList& ranges) -> Value {
        Value ctor = vm_->getGlobal("Array");
        Value arr = vm_->call(static_cast<Function*>(ctor.asObject()), Value::undefined(), {});
        Value push = vm_->getMember(arr, "push");
        for (const auto& [from, to] : ranges) {
            vm_->call(static_cast<Function*>(push.asObject()), arr, {Value::number(from), Value::number(to)});
        }
        return arr;
    };

    method(api, "streamDispatcher", 1, [this](Context*, const Args& a) -> Value {
        if (!a.empty()) root_->set("streamDispatch", a[0]);
        return Value::undefined();
    });
    method(api, "streamSupported", 1, [](Context*, const Args& a) -> Value {
        return Value::boolean(!a.empty() && nxmedia::streamTypeSupported(a[0].toString()));
    });
    method(api, "streamNew", 0, [this](Context*, const Args&) -> Value {
        int id = nextStream_++;
        streams_[id] = std::make_shared<StreamSource>();
        return Value::number(id);
    });
    method(api, "streamUrl", 2, [this](Context*, const Args& a) -> Value {
        if (a.size() >= 2) streamUrls_[a[1].toString()] = int(a[0].toNumber());
        return Value::undefined();
    });
    method(api, "streamRevoke", 1, [this](Context*, const Args& a) -> Value {
        // Pages revoke the URL right after setting it as src, and elements
        // look at src in the next pump(): it stays good until then
        if (!a.empty() && streamUrls_.count(a[0].toString())) revokedStreamUrls_.push_back(a[0].toString());
        return Value::undefined();
    });
    // Whether an element has the source, or is about to
    method(api, "streamHeld", 1, [this](Context*, const Args& a) -> Value {
        auto it = a.empty() ? streams_.end() : streams_.find(int(a[0].toNumber()));
        if (it == streams_.end()) return Value::boolean(false);
        for (const std::string& url : revokedStreamUrls_) {
            auto named = streamUrls_.find(url);
            if (named != streamUrls_.end() && named->second == it->first) return Value::boolean(true);
        }
        return Value::boolean(it->second.use_count() > 1);
    });
    method(api, "streamDuration", 2, [streamOf](Context*, const Args& a) -> Value {
        StreamSource* s = streamOf(a);
        if (!s) return Value::number(std::nan(""));
        if (a.size() > 1 && !a[1].isUndefined()) s->setDuration(a[1].toNumber());
        return Value::number(s->duration());
    });
    method(api, "streamEnd", 2, [this, streamOf](Context*, const Args& a) -> Value {
        StreamSource* s = streamOf(a);
        if (!s) return Value::undefined();
        const std::string error = a.size() > 1 && !a[1].isUndefined() ? a[1].toString() : "";
        s->end();
        if (error.empty()) return Value::undefined();
        for (auto& [element, item] : items_) {
            if (item->media->stream() != s) continue;
            const bool network = error == "network";
            item->media->streamFailed(network ? nxmedia::MediaElement::MEDIA_ERR_NETWORK : nxmedia::MediaElement::MEDIA_ERR_DECODE,
                                      network ? "The page could not load the media" : "The media data could not be decoded");
        }
        return Value::undefined();
    });
    method(api, "streamReopen", 1, [streamOf](Context*, const Args& a) -> Value {
        if (StreamSource* s = streamOf(a)) s->reopen();
        return Value::undefined();
    });
    method(api, "bufferAdd", 2, [streamOf](Context*, const Args& a) -> Value {
        StreamSource* s = streamOf(a);
        if (!s || a.size() < 2) return Value::number(0);
        std::string type = a[1].toString();
        for (char& c : type) c = char(std::tolower(static_cast<unsigned char>(c)));
        return Value::number(s->addBuffer(type.find("/webm") != std::string::npos));
    });
    method(api, "bufferDrop", 2, [streamOf](Context*, const Args& a) -> Value {
        StreamSource* s = streamOf(a);
        if (s && a.size() > 1) s->removeBuffer(int(a[1].toNumber()));
        return Value::undefined();
    });
    method(api, "bufferAppend", 3, [streamOf](Context*, const Args& a) -> Value {
        StreamSource* s = streamOf(a);
        const uint8_t* data = nullptr;
        size_t size = 0;
        if (!s || a.size() < 3 || !bytesOf(a[2], data, size)) return str("type");
        switch (s->append(int(a[1].toNumber()), data, size)) {
        case StreamSource::Append::Quota: return str("quota");
        case StreamSource::Append::BadData: return str("decode");
        case StreamSource::Append::Ok: break;
        }
        return str("");
    });
    method(api, "bufferRemove", 4, [streamOf](Context*, const Args& a) -> Value {
        StreamSource* s = streamOf(a);
        if (s && a.size() > 3) s->remove(int(a[1].toNumber()), a[2].toNumber(), a[3].toNumber());
        return Value::undefined();
    });
    method(api, "bufferAbort", 2, [streamOf](Context*, const Args& a) -> Value {
        StreamSource* s = streamOf(a);
        if (s && a.size() > 1) s->resetParser(int(a[1].toNumber()));
        return Value::undefined();
    });
    method(api, "bufferRanges", 2, [streamOf, array](Context*, const Args& a) -> Value {
        StreamSource* s = streamOf(a);
        return array(s && a.size() > 1 ? s->buffered(int(a[1].toNumber())) : nxmedia::TimeRangeList());
    });
    method(api, "bufferOffset", 2, [streamOf](Context*, const Args& a) -> Value {
        StreamSource* s = streamOf(a);
        return Value::number(s && a.size() > 1 ? s->settings(int(a[1].toNumber())).timestampOffset : 0);
    });
    // (stream, buffer, offset, window start, window end, sequence mode)
    method(api, "bufferSettings", 6, [streamOf](Context*, const Args& a) -> Value {
        StreamSource* s = streamOf(a);
        if (!s || a.size() < 6) return Value::undefined();
        StreamSource::Settings settings;
        settings.timestampOffset = a[2].toNumber();
        settings.windowStart = a[3].toNumber();
        settings.windowEnd = a[4].toNumber();
        settings.sequence = a[5].toBoolean();
        s->setSettings(int(a[1].toNumber()), settings);
        return Value::undefined();
    });
}

const char* MediaRegistry::streamShimSource() {
    return R"JS(
(function () {
  // Kept from here on: a page may put its own class in their place (old
  // polyfills do), and what is made below still has to be the browser's
  var EventTarget = globalThis.EventTarget, Event = globalThis.Event;
  if (typeof __zepraMedia === 'undefined' || typeof EventTarget !== 'function' || typeof window.MediaSource !== 'undefined') return;
  var N = __zepraMedia;
  var KEY = {};                 // only this file constructs SourceBuffers
  var state = new WeakMap();    // the private fields of each object
  var live = {};                // MediaSource by id, while a URL or an element can reach it
  var S = function (o) {
    var s = state.get(o);
    if (!s) throw new TypeError('Illegal invocation');
    return s;
  };
  var fail = function (name, message) { throw new DOMException(message, name); };
  var later = function (f) { setTimeout(f, 0); };
  var fire = function (target, type) { target.dispatchEvent(new Event(type)); };
  var handlers = function (C, types) {
    types.forEach(function (type) {
      Object.defineProperty(C.prototype, 'on' + type, {
        configurable: true, enumerable: true,
        get: function () { return S(this)['on' + type] || null; },
        set: function (f) {
          var s = S(this);
          if (!s['wired' + type]) {
            s['wired' + type] = true;
            this.addEventListener(type, function (e) { var h = s['on' + type]; if (typeof h === 'function') h.call(this, e); });
          }
          s['on' + type] = typeof f === 'function' ? f : null;
        }
      });
    });
  };

  class SourceBufferList extends EventTarget {
    constructor(key) {
      super();
      if (key !== KEY) throw new TypeError('Illegal constructor');
      state.set(this, { list: [] });
    }
    get length() { return S(this).list.length; }
    [Symbol.iterator]() { return S(this).list[Symbol.iterator](); }
  }
  handlers(SourceBufferList, ['addsourcebuffer', 'removesourcebuffer']);
  var changeList = function (list, add, buffer) {
    var items = S(list).list, had = items.length;
    if (add) items.push(buffer);
    else items.splice(items.indexOf(buffer), 1);
    for (var i = 0; i < Math.max(had, items.length); i++) {
      if (i < items.length) Object.defineProperty(list, i, { value: items[i], configurable: true, enumerable: true });
      else delete list[i];
    }
    later(function () { fire(list, add ? 'addsourcebuffer' : 'removesourcebuffer'); });
  };

  class SourceBuffer extends EventTarget {
    constructor(key, source, id, type) {
      super();
      if (key !== KEY) throw new TypeError('Illegal constructor');
      state.set(this, { source: source, id: id, type: type, updating: false, turn: 0, offset: 0, from: 0, to: Infinity, mode: 'segments' });
    }
    get updating() { return S(this).updating; }
    get buffered() { return N.ranges(N.bufferRanges(S(attached(this).source).id, S(this).id)); }
    get mode() { return S(this).mode; }
    set mode(v) {
      if (v !== 'segments' && v !== 'sequence') return;
      idle(this).mode = v;
      apply(this);
    }
    get timestampOffset() {
      var s = S(this);
      if (s.source && s.mode === 'sequence') s.offset = N.bufferOffset(S(s.source).id, s.id);
      return s.offset;
    }
    set timestampOffset(v) {
      v = Number(v);
      if (!isFinite(v)) throw new TypeError('The provided double value is non-finite.');
      var s = idle(this);
      s.offset = v;
      reopen(s);
      apply(this);
    }
    get appendWindowStart() { return S(this).from; }
    set appendWindowStart(v) {
      var s = idle(this);
      v = Number(v);
      if (!(v >= 0 && v < s.to)) throw new TypeError('The append window start is out of range.');
      s.from = v;
      apply(this);
    }
    get appendWindowEnd() { return S(this).to; }
    set appendWindowEnd(v) {
      var s = idle(this);
      v = Number(v);
      if (!(v > s.from)) throw new TypeError('The append window end is out of range.');
      s.to = v;
      apply(this);
    }
    appendBuffer(data) {
      if (!(data instanceof ArrayBuffer) && !ArrayBuffer.isView(data)) {
        throw new TypeError("Failed to execute 'appendBuffer' on 'SourceBuffer': parameter 1 is not of type 'BufferSource'.");
      }
      var s = idle(this), self = this;
      reopen(s);
      var r = N.bufferAppend(S(s.source).id, s.id, data);
      if (r === 'quota') fail('QuotaExceededError', 'The SourceBuffer is full, and cannot free space to append additional buffers.');
      update(this, function () {
        if (!r) return 'update';
        N.bufferAbort(S(s.source).id, s.id);
        later(function () { if (s.source && S(s.source).readyState === 'open') endStream(s.source, 'decode'); });
        return 'error';
      });
    }
    remove(start, end) {
      start = Number(start);
      end = Number(end);
      var s = idle(this), d = s.source.duration;
      if (isNaN(d) || !(start >= 0 && start <= d)) throw new TypeError('The start of the range to remove is out of range.');
      if (!(end > start)) throw new TypeError('The end of the range to remove is not after its start.');
      reopen(s);
      update(this, function () {
        N.bufferRemove(S(s.source).id, s.id, start, end);
        return 'update';
      });
    }
    abort() {
      var s = attached(this);
      if (S(s.source).readyState !== 'open') fail('InvalidStateError', "The parent media source is not in the 'open' state.");
      N.bufferAbort(S(s.source).id, s.id);
      if (s.updating) {
        s.updating = false;
        s.turn++;
        var self = this;
        later(function () { fire(self, 'abort'); fire(self, 'updateend'); });
      }
      s.from = 0;
      s.to = Infinity;
      apply(this);
    }
    changeType(type) {
      type = String(type);
      if (!type) throw new TypeError('The type provided is empty.');
      var s = idle(this);
      if (!N.streamSupported(type)) fail('NotSupportedError', "The type provided ('" + type + "') is not supported.");
      if (/\/webm/i.test(type) !== /\/webm/i.test(s.type)) fail('NotSupportedError', 'Changing the container is not supported.');
      reopen(s);
      N.bufferAbort(S(s.source).id, s.id);
      s.type = type;
    }
    get audioTracks() { return []; }
    get videoTracks() { return []; }
    get textTracks() { return []; }
  }
  handlers(SourceBuffer, ['updatestart', 'update', 'updateend', 'error', 'abort']);
  var attached = function (b) {
    var s = S(b);
    if (!s.source) fail('InvalidStateError', 'This SourceBuffer has been removed from the parent media source.');
    return s;
  };
  var idle = function (b) {
    var s = attached(b);
    if (s.updating) fail('InvalidStateError', "This SourceBuffer is still processing an 'appendBuffer' or 'remove' operation.");
    return s;
  };
  var reopen = function (s) {
    var source = S(s.source);
    if (source.readyState !== 'ended') return;
    source.readyState = 'open';
    N.streamReopen(source.id);
  };
  var apply = function (b) {
    var s = S(b);
    N.bufferSettings(S(s.source).id, s.id, s.offset, s.from, s.to, s.mode === 'sequence');
  };
  var update = function (b, work) {
    var s = S(b), turn = ++s.turn;
    s.updating = true;
    later(function () {
      if (s.turn !== turn) return;
      fire(b, 'updatestart');
      if (s.turn !== turn || !s.source) return;
      var outcome = work();
      s.updating = false;
      fire(b, outcome);
      fire(b, 'updateend');
    });
  };

  class MediaSource extends EventTarget {
    constructor() {
      super();
      state.set(this, { id: N.streamNew(), readyState: 'closed', urls: 0,
                        all: new SourceBufferList(KEY) });
    }
    static isTypeSupported(type) { return N.streamSupported(String(type)); }
    static get canConstructInDedicatedWorker() { return false; }
    get readyState() { return S(this).readyState; }
    get sourceBuffers() { return S(this).all; }
    get activeSourceBuffers() { return S(this).all; }   // every buffer plays: there is no track switching
    get duration() { var s = S(this); return s.readyState === 'closed' ? NaN : N.streamDuration(s.id); }
    set duration(v) {
      v = Number(v);
      if (isNaN(v) || v < 0) throw new TypeError('The duration provided is not valid.');
      var s = open(this);
      quiet(s);
      N.streamDuration(s.id, v);
    }
    addSourceBuffer(type) {
      type = String(type);
      if (!type) throw new TypeError('The type provided is empty.');
      if (!N.streamSupported(type)) fail('NotSupportedError', "Failed to execute 'addSourceBuffer' on 'MediaSource': The type provided ('" + type + "') is unsupported.");
      var s = open(this);
      if (s.all.length >= 8) fail('QuotaExceededError', 'This MediaSource has reached the limit of SourceBuffer objects it can handle.');
      var b = new SourceBuffer(KEY, this, N.bufferAdd(s.id, type), type);
      changeList(s.all, true, b);
      return b;
    }
    removeSourceBuffer(b) {
      var s = S(this), items = S(s.all).list;
      if (items.indexOf(b) < 0) fail('NotFoundError', 'The SourceBuffer provided is not contained in this MediaSource.');
      detach(b);
      N.bufferDrop(s.id, S(b).id);
      changeList(s.all, false, b);
    }
    endOfStream(error) {
      if (error !== undefined && error !== 'network' && error !== 'decode') throw new TypeError("The provided value '" + error + "' is not a valid enum value of type EndOfStreamError.");
      quiet(open(this));
      endStream(this, error);
    }
    setLiveSeekableRange() { open(this); }
    clearLiveSeekableRange() { open(this); }
  }
  handlers(MediaSource, ['sourceopen', 'sourceended', 'sourceclose']);
  var open = function (m) {
    var s = S(m);
    if (s.readyState !== 'open') fail('InvalidStateError', "The MediaSource's readyState is not 'open'.");
    return s;
  };
  var quiet = function (s) {
    S(s.all).list.forEach(function (b) {
      if (S(b).updating) fail('InvalidStateError', "The 'updating' attribute is true on one or more of this MediaSource's SourceBuffers.");
    });
  };
  var endStream = function (m, error) {
    var s = S(m);
    s.readyState = 'ended';
    N.streamEnd(s.id, error);
  };
  var detach = function (b) {
    var s = S(b);
    if (s.updating) {
      s.updating = false;
      s.turn++;
      later(function () { fire(b, 'abort'); fire(b, 'updateend'); });
    }
    s.source = null;
  };
  var forget = function (s) {
    if (s.urls > 0 || s.readyState !== 'closed' || N.streamHeld(s.id)) return;
    delete live[s.id];
  };

  N.streamDispatcher(function (id, type) {
    var m = live[id];
    if (!m) return;
    var s = S(m);
    if (type === 'revoked') { forget(s); return; }
    if (type === 'sourceopen') s.readyState = 'open';
    if (type === 'sourceclose') {
      s.readyState = 'closed';
      S(s.all).list.slice().forEach(function (b) { detach(b); changeList(s.all, false, b); });
      forget(s);
    }
    fire(m, type);
  });

  // blob: URLs for MediaSource objects, beside those for Blobs
  var urls = {};
  var create = URL.createObjectURL, revoke = URL.revokeObjectURL;
  URL.createObjectURL = function (object) {
    var url = create.apply(URL, arguments);
    if (object instanceof MediaSource) {
      var s = S(object);
      live[s.id] = object;
      s.urls++;
      urls[url] = s;
      N.streamUrl(s.id, url);
    }
    return url;
  };
  URL.revokeObjectURL = function (url) {
    revoke.apply(URL, arguments);
    var s = urls[url];
    if (!s) return;
    delete urls[url];
    s.urls--;
    N.streamRevoke(String(url));
    forget(s);
  };

  [MediaSource, SourceBuffer, SourceBufferList].forEach(function (C) {
    Object.defineProperty(C.prototype, Symbol.toStringTag, { value: C.name, configurable: true });
    __zepraDefineGlobal(C.name, C);
  });
})();
)JS";
}

} // namespace Zepra::WebCore
