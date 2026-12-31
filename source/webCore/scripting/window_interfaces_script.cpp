// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file window_interfaces_script.cpp
 * @brief Window, document and form members kept in script (see the header)
 *
 * Each piece is defined only when nothing else defined it.
 */

#include "scripting/window_interfaces_script.hpp"

namespace Zepra::WebCore {

const char* windowInterfacesScript() {
    return R"JS(
(function () {
  'use strict';
  // Kept from here on: a page may put its own class in their place (old
  // polyfills do), and what is made below still has to be the browser's
  var EventTarget = globalThis.EventTarget, Event = globalThis.Event, MessageEvent = globalThis.MessageEvent;
  var listOf = Array.from.bind(Array);
  var def = __zepraDefineGlobal;
  var post = __zepraPostTask;
  var report = __zepraReportThrown;   // the browser's own: the page may replace reportError
  var has = function (name) { return typeof window[name] !== 'undefined'; };
  var method = function (target, name, fn) {
    if (target && !(name in target)) Object.defineProperty(target, name, { value: fn, writable: true, configurable: true });
  };
  var getter = function (target, name, get, set) {
    if (target) Object.defineProperty(target, name, { get: get, set: set, enumerable: true, configurable: true });
  };
  var own = function (o, name) { return Object.prototype.hasOwnProperty.call(o, name); };

  // ---- Interfaces of the objects every page has ----
  // Made only by the browser; the object gets the interface's prototype, so
  // instanceof and a patched prototype method work.
  var interfaceOf = function (name, object, methods) {
    if (has(name) || !object || typeof object !== 'object') return;
    var C = { [name]: function () { throw new TypeError('Illegal constructor'); } }[name];
    var above = Object.getPrototypeOf(object);
    if (above && above !== Object.prototype) Object.setPrototypeOf(C.prototype, above);
    Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
    (methods || []).forEach(function (m) {
      var desc = Object.getOwnPropertyDescriptor(object, m);
      if (!desc || !desc.configurable || typeof desc.value !== 'function') return;
      delete object[m];
      Object.defineProperty(C.prototype, m, { value: desc.value, writable: true, enumerable: true, configurable: true });
    });
    Object.setPrototypeOf(object, C.prototype);
    def(name, C);
  };
  interfaceOf('History', window.history, ['back', 'forward', 'go', 'pushState', 'replaceState']);
  interfaceOf('Location', window.location);
  interfaceOf('Navigator', window.navigator);
  interfaceOf('Performance', window.performance);
  interfaceOf('Screen', window.screen);

  // ---- navigator ----
  var nav = window.navigator;
  if (nav) {
    var navProps = { languages: Object.freeze([nav.language || 'en-US', 'en']), maxTouchPoints: 0,
                     webdriver: false, onLine: true, doNotTrack: null, pdfViewerEnabled: false };
    for (var key in navProps) {
      if (!(key in nav)) Object.defineProperty(nav, key, { value: navProps[key], writable: false, enumerable: true, configurable: true });
    }
  }

  // No PDF viewer, so no plugins and no types: two empty lists (HTML, PDF viewing support)
  if (nav && !('plugins' in nav)) {
    var emptyList = function (name, lookups) {
      var C = { [name]: function () { throw new TypeError('Illegal constructor'); } }[name];
      getter(C.prototype, 'length', function () { return 0; });
      lookups.forEach(function (m) {
        method(C.prototype, m, { [m](key) {
          if (!arguments.length) throw new TypeError("Failed to execute '" + m + "' on '" + name + "': 1 argument required, but only 0 present.");
          return null;
        } }[m]);
      });
      method(C.prototype, Symbol.iterator, Array.prototype[Symbol.iterator]);
      Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
      if (!has(name)) def(name, C);
      return C;
    };
    var PluginArray = emptyList('PluginArray', ['item', 'namedItem']);
    method(PluginArray.prototype, 'refresh', function refresh() {});
    var MimeTypeArray = emptyList('MimeTypeArray', ['item', 'namedItem']);
    emptyList('Plugin', ['item', 'namedItem']);
    if (!has('MimeType')) {
      var MimeType = function MimeType() { throw new TypeError('Illegal constructor'); };
      Object.defineProperty(MimeType.prototype, Symbol.toStringTag, { value: 'MimeType', configurable: true });
      def('MimeType', MimeType);
    }
    var plugins = Object.create(PluginArray.prototype), mimeTypes = Object.create(MimeTypeArray.prototype);
    var navProto = has('Navigator') ? Navigator.prototype : nav;
    getter(navProto, 'plugins', function () { return plugins; });
    getter(navProto, 'mimeTypes', function () { return mimeTypes; });
  }

  // ---- window ----
  // What a page may ask of a window it did not open is ignored (HTML §7.2.2)
  ['focus', 'blur', 'close', 'stop', 'print', 'moveTo', 'moveBy', 'resizeTo', 'resizeBy'].forEach(function (name) {
    if (!has(name)) def(name, { [name]: function () {} }[name]);
  });
  if (!('frameElement' in window)) def('frameElement', null);
  // Handlers the event dispatch reads from the window; null until set
  ('abort afterprint beforeprint beforeunload blur change click error focus hashchange input keydown keyup load message ' +
   'messageerror mousedown mousemove mouseup offline online pagehide pageshow popstate rejectionhandled resize scroll ' +
   'storage submit unhandledrejection unload wheel ' +
   'animationcancel animationend animationiteration animationstart beforeinput cancel close contextmenu dblclick drag ' +
   'dragend dragenter dragleave dragover dragstart drop invalid keypress mouseenter mouseleave mouseout mouseover ' +
   'pointercancel pointerdown pointerenter pointerleave pointermove pointerout pointerover pointerup reset scrollend ' +
   'select toggle transitioncancel transitionend transitionrun transitionstart').split(' ').forEach(function (type) {
    if (!(('on' + type) in window)) def('on' + type, null);
  });

  // ---- Events ----
  var eventInterface = function (name, members) {
    if (has(name) || !has('Event')) return;
    var C = { [name]: class extends Event {
      constructor(type, init) {
        if (!arguments.length) throw new TypeError("Failed to construct '" + name + "': 1 argument required, but only 0 present.");
        super(type, init);
        init = init || {};
        for (var k in members) {
          Object.defineProperty(this, k, { value: init[k] === undefined ? members[k] : init[k], enumerable: true, configurable: true });
        }
      }
    } }[name];
    Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
    def(name, C);
  };
  eventInterface('StorageEvent', { key: null, oldValue: null, newValue: null, url: '', storageArea: null });
  eventInterface('PageTransitionEvent', { persisted: false });
  eventInterface('ToggleEvent', { oldState: '', newState: '' });
  eventInterface('BeforeUnloadEvent', {});
  eventInterface('ClipboardEvent', { clipboardData: null });
  eventInterface('WebGLContextEvent', { statusMessage: '' });
  eventInterface('FormDataEvent', { formData: null });

  // ---- window: its bars, status, external, clientInformation ----
  // Scripts may give each another value (WebIDL [Replaceable]); status
  // holds what was written and shows nowhere (HTML §7.2.3)
  var replaceable = function (name, get) {
    if (name in window) return;
    getter(window, name, get, function (v) { Object.defineProperty(window, name, { value: v, writable: true, enumerable: true, configurable: true }); });
  };
  var single = function (name, members) {
    var C = { [name]: function () { throw new TypeError('Illegal constructor'); } }[name];
    for (var k in members) Object.defineProperty(C.prototype, k, Object.assign({ enumerable: true, configurable: true }, members[k]));
    Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
    if (!has(name)) def(name, C);
    return C;
  };
  var BarProp = single('BarProp', { visible: { get: function () { return true; } } });
  ['locationbar', 'menubar', 'personalbar', 'scrollbars', 'statusbar', 'toolbar'].forEach(function (name) {
    var bar = Object.create(BarProp.prototype);
    replaceable(name, function () { return bar; });
  });
  var External = single('External', { AddSearchProvider: { value: function AddSearchProvider() {}, writable: true },
                                      IsSearchProviderInstalled: { value: function IsSearchProviderInstalled() {}, writable: true } });
  var external = Object.create(External.prototype);
  replaceable('external', function () { return external; });
  replaceable('clientInformation', function () { return window.navigator; });
  var status = '';
  if (!('status' in window)) getter(window, 'status', function () { return status; }, function (v) { status = String(v); });

  // ---- Navigation Timing's older half: performance.timing and .navigation ----
  var perf = window.performance;
  var loadTimes = perf && perf.loadTimes;   // the browser's own (script_context.cpp)
  if (perf) delete perf.loadTimes;
  var steps = ['fetchStart', 'domainLookupStart', 'domainLookupEnd', 'connectStart', 'connectEnd', 'secureConnectionStart',
               'requestStart', 'responseStart', 'responseEnd', 'domLoading', 'domInteractive', 'domContentLoadedEventStart',
               'domContentLoadedEventEnd', 'domComplete', 'loadEventStart', 'loadEventEnd'];
  if (loadTimes && !has('PerformanceTiming')) {
    var values = function (members) {
      for (var k in members) members[k] = { get: members[k] };
      Object.defineProperty(members, 'toJSON', { enumerable: true, value: { writable: true, value: function toJSON() {
        var o = {};
        for (var k in this) if (typeof this[k] !== 'function') o[k] = this[k];
        return o;
      } } });
      return members;
    };
    // Whole milliseconds since 1970; 0 for a step that has not happened
    var since1970 = { navigationStart: function () { return Math.floor(perf.timeOrigin); } };
    ['unloadEventStart', 'unloadEventEnd', 'redirectStart', 'redirectEnd'].forEach(function (k) { since1970[k] = function () { return 0; }; });
    steps.forEach(function (k) {
      since1970[k] = function () { var at = loadTimes()[k]; return at === undefined ? 0 : Math.floor(perf.timeOrigin + at); };
    });
    var timing = Object.create(single('PerformanceTiming', values(since1970)).prototype);
    var navigation = Object.create(single('PerformanceNavigation', values({
      type: function () { return loadTimes().reload ? 1 : 0; }, redirectCount: function () { return 0; }
    })).prototype);
    [['TYPE_NAVIGATE', 0], ['TYPE_RELOAD', 1], ['TYPE_BACK_FORWARD', 2], ['TYPE_RESERVED', 255]].forEach(function (c) {
      [PerformanceNavigation, PerformanceNavigation.prototype].forEach(function (o) { Object.defineProperty(o, c[0], { value: c[1], enumerable: true }); });
    });
    Object.defineProperty(perf, 'timing', { value: timing, enumerable: true, configurable: true });
    Object.defineProperty(perf, 'navigation', { value: navigation, enumerable: true, configurable: true });
  }

  // ---- User Timing and the Performance Timeline ----
  // Marks and measures are kept, and PerformanceObserver hears of them; of
  // its own entries the browser has the page's navigation (no resource,
  // paint or longtask yet)
  if (perf && !has('PerformanceEntry')) {
    var entries = [], observers = [], delivering = false;
    var entryClass = function (name, parent) {
      var C = { [name]: function () { throw new TypeError('Illegal constructor'); } }[name];
      if (parent) { Object.setPrototypeOf(C, parent); Object.setPrototypeOf(C.prototype, parent.prototype); }
      Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
      return C;
    };
    var fill = function (entry, name, type, start, duration, detail) {
      var values = { name: name, entryType: type, startTime: start, duration: duration, detail: detail };
      for (var k in values) Object.defineProperty(entry, '__' + k, { value: values[k] });
      return entry;
    };
    var field = function (C, name) { getter(C.prototype, name, function () { return this['__' + name]; }); };
    var PerformanceEntry = entryClass('PerformanceEntry');
    ['name', 'entryType', 'startTime', 'duration'].forEach(function (k) { field(PerformanceEntry, k); });
    var asJson = function () {
      var o = {};
      for (var k in this) if (typeof this[k] !== 'function') o[k] = this[k];
      return o;
    };
    Object.defineProperty(PerformanceEntry.prototype, 'toJSON', { value: asJson, writable: true, enumerable: true, configurable: true });
    var copy = function (detail) { return detail === undefined || detail === null ? null : structuredClone(detail); };
    var PerformanceMark = { PerformanceMark: function (name, options) {
      if (!new.target) throw new TypeError("Failed to construct 'PerformanceMark': Please use the 'new' operator, this DOM object constructor cannot be called as a function.");
      if (!arguments.length) throw new TypeError("Failed to construct 'PerformanceMark': 1 argument required, but only 0 present.");
      name = String(name);
      if (perf.timing && name in perf.timing) throw new DOMException("Failed to construct 'PerformanceMark': '" + name + "' is part of the PerformanceTiming interface, and cannot be used as a mark name.", 'SyntaxError');
      var start = options && options.startTime !== undefined ? +options.startTime : perf.now();
      if (start < 0) throw new TypeError("Failed to construct 'PerformanceMark': '" + name + "' cannot have a negative start time.");
      fill(this, name, 'mark', start, 0, copy(options && options.detail));
    } }.PerformanceMark;
    Object.setPrototypeOf(PerformanceMark, PerformanceEntry);
    Object.setPrototypeOf(PerformanceMark.prototype, PerformanceEntry.prototype);
    Object.defineProperty(PerformanceMark.prototype, Symbol.toStringTag, { value: 'PerformanceMark', configurable: true });
    var PerformanceMeasure = entryClass('PerformanceMeasure', PerformanceEntry);
    field(PerformanceMark, 'detail');
    field(PerformanceMeasure, 'detail');
    if (loadTimes) {
      var PerformanceResourceTiming = entryClass('PerformanceResourceTiming', PerformanceEntry);
      var PerformanceNavigationTiming = entryClass('PerformanceNavigationTiming', PerformanceResourceTiming);
      var timesOf = function (entry) { if (entry !== visit) throw new TypeError('Illegal invocation'); return loadTimes(); };
      var step = function (C, name) { getter(C.prototype, name, function () { return timesOf(this)[name] || 0; }); };
      ['workerStart', 'redirectStart', 'redirectEnd'].concat(steps.slice(0, 9)).forEach(function (k) { step(PerformanceResourceTiming, k); });
      ['unloadEventStart', 'unloadEventEnd'].concat(steps.slice(10)).forEach(function (k) { step(PerformanceNavigationTiming, k); });
      getter(PerformanceResourceTiming.prototype, 'initiatorType', function () { return 'navigation'; });
      getter(PerformanceResourceTiming.prototype, 'nextHopProtocol', function () { return ''; });
      getter(PerformanceResourceTiming.prototype, 'responseStatus', function () { return timesOf(this).status; });
      getter(PerformanceResourceTiming.prototype, 'transferSize', function () { return timesOf(this).transferSize; });
      getter(PerformanceResourceTiming.prototype, 'decodedBodySize', function () { return timesOf(this).bodySize; });
      getter(PerformanceResourceTiming.prototype, 'encodedBodySize', function () { return Math.min(timesOf(this).transferSize || timesOf(this).bodySize, timesOf(this).bodySize); });
      getter(PerformanceNavigationTiming.prototype, 'type', function () { return timesOf(this).reload ? 'reload' : 'navigate'; });
      getter(PerformanceNavigationTiming.prototype, 'redirectCount', function () { return 0; });
      var visit = Object.create(PerformanceNavigationTiming.prototype);
      Object.defineProperty(visit, '__name', { get: function () { return loadTimes().address; } });
      Object.defineProperty(visit, '__entryType', { value: 'navigation' });
      Object.defineProperty(visit, '__startTime', { value: 0 });
      Object.defineProperty(visit, '__duration', { get: function () { return loadTimes().loadEventEnd || 0; } });
      entries.push(visit);
      [PerformanceResourceTiming, PerformanceNavigationTiming].forEach(function (C) { def(C.name, C); });
    }
    var byStart = function (list) { return list.slice().sort(function (a, b) { return a.startTime - b.startTime; }); };
    var named = function (list, name, type) {
      return byStart(list).filter(function (e) { return e.name === String(name) && (type === undefined || type === null || e.entryType === type); });
    };
    var typed = function (list, type) { return byStart(list).filter(function (e) { return e.entryType === String(type); }); };
    var queue = function (entry) {
      observers.forEach(function (o) { if (o.types.indexOf(entry.entryType) >= 0) o.records.push(entry); });
      deliver();
      return entry;
    };
    var record = function (entry) { entries.push(entry); return queue(entry); };
    // The page can read its navigation entry from the start; observers get it once it is complete
    var loaded = false;
    __zepraNavigationLoaded = function () { loaded = true; if (visit) queue(visit); };
    // Observers are called in a task of their own (Performance Timeline §4.2)
    var deliver = function () {
      if (delivering || !observers.some(function (o) { return o.records.length; })) return;
      delivering = true;
      setTimeout(function () {
        delivering = false;
        observers.slice().forEach(function (o) {
          var records = o.records;
          if (!records.length) return;
          o.records = [];
          var list = Object.create(PerformanceObserverEntryList.prototype);
          Object.defineProperty(list, '__records', { value: records });
          try { o.callback.call(o.observer, list, o.observer, { droppedEntriesCount: 0 }); } catch (e) { report(e); }
        });
      }, 0);
    };
    // A mark's name, one of performance.timing, or a time
    var timeOf = function (value) {
      if (typeof value === 'number') return value;
      var marks = named(entries, value, 'mark');
      if (marks.length) return marks[marks.length - 1].startTime;
      if (perf.timing && typeof perf.timing[value] === 'number') {
        if (perf.timing[value]) return perf.timing[value] - perf.timing.navigationStart;
        throw new DOMException("Failed to execute 'measure' on 'Performance': '" + value + "' is empty: either the event hasn't happened yet, or it would provide cross-origin timing information.", 'InvalidAccessError');
      }
      throw new DOMException("Failed to execute 'measure' on 'Performance': The mark '" + value + "' does not exist.", 'SyntaxError');
    };
    var members = {
      mark: function mark(name, options) {
        if (!arguments.length) throw new TypeError("Failed to execute 'mark' on 'Performance': 1 argument required, but only 0 present.");
        return record(new PerformanceMark(name, options));
      },
      measure: function measure(name, start, end) {
        if (!arguments.length) throw new TypeError("Failed to execute 'measure' on 'Performance': 1 argument required, but only 0 present.");
        var o = start !== null && (typeof start === 'object' || typeof start === 'function') ? start : null, from, to;
        // Options without any of the members count as none given
        if (o && !['start', 'end', 'duration', 'detail'].some(function (k) { return o[k] !== undefined; })) start = o = null;
        if (o && end !== undefined) throw new TypeError("Failed to execute 'measure' on 'Performance': If a non-empty PerformanceMeasureOptions object was passed, |end_mark| must not be passed.");
        if (o && o.start === undefined && o.end === undefined) throw new TypeError("Failed to execute 'measure' on 'Performance': If a non-empty PerformanceMeasureOptions object was passed, at least one of its 'start' or 'end' properties must be present.");
        if (o && o.start !== undefined && o.end !== undefined && o.duration !== undefined) throw new TypeError("Failed to execute 'measure' on 'Performance': If a non-empty PerformanceMeasureOptions object was passed, it must not have all of its 'start', 'duration', and 'end' properties defined");
        if (o) {
          to = o.end !== undefined ? timeOf(o.end) : o.start !== undefined && o.duration !== undefined ? timeOf(o.start) + +o.duration : perf.now();
          from = o.start !== undefined ? timeOf(o.start) : o.end !== undefined && o.duration !== undefined ? to - +o.duration : 0;
        } else {
          to = end !== undefined ? timeOf(end) : perf.now();
          from = start !== undefined && start !== null ? timeOf(start) : 0;
        }
        return record(fill(Object.create(PerformanceMeasure.prototype), String(name), 'measure', from, to - from, copy(o && o.detail)));
      },
      clearMarks: function clearMarks(name) { entries = entries.filter(function (e) { return e.entryType !== 'mark' || (name !== undefined && e.name !== String(name)); }); },
      clearMeasures: function clearMeasures(name) { entries = entries.filter(function (e) { return e.entryType !== 'measure' || (name !== undefined && e.name !== String(name)); }); },
      clearResourceTimings: function clearResourceTimings() {},
      setResourceTimingBufferSize: function setResourceTimingBufferSize(size) {
        if (!arguments.length) throw new TypeError("Failed to execute 'setResourceTimingBufferSize' on 'Performance': 1 argument required, but only 0 present.");
      },
      toJSON: function toJSON() {
        var o = { timeOrigin: perf.timeOrigin };
        ['timing', 'navigation'].forEach(function (k) { if (perf[k]) o[k] = perf[k].toJSON(); });
        return o;
      },
      getEntries: function getEntries() { return byStart(entries); },
      getEntriesByType: function getEntriesByType(type) { return typed(entries, type); },
      getEntriesByName: function getEntriesByName(name, type) { return named(entries, name, type); }
    };
    var above = Object.getPrototypeOf(perf) === Object.prototype ? perf : Object.getPrototypeOf(perf);
    for (var m in members) {
      delete perf[m];
      Object.defineProperty(above, m, { value: members[m], writable: true, enumerable: true, configurable: true });
    }
    var PerformanceObserverEntryList = entryClass('PerformanceObserverEntryList');
    method(PerformanceObserverEntryList.prototype, 'getEntries', function getEntries() { return byStart(this.__records); });
    method(PerformanceObserverEntryList.prototype, 'getEntriesByType', function getEntriesByType(type) { return typed(this.__records, type); });
    method(PerformanceObserverEntryList.prototype, 'getEntriesByName', function getEntriesByName(name, type) { return named(this.__records, name, type); });
    var observed = new WeakMap(), kinds = Object.freeze(loadTimes ? ['mark', 'measure', 'navigation'] : ['mark', 'measure']);
    var PerformanceObserver = class PerformanceObserver {
      constructor(callback) {
        if (typeof callback !== 'function') throw new TypeError("Failed to construct 'PerformanceObserver': parameter 1 is not of type 'Function'.");
        observed.set(this, { observer: this, callback: callback, types: [], records: [] });
      }
      static get supportedEntryTypes() { return kinds; }
      observe(options) {
        var o = observed.get(this);
        if (!options || (options.entryTypes === undefined && options.type === undefined)) throw new TypeError("Failed to execute 'observe' on 'PerformanceObserver': An observe() call must include either entryTypes or type arguments.");
        if (options.entryTypes !== undefined) o.types = Array.from(options.entryTypes, String).filter(function (t) { return kinds.indexOf(t) >= 0; });
        else if (kinds.indexOf(String(options.type)) >= 0 && o.types.indexOf(String(options.type)) < 0) {
          o.types.push(String(options.type));
          if (options.buffered) o.records = o.records.concat(typed(entries, options.type).filter(function (e) { return e !== visit || loaded; }));
        }
        if (!o.types.length) return;
        if (observers.indexOf(o) < 0) observers.push(o);
        deliver();
      }
      disconnect() { var o = observed.get(this), i = observers.indexOf(o); if (i >= 0) observers.splice(i, 1); o.types = []; o.records = []; }
      takeRecords() { var o = observed.get(this), records = o.records; o.records = []; return records; }
    };
    Object.defineProperty(PerformanceObserver.prototype, Symbol.toStringTag, { value: 'PerformanceObserver', configurable: true });
    [PerformanceEntry, PerformanceMark, PerformanceMeasure, PerformanceObserverEntryList].forEach(function (C) { def(C.name, C); });
    if (!has('PerformanceObserver')) def('PerformanceObserver', PerformanceObserver);
  }

  // ---- iframes ----
  // The browser does not load or paint frames. A frame without an address
  // (or about:blank), or with srcdoc, has the document that says, for the
  // scripts that write one or measure in it; its own scripts do not run. A
  // frame with an address has a window that takes messages and gives no
  // document, as one of another origin.
  var frameProto = has('HTMLIFrameElement') ? HTMLIFrameElement.prototype : null;
  if (frameProto && !('contentWindow' in frameProto) && has('DOMParser')) {
    var frames = new WeakMap();
    var frameOf = function (frame) {
      if (!frame.isConnected) return null;
      var src = frame.getAttribute('src'), srcdoc = frame.getAttribute('srcdoc');
      // (a javascript: address is not run: its frame stays blank)
      var blank = srcdoc !== null || !src || /^(about:(blank|srcdoc)([?#]|$)|javascript:)/i.test(src.trim());
      var key = blank ? 'd' + (srcdoc || '') : 'u' + src, made = frames.get(frame);
      if (made && made.key === key) return made;
      // A sandbox, as it is when the document is made, gives that an origin
      // of its own (HTML §7.6)
      var sandbox = frame.getAttribute('sandbox');
      if (sandbox !== null && !/(^|\s)allow-same-origin(\s|$)/i.test(sandbox)) blank = false;
      var target = new EventTarget(), w = Object.create(window), doc = null;
      var member = function (name, value) { Object.defineProperty(w, name, { value: value, writable: true, enumerable: true, configurable: true }); };
      ['addEventListener', 'removeEventListener', 'dispatchEvent'].forEach(function (name) { member(name, target[name].bind(target)); });
      ['window', 'self', 'frames', 'globalThis'].forEach(function (name) { member(name, w); });
      member('parent', window); member('top', window.top); member('opener', null); member('length', 0); member('closed', false);
      member('name', frame.getAttribute('name') || '');
      member('postMessage', function postMessage(data) {
        if (!doc) return;
        var copyOf = structuredClone(data);
        setTimeout(function () { target.dispatchEvent(new MessageEvent('message', { data: copyOf, origin: window.origin, source: window })); }, 0);
      });
      if (blank) {
        doc = new DOMParser().parseFromString(srcdoc || '<html><head></head><body></body></html>', 'text/html');
        var text = null;
        var docMember = function (name, value) { Object.defineProperty(doc, name, { value: value, writable: true, enumerable: true, configurable: true }); };
        var show = function () {
          var parsed = new DOMParser().parseFromString(text, 'text/html'), from = parsed.documentElement, to = doc.documentElement;
          if (!from) return;
          if (!to) { doc.appendChild(doc.importNode(from, true)); return; }
          while (to.attributes.length) to.removeAttribute(to.attributes[0].name);
          for (var i = 0; i < from.attributes.length; i++) to.setAttribute(from.attributes[i].name, from.attributes[i].value);
          to.innerHTML = from.innerHTML;
        };
        docMember('defaultView', w);
        docMember('open', function open() { text = ''; show(); return doc; });
        docMember('write', function write() { if (text === null) text = ''; text += Array.prototype.join.call(arguments, ''); show(); });
        docMember('writeln', function writeln() { doc.write.apply(doc, arguments); doc.write('\n'); });
        docMember('close', function close() { text = null; });
        member('document', doc);
        var place = { href: srcdoc !== null ? 'about:srcdoc' : 'about:blank', protocol: 'about:', host: '', hostname: '', port: '', pathname: srcdoc !== null ? 'srcdoc' : 'blank', search: '', hash: '', origin: 'null',
                      assign: function () {}, replace: function () {}, reload: function () {}, toString: function () { return this.href; } };
        member('location', place);
      } else {
        ['document', 'location'].forEach(function (name) {
          getter(w, name, function () { throw new DOMException("Failed to read a named property '" + name + "' from 'Window': Blocked a frame from accessing a cross-origin frame.", 'SecurityError'); }, function () {});
        });
      }
      made = { key: key, window: w, document: doc };
      frames.set(frame, made);
      return made;
    };
    getter(frameProto, 'contentWindow', function () { var f = frameOf(this); return f && f.window; });
    getter(frameProto, 'contentDocument', function () { var f = frameOf(this); return f && f.document; });
    method(frameProto, 'getSVGDocument', function getSVGDocument() { return null; });
  }

  // ---- CSSOM interfaces ----
  var plain = function (name, parent) {
    if (has(name)) return window[name];
    var C = { [name]: function () { throw new TypeError('Illegal constructor'); } }[name];
    if (parent) { Object.setPrototypeOf(C.prototype, parent.prototype); Object.setPrototypeOf(C, parent); }
    Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
    def(name, C);
    return C;
  };
  var StyleSheet = plain('StyleSheet');
  if (has('CSSStyleSheet') && Object.getPrototypeOf(CSSStyleSheet.prototype) === Object.prototype) {
    Object.setPrototypeOf(CSSStyleSheet.prototype, StyleSheet.prototype);
  }
  var CSSRule = plain('CSSRule');
  [['STYLE_RULE', 1], ['CHARSET_RULE', 2], ['IMPORT_RULE', 3], ['MEDIA_RULE', 4], ['FONT_FACE_RULE', 5], ['PAGE_RULE', 6],
   ['KEYFRAMES_RULE', 7], ['KEYFRAME_RULE', 8], ['NAMESPACE_RULE', 10], ['SUPPORTS_RULE', 12]].forEach(function (c) {
    if (own(CSSRule, c[0])) return;
    Object.defineProperty(CSSRule, c[0], { value: c[1], enumerable: true });
    Object.defineProperty(CSSRule.prototype, c[0], { value: c[1], enumerable: true });
  });

  // ---- visualViewport: the page has no zoom of its own, so the window's ----
  if (!has('visualViewport') && has('EventTarget')) {
    var viewport = new EventTarget();
    getter(viewport, 'width', function () { return document.documentElement ? document.documentElement.clientWidth : window.innerWidth; });
    getter(viewport, 'height', function () { return window.innerHeight; });
    getter(viewport, 'scale', function () { return 1; });
    getter(viewport, 'offsetLeft', function () { return 0; });
    getter(viewport, 'offsetTop', function () { return 0; });
    getter(viewport, 'pageLeft', function () { return window.scrollX || 0; });
    getter(viewport, 'pageTop', function () { return window.scrollY || 0; });
    viewport.onresize = null;
    viewport.onscroll = null;
    window.addEventListener('resize', function () { viewport.dispatchEvent(new Event('resize')); });
    interfaceOf('VisualViewport', viewport);
    def('visualViewport', viewport);
  }

  // ---- scheduler.postTask() and yield() (Prioritized Task Scheduling) ----
  if (!has('scheduler') && post) {
    var priorities = ['user-blocking', 'user-visible', 'background'];
    var queues = { 'user-blocking': [], 'user-visible': [], 'background': [] };
    var runNext = function () {
      for (var i = 0; i < priorities.length; i++) {
        var queue = queues[priorities[i]];
        while (queue.length) {
          var task = queue.shift();
          if (task.done) continue;
          task.run();
          return;
        }
      }
    };
    var enqueue = function (priority, front, run) {
      var task = { done: false, run: run };
      if (front) queues[priority].unshift(task); else queues[priority].push(task);
      post(runNext);
      return task;
    };
    var schedulerObject = {
      postTask: function postTask(callback, options) {
        options = options || {};
        return new Promise(function (resolve, reject) {
          if (typeof callback !== 'function') throw new TypeError("Failed to execute 'postTask' on 'Scheduler': parameter 1 is not of type 'Function'.");
          var signal = options.signal;
          var priority = options.priority || (signal && signal.priority) || 'user-visible';
          if (!own(queues, priority)) throw new TypeError("Failed to execute 'postTask' on 'Scheduler': The provided value '" + priority + "' is not a valid enum value of type TaskPriority.");
          if (signal && signal.aborted) return reject(signal.reason);
          var task = null, timer = 0;
          var abort = function () {
            if (task) task.done = true;
            clearTimeout(timer);
            reject(signal.reason);
          };
          if (signal) signal.addEventListener('abort', abort, { once: true });
          var start = function () {
            task = enqueue(priority, false, function () {
              if (signal) signal.removeEventListener('abort', abort);
              try { resolve(callback()); } catch (e) { reject(e); }
            });
          };
          if (options.delay > 0) timer = setTimeout(start, options.delay); else start();
        });
      }
    };
    // What waits in yield() goes on before new tasks of its priority
    schedulerObject['yield'] = function () {
      return new Promise(function (resolve) { enqueue('user-visible', true, resolve); });
    };
    interfaceOf('Scheduler', schedulerObject, ['postTask', 'yield']);
    def('scheduler', schedulerObject);
  }

  // ---- FontFace and document.fonts (CSS Font Loading 3) ----
  // A face added from script becomes an @font-face rule. When its file has
  // arrived is not known here: load() and ready resolve without waiting.
  if (!has('FontFace')) {
    var bufferUrl = function (source) {
      var bytes = source instanceof ArrayBuffer ? new Uint8Array(source) : new Uint8Array(source.buffer, source.byteOffset, source.byteLength);
      var parts = [];
      for (var i = 0; i < bytes.length; i += 4096) parts.push(String.fromCharCode.apply(null, bytes.subarray(i, i + 4096)));
      return 'url(data:font/opentype;base64,' + btoa(parts.join('')) + ')';
    };
    var descriptors = { style: 'normal', weight: 'normal', stretch: 'normal', unicodeRange: 'U+0-10FFFF', featureSettings: 'normal',
                        display: 'auto' };
    var cssNames = { style: 'font-style', weight: 'font-weight', stretch: 'font-stretch', unicodeRange: 'unicode-range',
                     featureSettings: 'font-feature-settings', display: 'font-display' };
    var FontFace = function FontFace(family, source, init) {
      if (!(this instanceof FontFace)) throw new TypeError("Failed to construct 'FontFace': Please use the 'new' operator, this DOM object constructor cannot be called as a function.");
      if (arguments.length < 2) throw new TypeError("Failed to construct 'FontFace': 2 arguments required, but only " + arguments.length + ' present.');
      var face = this;
      face.family = String(family);
      for (var k in descriptors) face[k] = init && init[k] !== undefined ? String(init[k]) : descriptors[k];
      var isText = typeof source === 'string';
      Object.defineProperty(face, '__source', { value: isText ? source : bufferUrl(source) });
      Object.defineProperty(face, 'status', { value: isText ? 'unloaded' : 'loaded', writable: true, enumerable: true, configurable: true });
      Object.defineProperty(face, 'loaded', { value: Promise.resolve(face), enumerable: true, configurable: true });
    };
    FontFace.prototype.load = function () { this.status = 'loaded'; return this.loaded; };
    def('FontFace', FontFace);
    var ruleOf = function (face) {
      var css = '@font-face { font-family: ' + JSON.stringify(face.family.replace(/^["']|["']$/g, '')) + '; src: ' + face.__source + ';';
      for (var k in descriptors) if (face[k] !== descriptors[k]) css += ' ' + cssNames[k] + ': ' + face[k] + ';';
      return css + ' }';
    };
    if (!('fonts' in document) && has('EventTarget')) {
      var fonts = new EventTarget();
      var faces = new Map();
      var remove = function (face) {
        var style = faces.get(face);
        if (!style) return false;
        if (style.parentNode) style.parentNode.removeChild(style);
        return faces['delete'](face);
      };
      var members = {
        add: function (face) {
          if (!(face instanceof FontFace)) throw new TypeError("Failed to execute 'add' on 'FontFaceSet': parameter 1 is not of type 'FontFace'.");
          if (!faces.has(face)) {
            var style = document.createElement('style');
            style.textContent = ruleOf(face);
            (document.head || document.documentElement).appendChild(style);
            faces.set(face, style);
          }
          return fonts;
        },
        'delete': remove,
        clear: function () { listOf(faces.keys()).forEach(remove); },
        has: function (face) { return faces.has(face); },
        forEach: function (fn, self) { listOf(faces.keys()).forEach(function (face) { fn.call(self, face, face, fonts); }); },
        keys: function () { return faces.keys(); },
        values: function () { return faces.keys(); },
        entries: function () { return listOf(faces.keys()).map(function (f) { return [f, f]; })[Symbol.iterator](); },
        check: function () { return true; },
        load: function () { return Promise.resolve(listOf(faces.keys())); }
      };
      members[Symbol.iterator] = members.values;
      Object.getOwnPropertyNames(members).concat([Symbol.iterator]).forEach(function (name) {
        Object.defineProperty(fonts, name, { value: members[name], writable: true, configurable: true });
      });
      getter(fonts, 'size', function () { return faces.size; });
      getter(fonts, 'status', function () { return 'loaded'; });
      Object.defineProperty(fonts, 'ready', { value: Promise.resolve(fonts), enumerable: true, configurable: true });
      interfaceOf('FontFaceSet', fonts);
      Object.defineProperty(document, 'fonts', { value: fonts, enumerable: true, configurable: true });
    }
  }

  // ---- document ----
  var DP = has('Document') ? Document.prototype : null;
  if (DP) {
    method(DP, 'createAttribute', function createAttribute(name) {
      name = String(name).toLowerCase();
      if (!name || /[\s"'>\/=]/.test(name)) throw new DOMException("Failed to execute 'createAttribute' on 'Document': The localName provided ('" + name + "') contains an invalid character.", 'InvalidCharacterError');
      return { name: name, localName: name, nodeName: name, value: '', nodeType: 2, namespaceURI: null, prefix: null, specified: true, ownerElement: null };
    });
    method(DP, 'exitPointerLock', function exitPointerLock() {});
    if (!('dir' in document)) {
      getter(DP, 'dir', function () { return (this.documentElement && this.documentElement.getAttribute('dir')) || ''; },
             function (v) { if (this.documentElement) this.documentElement.setAttribute('dir', v); });
    }
    if (!('embeds' in document)) getter(DP, 'embeds', function () { return this.getElementsByTagName('embed'); });
    if (!('lastModified' in document)) {
      getter(DP, 'lastModified', function () {
        var d = new Date(), two = function (n) { return (n < 10 ? '0' : '') + n; };
        return two(d.getMonth() + 1) + '/' + two(d.getDate()) + '/' + d.getFullYear() + ' ' + two(d.getHours()) + ':' + two(d.getMinutes()) + ':' + two(d.getSeconds());
      });
    }
    ['visibilitychange', 'readystatechange', 'selectionchange', 'fullscreenchange'].forEach(function (type) {
      var name = 'on' + type;
      if (name in document) return;
      getter(DP, name, function () { return null; }, function (v) {
        // An own data property, which the event dispatch calls
        Object.defineProperty(this, name, { value: typeof v === 'function' ? v : null, writable: true, configurable: true, enumerable: true });
      });
    });
    // The parser keeps only whether the document is in no-quirks mode, which
    // is what <!doctype html> chooses
    if (has('DocumentType') && document.doctype === null) {
      var doctypes = new WeakMap();
      getter(DP, 'doctype', function () {
        if (this.compatMode !== 'CSS1Compat' || !this.documentElement) return null;
        var type = doctypes.get(this);
        if (type) return type;
        type = Object.create(DocumentType.prototype);
        var fields = { name: 'html', publicId: '', systemId: '', nodeType: 10, nodeName: 'html', nodeValue: null, textContent: null,
                       ownerDocument: this, parentNode: this, parentElement: null, childNodes: [], firstChild: null, lastChild: null,
                       previousSibling: null, nextSibling: this.documentElement, isConnected: true };
        for (var k in fields) Object.defineProperty(type, k, { value: fields[k], configurable: true });
        doctypes.set(this, type);
        return type;
      });
    }
  }

  // ---- Forms ----
  // By interface name: an element made just to ask it would stay in memory
  var interfaceOf = { textarea: 'TextArea' };
  var elementProto = function (tag) {
    var C = window['HTML' + (interfaceOf[tag] || tag.charAt(0).toUpperCase() + tag.slice(1)) + 'Element'];
    return typeof C === 'function' && C !== window.HTMLElement ? C.prototype : null;
  };
  var labelable = 'button,input:not([type=hidden]),meter,output,progress,select,textarea';
  var labelProto = elementProto('label');
  if (labelProto && !('control' in labelProto)) {
    getter(labelProto, 'control', function () {
      if (this.hasAttribute('for')) {
        var root = this.getRootNode(), id = this.getAttribute('for');
        var found = id && root.getElementById ? root.getElementById(id) : null;
        return found && found.matches(labelable) ? found : null;
      }
      return this.querySelector(labelable);
    });
    getter(labelProto, 'form', function () { return this.control ? this.control.form : null; });
  }
  ['button', 'input', 'meter', 'output', 'progress', 'select', 'textarea'].forEach(function (tag) {
    var P = elementProto(tag);
    if (!P || 'labels' in P) return;
    getter(P, 'labels', function () {
      if (this.type === 'hidden') return null;
      var control = this;
      return this.getRootNode().querySelectorAll('label').filter(function (label) { return label.control === control; });
    });
  });
  // form.action, button.formAction: the URL they submit to
  var urlAttribute = function (P, name, attribute) {
    if (!P) return;
    getter(P, name, function () {
      var given = this.getAttribute(attribute), base = this.ownerDocument.baseURI || location.href;
      if (!given) return this.ownerDocument.URL || base;
      try { return new URL(given, base).href; } catch (e) { return given; }
    }, function (v) { this.setAttribute(attribute, v); });
  };
  urlAttribute(elementProto('form'), 'action', 'action');
  urlAttribute(elementProto('button'), 'formAction', 'formaction');
  urlAttribute(elementProto('input'), 'formAction', 'formaction');
  var numberAttribute = function (P, name, attribute, missing) {
    if (!P || name in P) return;
    getter(P, name, function () {
      var n = parseInt(this.getAttribute(attribute), 10);
      return n >= 0 ? n : missing;
    }, function (v) { this.setAttribute(attribute, String(Math.trunc(v) || 0)); });
  };
  [elementProto('input'), elementProto('textarea')].forEach(function (P) {
    numberAttribute(P, 'maxLength', 'maxlength', -1);
    numberAttribute(P, 'minLength', 'minlength', -1);
  });
  numberAttribute(elementProto('input'), 'size', 'size', 20);
  numberAttribute(elementProto('select'), 'size', 'size', 0);
  numberAttribute(elementProto('textarea'), 'rows', 'rows', 2);
  numberAttribute(elementProto('textarea'), 'cols', 'cols', 20);

  var IP = elementProto('input');
  if (IP && !('valueAsNumber' in IP)) {
    var dayMs = 86400000;
    var toNumber = function (input) {
      var v = input.value;
      if (v === '') return NaN;
      switch (input.type) {
        case 'number': case 'range': return Number(v);
        case 'date': return Date.parse(v + 'T00:00:00Z');
        case 'datetime-local': return Date.parse(v + 'Z');
        case 'time': { var t = /^(\d\d):(\d\d)(?::(\d\d(?:\.\d+)?))?$/.exec(v); return t ? (t[1] * 60 + +t[2]) * 60000 + Number(t[3] || 0) * 1000 : NaN; }
        case 'month': { var m = /^(\d{4,})-(\d\d)$/.exec(v); return m ? (m[1] - 1970) * 12 + (m[2] - 1) : NaN; }
        default: return NaN;
      }
    };
    var fromNumber = function (input, n) {
      if (n !== n) return '';
      switch (input.type) {
        case 'date': return new Date(n).toISOString().slice(0, 10);
        case 'datetime-local': return new Date(n).toISOString().slice(0, 16);
        case 'time': return new Date(((n % dayMs) + dayMs) % dayMs).toISOString().slice(11, 16);
        case 'month': { var year = 1970 + Math.floor(n / 12), month = ((n % 12) + 12) % 12 + 1; return year + '-' + (month < 10 ? '0' : '') + month; }
        default: return String(n);
      }
    };
    var numeric = { number: 1, range: 1, date: 1, 'datetime-local': 1, time: 1, month: 1 };
    getter(IP, 'valueAsNumber', function () { return toNumber(this); }, function (v) {
      if (!own(numeric, this.type)) throw new DOMException("Failed to set the 'valueAsNumber' property on 'HTMLInputElement': This input element does not support Number values.", 'InvalidStateError');
      this.value = fromNumber(this, Number(v));
    });
    getter(IP, 'valueAsDate', function () {
      if (this.type !== 'date' && this.type !== 'time' && this.type !== 'month') return null;
      var n = toNumber(this);
      return n !== n ? null : new Date(this.type === 'month' ? Date.UTC(1970, n, 1) : n);
    }, function (d) {
      if (this.type !== 'date' && this.type !== 'time' && this.type !== 'month') throw new DOMException("Failed to set the 'valueAsDate' property on 'HTMLInputElement': This input element does not support Date values.", 'InvalidStateError');
      this.value = d === null ? '' : fromNumber(this, this.type === 'month' ? (d.getUTCFullYear() - 1970) * 12 + d.getUTCMonth() : d.getTime());
    });
    // The step in the units of valueAsNumber (HTML §4.10.5.3.8)
    var stepUnit = { number: [1, 1], range: [1, 1], date: [1, dayMs], 'datetime-local': [60, 1000], time: [60, 1000], month: [1, 1] };
    var step = function (input, by, name) {
      var unit = own(stepUnit, input.type) ? stepUnit[input.type] : null;
      if (!unit || input.getAttribute('step') === 'any') throw new DOMException("Failed to execute '" + name + "' on 'HTMLInputElement': This form element does not have an allowed value step.", 'InvalidStateError');
      var size = parseFloat(input.getAttribute('step'));
      size = (size > 0 ? size : unit[0]) * unit[1];
      var limit = function (attribute) {
        var probe = input.getAttribute(attribute);
        return probe === null || probe === '' ? NaN : toNumber({ value: probe, type: input.type });
      };
      var min = limit('min'), max = limit('max'), base = min === min ? min : 0;
      var from = toNumber(input), n = from === from ? from : 0;
      var steps = (n - base) / size, whole = Math.round(steps);
      if (Math.abs(steps - whole) < 1e-7) n = base + (whole + by) * size;
      else n = base + (by > 0 ? Math.floor(steps) + by : Math.ceil(steps) + by) * size;
      if (min === min && n < min) n = min;
      if (max === max && n > max) n = base + Math.floor((max - base) / size + 1e-7) * size;
      if ((by > 0 && n < from) || (by < 0 && n > from)) return;
      input.value = fromNumber(input, Number(n.toPrecision(12)));
    };
    method(IP, 'stepUp', function stepUp(n) { step(this, n === undefined ? 1 : Math.trunc(n), 'stepUp'); });
    method(IP, 'stepDown', function stepDown(n) { step(this, n === undefined ? -1 : -Math.trunc(n), 'stepDown'); });
    if (!('list' in IP)) {
      getter(IP, 'list', function () {
        var id = this.getAttribute('list'), root = this.getRootNode();
        var found = id && root.getElementById ? root.getElementById(id) : null;
        return found && found.localName === 'datalist' ? found : null;
      });
    }
  }
})();
)JS";
}

const char* interfaceMembersScript() {
    return R"JS(
(function () {
  'use strict';
  var def = __zepraDefineGlobal;
  // The members of an object the page has one of, put on its interface's
  // prototype (WebIDL §3.7): attributes as accessors, operations as they are.
  // Runs last, when everything that adds members has.
  var place = function (name, object) {
    if (!object || typeof object !== 'object') return;
    if (typeof window[name] !== 'function') {
      var C = { [name]: function () { throw new TypeError('Illegal constructor'); } }[name];
      Object.setPrototypeOf(object, C.prototype);
      def(name, C);
    }
    var proto = window[name].prototype;
    if (Object.getPrototypeOf(object) !== proto) return;
    if (!Object.prototype.hasOwnProperty.call(proto, Symbol.toStringTag)) Object.defineProperty(proto, Symbol.toStringTag, { value: name, configurable: true });
    Object.getOwnPropertyNames(object).forEach(function (k) {
      var own = Object.getOwnPropertyDescriptor(object, k);
      if (!own.configurable || k.slice(0, 2) === '__') return;
      if (typeof own.value === 'function') {
        Object.defineProperty(proto, k, { value: own.value, writable: true, enumerable: true, configurable: true });
      } else {
        var read = own.get, write = own.set, value = own.value;
        var checked = function (self) { if (self !== object) throw new TypeError('Illegal invocation'); };
        var pair = {
          get [k]() { checked(this); return read ? read.call(object) : value; },
          set [k](v) { checked(this); write.call(object, v); }
        };
        var made = Object.getOwnPropertyDescriptor(pair, k);
        Object.defineProperty(proto, k, { get: made.get, set: write && made.set, enumerable: true, configurable: true });
      }
      delete object[k];
    });
  };
  place('Navigator', window.navigator);
  place('Performance', window.performance);
  place('Crypto', window.crypto);
  ['Screen', 'XMLHttpRequest'].forEach(function (name) {
    var C = window[name];
    if (typeof C === 'function' && !Object.prototype.hasOwnProperty.call(C.prototype, Symbol.toStringTag)) {
      Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
    }
  });
})();
)JS";
}

} // namespace Zepra::WebCore
