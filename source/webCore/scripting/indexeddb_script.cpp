// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file indexeddb_script.cpp
 * @brief The Indexed Database API in script, over __zepraIdbBackend
 *        (indexeddb_bindings.cpp).
 *
 * The backend keeps records as text in key order and knows nothing of
 * script values, so this side does what needs them:
 *  - keys: a value becomes text whose order is the order of keys (number <
 *    date < string < binary < array), and back
 *  - key paths: reading a record's key and its index keys out of a value,
 *    and writing a generated key into it
 *  - values: structuredClone() of what the page gives, then that copy as
 *    text (cycles and shared objects kept) and back
 *  - requests and transactions: a transaction's requests run one per task
 *    in the order they were made, each reporting with a success or error
 *    event that bubbles to the transaction and the database. A transaction
 *    is active while it is created and while one of its requests reports,
 *    microtasks included; in its next task it runs the next request, or
 *    with none left commits. A request that fails aborts the transaction
 *    unless the error event is cancelled; so does a listener that throws.
 *  - opening: open and delete requests of a database run one at a time, in
 *    order, across the pages of the origin. A version change sends
 *    versionchange to the other connections, blocked to the request while
 *    one stays open, and then runs the upgrade transaction.
 *  - a connection the browser closed (the user cleared the site's data):
 *    its transactions abort and the database gets a close event
 *
 * Not done: Blob and File values (a DataCloneError), getAllRecords().
 */

#include "scripting/indexeddb_script.hpp"

#include <string>

namespace Zepra::WebCore {

namespace {

// The script in pieces: some compilers limit the length of one string literal
const char* const kParts[] = {
R"JS((function (global) {
  var B = typeof __zepraIdbBackend === 'object' ? __zepraIdbBackend : null;
  if (!B || typeof B.connect !== 'function' || typeof DOMException !== 'function' || typeof Event !== 'function') return;
  var postTask = typeof __zepraPostTask === 'function' ? __zepraPostTask : function (f) { setTimeout(f, 0); };
  var define = typeof __zepraDefineGlobal === 'function' ? __zepraDefineGlobal : function (n, v) { global[n] = v; };
  var DOMError = DOMException, EventCtor = Event;
  var cloneFn = typeof structuredClone === 'function' ? structuredClone : null;
  var hasOwn = Object.prototype.hasOwnProperty, toStr = Object.prototype.toString, isArray = Array.isArray;
  var MAX_SAFE = 9007199254740991, MAX_GENERATOR = 9007199254740992;

  // ---- small helpers ----
  var domError = function (name, message) { return new DOMError(message, name); };
  // The backend refused a name that is too long, or one thing too many
  var overLimit = function (where) { return domError('QuotaExceededError', where + 'A limit for this origin was reached.'); };
  var failed = function (iface, member, why) { return "Failed to execute '" + member + "' on '" + iface + "': " + why; };
  // Straight to the browser: the page may replace reportError, and the error
  // may be one it is not to read (VM::wasThrownMuted)
  var report = __zepraReportThrown;
  var getter = function (proto, name, get, set) {
    var desc = { get: get, enumerable: true, configurable: true };
    if (set) desc.set = set;
    Object.defineProperty(proto, name, desc);
  };
  var method = function (proto, name, fn) {
    Object.defineProperty(proto, name, { value: fn, writable: true, enumerable: true, configurable: true });
  };
  var constant = function (target, name, value) {
    Object.defineProperty(target, name, { value: value, writable: true, enumerable: false, configurable: true });
  };
  // The state of an IDB object: a hidden own property, checked on every call
  var make = function (proto, state) {
    var o = Object.create(proto);
    Object.defineProperty(o, '__idb', { value: state });
    state.obj = o;
    return o;
  };
  var stateOf = function (o, kind, other) {
    var s = o !== null && o !== undefined ? o.__idb : null;
    if (!s || (s.kind !== kind && s.kind !== other)) throw new TypeError('Illegal invocation');
    return s;
  };
  var iface = function (name, parent) {
    var C = function () { throw new TypeError('Illegal constructor'); };
    try { Object.defineProperty(C, 'name', { value: name, configurable: true }); } catch (e) {}
    C.prototype = Object.create(parent ? parent.prototype : Object.prototype);
    constant(C.prototype, 'constructor', C);
    if (typeof Symbol === 'function' && Symbol.toStringTag) {
      try { Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true }); } catch (e) {}
    }
    define(name, C);
    return C;
  };
  // A sorted list of names with DOMStringList's contains() and item()
  var nameList = function (names) {
    var list = names.slice().sort();
    constant(list, 'contains', function (name) { return list.indexOf(String(name)) >= 0; });
    constant(list, 'item', function (i) { i = i >>> 0; return i < list.length ? list[i] : null; });
    return list;
  };
  var HEX = [];
  for (var hi = 0; hi < 256; hi++) HEX.push((hi < 16 ? '0' : '') + hi.toString(16));
  var hexOfBytes = function (bytes) {
    var out = [];
    for (var i = 0; i < bytes.length; i++) out.push(HEX[bytes[i]]);
    return out.join('');
  };
  var bytesOfHex = function (text, from, to) {
    var bytes = new Uint8Array((to - from) >> 1);
    for (var i = from, n = 0; i < to; i += 2) bytes[n++] = parseInt(text.substr(i, 2), 16);
    return bytes;
  };
  // The bytes of an ArrayBuffer or a view on one, else null
  var bytesOf = function (v) {
    if (typeof ArrayBuffer !== 'function' || typeof Uint8Array !== 'function') return null;
    var tag = toStr.call(v);
    try {
      if (tag === '[object ArrayBuffer]') return new Uint8Array(v);
      if (ArrayBuffer.isView && ArrayBuffer.isView(v)) return new Uint8Array(v.buffer, v.byteOffset, v.byteLength);
    } catch (e) {}
    return null;
  };

  // ---- keys ----
  // A key travels as text whose order (by character) is the order of the
  // keys: a type digit (1 number, 2 date, 3 string, 4 binary, 5 array), then
  //  - number, date: 16 hex digits from the backend (ordered like the value)
  //  - string: 4 hex digits per code unit, then a space
  //  - binary: 2 hex digits per byte, then a space
  //  - array: its members, then a space
  // The space sorts below every digit, so a prefix sorts first.
  var valueToKey = function (v, seen) {
    var t = typeof v;
    if (t === 'number') return v !== v ? null : '1' + B.numKey(v === 0 ? 0 : v);
    if (t === 'string') {
      var units = [];
      for (var i = 0; i < v.length; i++) { var c = v.charCodeAt(i); units.push(HEX[c >> 8] + HEX[c & 255]); }
      return '3' + units.join('') + ' ';
    }
    if (t !== 'object' || v === null) return null;
    if (toStr.call(v) === '[object Date]') {
      var ms;
      try { ms = Date.prototype.getTime.call(v); } catch (e) { return null; }
      return ms !== ms ? null : '2' + B.numKey(ms === 0 ? 0 : ms);
    }
    if (isArray(v)) {
      seen = seen || [];
      if (seen.indexOf(v) >= 0) return null;
      seen.push(v);
      var parts = [], len = v.length;
      for (var j = 0; j < len; j++) {
        if (!hasOwn.call(v, j)) return null;
        var k = valueToKey(v[j], seen);
        if (k === null) return null;
        parts.push(k);
      }
      seen.pop();
      return '5' + parts.join('') + ' ';
    }
    var bytes = bytesOf(v);
    if (bytes) return '4' + hexOfBytes(bytes) + ' ';
    return null;
  };
  var readKey = function (s, p) {
    var tag = s.charAt(p.i++), end, n;
    if (tag === '1' || tag === '2') {
      n = B.keyNum(s.substr(p.i, 16));
      p.i += 16;
      return tag === '1' ? n : new Date(n);
    }
    if (tag === '3') {
      end = s.indexOf(' ', p.i);
      var text = '';
      for (var i = p.i; i < end; i += 4) text += String.fromCharCode(parseInt(s.substr(i, 4), 16));
      p.i = end + 1;
      return text;
    }
    if (tag === '4') {
      end = s.indexOf(' ', p.i);
      var bytes = bytesOfHex(s, p.i, end);
      p.i = end + 1;
      return bytes.buffer;
    }
    var list = [];
    while (s.charAt(p.i) !== ' ') list.push(readKey(s, p));
    p.i++;
    return list;
  };
  var keyToValue = function (key) { return readKey(key, { i: 0 }); };
  var needKey = function (v, where) {
    var k = valueToKey(v);
    if (k === null) throw domError('DataError', where + 'The parameter is not a valid key.');
    return k;
  };

  // ---- key paths ----
  var isIdentifier = function (name) {
    if (name.length === 0) return false;
    for (var i = 0; i < name.length; i++) {
      var c = name.charCodeAt(i);
      var letter = (c >= 65 && c <= 90) || (c >= 97 && c <= 122) || c === 36 || c === 95 || c >= 128;
      if (!letter && !(i > 0 && c >= 48 && c <= 57)) return false;
    }
    return true;
  };
  var validPathText = function (path) {
    if (path === '') return true;
    var parts = path.split('.');
    for (var i = 0; i < parts.length; i++) if (!isIdentifier(parts[i])) return false;
    return true;
  };
  // A keyPath argument as stored: null, a string or an array of strings
  var readKeyPath = function (value, where) {
    if (value === undefined || value === null) return null;
    var path;
    if (isArray(value)) {
      path = [];
      for (var i = 0; i < value.length; i++) path.push(String(value[i]));
      if (path.length === 0) throw domError('SyntaxError', where + 'The keyPath argument contains an invalid key path.');
      for (var j = 0; j < path.length; j++) {
        if (!validPathText(path[j])) throw domError('SyntaxError', where + 'The keyPath argument contains an invalid key path.');
      }
      return path;
    }
    path = String(value);
    if (!validPathText(path)) throw domError('SyntaxError', where + 'The keyPath argument contains an invalid key path.');
    return path;
  };
  var NONE = {};
  // The value a key path names in `value`; NONE when it is not there
  var evaluatePath = function (value, path) {
    if (isArray(path)) {
      var out = [];
      for (var i = 0; i < path.length; i++) {
        var member = evaluatePath(value, path[i]);
        if (member === NONE) return NONE;
        out.push(member);
      }
      return out;
    }
    if (path === '') return value;
    var parts = path.split('.');
    for (var j = 0; j < parts.length; j++) {
      var id = parts[j];
      if (typeof value === 'string' && id === 'length') { value = value.length; continue; }
      if (isArray(value) && id === 'length') { value = value.length; continue; }
      if (value === null || typeof value !== 'object') return NONE;
      var tag = toStr.call(value);
      if ((tag === '[object Blob]' || tag === '[object File]') &&
          (id === 'size' || id === 'type' || (tag === '[object File]' && (id === 'name' || id === 'lastModified')))) {
        value = value[id];
        continue;
      }
      if (!hasOwn.call(value, id)) return NONE;
      value = value[id];
      if (value === undefined) return NONE;
    }
    return value;
  };
  var canInjectKey = function (value, path) {
    var parts = path.split('.');
    for (var i = 0; i < parts.length - 1; i++) {
      if (value === null || typeof value !== 'object') return false;
      if (!hasOwn.call(value, parts[i])) return true;
      value = value[parts[i]];
    }
    return value !== null && typeof value === 'object';
  };
  var setOwn = function (o, k, v) {
    Object.defineProperty(o, k, { value: v, writable: true, enumerable: true, configurable: true });
  };
  var injectKey = function (value, path, key) {
    var parts = path.split('.');
    for (var i = 0; i < parts.length - 1; i++) {
      if (!hasOwn.call(value, parts[i])) setOwn(value, parts[i], {});
      value = value[parts[i]];
    }
    setOwn(value, parts[parts.length - 1], key);
  };
  // The keys an index holds for a record's value (none when the path gives no valid key)
  var indexKeysOf = function (value, index) {
    var found = evaluatePath(value, index.keyPath);
    if (found === NONE) return [];
    if (index.multiEntry && isArray(found)) {
      var keys = [];
      for (var i = 0; i < found.length; i++) {
        if (!hasOwn.call(found, i)) continue;
        var k = valueToKey(found[i]);
        if (k !== null && keys.indexOf(k) < 0) keys.push(k);
      }
      return keys;
    }
    var key = valueToKey(found);
    return key === null ? [] : [key];
  };

  // ---- stored values ----
  // A record's value is kept as text: one character per kind, lengths and
  // numbers in decimal, an object seen before as ^<its number>.
  var VIEW_KINDS = ['Int8Array', 'Uint8Array', 'Uint8ClampedArray', 'Int16Array', 'Uint16Array', 'Int32Array', 'Uint32Array',
                    'Float32Array', 'Float64Array', 'BigInt64Array', 'BigUint64Array', 'DataView'];
  var ERROR_KINDS = ['Error', 'EvalError', 'RangeError', 'ReferenceError', 'SyntaxError', 'TypeError', 'URIError'];
  // The constructors a stored value may name, as they were when the page began
  var KINDS = {};
  if (typeof Int8Array === 'function') KINDS.Int8Array = Int8Array;
  if (typeof Uint8Array === 'function') KINDS.Uint8Array = Uint8Array;
  if (typeof Uint8ClampedArray === 'function') KINDS.Uint8ClampedArray = Uint8ClampedArray;
  if (typeof Int16Array === 'function') KINDS.Int16Array = Int16Array;
  if (typeof Uint16Array === 'function') KINDS.Uint16Array = Uint16Array;
  if (typeof Int32Array === 'function') KINDS.Int32Array = Int32Array;
  if (typeof Uint32Array === 'function') KINDS.Uint32Array = Uint32Array;
  if (typeof Float32Array === 'function') KINDS.Float32Array = Float32Array;
  if (typeof Float64Array === 'function') KINDS.Float64Array = Float64Array;
  if (typeof BigInt64Array === 'function') KINDS.BigInt64Array = BigInt64Array;
  if (typeof BigUint64Array === 'function') KINDS.BigUint64Array = BigUint64Array;
  if (typeof DataView === 'function') KINDS.DataView = DataView;
  if (typeof EvalError === 'function') KINDS.EvalError = EvalError;
)JS",
R"JS(  if (typeof RangeError === 'function') KINDS.RangeError = RangeError;
  if (typeof ReferenceError === 'function') KINDS.ReferenceError = ReferenceError;
  if (typeof SyntaxError === 'function') KINDS.SyntaxError = SyntaxError;
  if (typeof TypeError === 'function') KINDS.TypeError = TypeError;
  if (typeof URIError === 'function') KINDS.URIError = URIError;
  var kindOf = function (name, fallback) {
    if (hasOwn.call(KINDS, name)) return KINDS[name];
    if (fallback) return fallback;
    throw domError('DataError', 'The stored value could not be read.');
  };
  var numberText = function (n) {
    if (n !== n) return 'NaN';
    if (n === 0) return 1 / n < 0 ? '-0' : '0';
    return String(n);
  };
  var isIndex = function (key, length) {
    var n = +key;
    return n >= 0 && n < length && n % 1 === 0 && String(n) === key;
  };
  var setMember = function (o, key, value) {
    if (isArray(o) && isIndex(key, 4294967295)) o[+key] = value;
    else if (key === '__proto__') setOwn(o, key, value);
    else o[key] = value;
  };
  var serialize = function (root, where) {
    var out = [], seen = typeof Map === 'function' ? new Map() : null, order = [], count = 0;
    var text = function (s) { out.push(s.length + ':' + s); };
    var known = function (o) {
      var at;
      if (seen) {
        at = seen.get(o);
        if (at !== undefined) return at;
        seen.set(o, count++);
        return -1;
      }
      at = order.indexOf(o);
      if (at >= 0) return at;
      order.push(o);
      return -1;
    };
    var refuse = function (what) {
      throw domError('DataCloneError', where + what + ' could not be cloned.');
    };
    var write = function (v) {
      var t = typeof v;
      if (v === undefined) { out.push('u'); return; }
      if (v === null) { out.push('n'); return; }
      if (t === 'boolean') { out.push(v ? 't' : 'f'); return; }
      if (t === 'number') { out.push('d' + numberText(v) + ';'); return; }
      if (t === 'string') { out.push('s'); text(v); return; }
      if (t === 'bigint') { out.push('g' + v.toString() + ';'); return; }
      if (t !== 'object') refuse(t === 'function' ? 'A function' : 'A ' + t);
      var at = known(v);
      if (at >= 0) { out.push('^' + at + ';'); return; }
      var tag = toStr.call(v), keys, i;
      if (isArray(v)) {
        var len = v.length, present = 0;
        keys = Object.keys(v);
        if (len > keys.length * 4 + 1024) {
          // Mostly holes: only what is there
          out.push('a' + len + ';' + keys.length + ';');
          for (i = 0; i < keys.length; i++) { text(keys[i]); write(v[keys[i]]); }
          return;
        }
        out.push('A' + len + ';');
        for (i = 0; i < len; i++) {
          if (hasOwn.call(v, i)) { present++; write(v[i]); }
          else out.push('h');
        }
        // Then the properties that are not indices
        out.push((keys.length > present ? keys.length - present : 0) + ';');
        for (i = 0; keys.length > present && i < keys.length; i++) {
          if (isIndex(keys[i], len)) continue;
          text(keys[i]);
          write(v[keys[i]]);
        }
        return;
      }
      if (tag === '[object Date]') { out.push('D' + numberText(Date.prototype.getTime.call(v)) + ';'); return; }
      if (tag === '[object RegExp]') { out.push('R'); text(v.source); text(v.flags === undefined ? '' : String(v.flags)); return; }
      if (tag === '[object Boolean]') { out.push(Boolean.prototype.valueOf.call(v) ? 'Bt' : 'Bf'); return; }
      if (tag === '[object Number]') { out.push('N' + numberText(Number.prototype.valueOf.call(v)) + ';'); return; }
      if (tag === '[object String]') { out.push('T'); text(String.prototype.valueOf.call(v)); return; }
      if (tag === '[object Map]') {
        out.push('M' + v.size + ';');
        v.forEach(function (value, key) { write(key); write(value); });
        return;
      }
      if (tag === '[object Set]') {
        out.push('S' + v.size + ';');
        v.forEach(function (value) { write(value); });
        return;
      }
      if (tag === '[object ArrayBuffer]') { out.push('b' + hexOfBytes(new Uint8Array(v)) + ';'); return; }
      var kind = tag.substring(8, tag.length - 1);
      // A view whose tag does not name it is named by its constructor
      if (VIEW_KINDS.indexOf(kind) < 0 && typeof ArrayBuffer === 'function' && ArrayBuffer.isView && ArrayBuffer.isView(v) && v.constructor) kind = String(v.constructor.name);
      if (VIEW_KINDS.indexOf(kind) >= 0 && typeof ArrayBuffer === 'function' && ArrayBuffer.isView(v)) {
        out.push('V');
        text(kind);
        write(v.buffer);
        out.push(v.byteOffset + ';' + (kind === 'DataView' ? v.byteLength : v.length) + ';');
        return;
      }
      if (tag === '[object Error]') {
        out.push('E');
        text(ERROR_KINDS.indexOf(String(v.name)) >= 0 ? String(v.name) : 'Error');
        write(v.message === undefined ? undefined : String(v.message));
        write(v.stack === undefined ? undefined : String(v.stack));
        return;
      }
      if (tag !== '[object Object]') refuse(kind === '' ? 'An object' : 'A ' + kind + ' object');
      keys = Object.keys(v);
      out.push('O' + keys.length + ';');
      for (i = 0; i < keys.length; i++) { text(keys[i]); write(v[keys[i]]); }
    };
    write(root);
    return out.join('');
  };
  var deserialize = function (s) {
    var i = 0, objects = [];
    var number = function () { var end = s.indexOf(';', i), n = s.substring(i, end); i = end + 1; return n; };
    var text = function () {
      var colon = s.indexOf(':', i), len = +s.substring(i, colon), v = s.substr(colon + 1, len);
      i = colon + 1 + len;
      return v;
    };
    var keep = function (o) { objects.push(o); return o; };
    var read = function () {
      var c = s.charAt(i++), n, k, o, slot, made;
      switch (c) {
        case 'u': return undefined;
        case 'n': return null;
        case 't': return true;
        case 'f': return false;
        case 'd': return Number(number());
        case 's': return text();
        case 'g': return BigInt(number());
        case '^': return objects[+number()];
        case 'D': return keep(new Date(Number(number())));
        case 'R': k = text(); return keep(new RegExp(k, text()));
        case 'B': return keep(new Boolean(s.charAt(i++) === 't'));
        case 'N': return keep(new Number(Number(number())));
        case 'T': return keep(new String(text()));
        case 'A':
          n = +number();
          o = keep([]);
          for (k = 0; k < n; k++) {
            if (s.charAt(i) === 'h') i++;
            else o[k] = read();
          }
          if (o.length < n) o.length = n;
          for (k = +number(); k > 0; k--) { slot = text(); setMember(o, slot, read()); }
          return o;
        case 'a':
          n = +number();
          o = keep([]);
          for (k = +number(); k > 0; k--) { slot = text(); setMember(o, slot, read()); }
          if (o.length < n) o.length = n;
          return o;
        case 'O':
          o = keep({});
          for (k = +number(); k > 0; k--) { slot = text(); setMember(o, slot, read()); }
          return o;
        case 'M':
          o = keep(new Map());
          for (k = +number(); k > 0; k--) { slot = read(); o.set(slot, read()); }
          return o;
        case 'S':
          o = keep(new Set());
          for (k = +number(); k > 0; k--) o.add(read());
          return o;
        case 'b':
          n = s.indexOf(';', i);
          o = bytesOfHex(s, i, n).buffer;
          i = n + 1;
          return keep(o);
        case 'V':
          slot = objects.length;
          objects.push(null);
          k = text();
          o = read();
          n = +number();
          made = kindOf(k, null);
          o = new made(o, n, +number());
          objects[slot] = o;
          return o;
        case 'E':
          k = text();
          n = read();
          made = kindOf(k, Error);
          o = keep(new made(n === undefined ? '' : n));
          if (n === undefined) { try { delete o.message; } catch (e) {} }
          n = read();
          if (n !== undefined) { try { Object.defineProperty(o, 'stack', { value: n, writable: true, configurable: true }); } catch (e) {} }
          return o;
      }
      throw domError('DataError', 'The stored value could not be read.');
    };
    return read();
  };
  var cloneValue = function (value, where) {
    var f = cloneFn || (typeof structuredClone === 'function' ? structuredClone : null);
    if (!f) return deserialize(serialize(value, where));
    return f(value);
  };

  // ---- events ----
  var targetProto = typeof EventTarget === 'function' ? EventTarget.prototype : Object.prototype;
  var Target = function () {};
  Target.prototype = Object.create(targetProto);
  method(Target.prototype, 'addEventListener', function (type, callback, options) {
    var s = this !== null && this !== undefined ? this.__idb : null;
    if (!s || !s.listeners) throw new TypeError('Illegal invocation');
    if (callback === null || callback === undefined) return;
    type = String(type);
    var capture = options === true || !!(options && typeof options === 'object' && options.capture);
    var once = !!(options && typeof options === 'object' && options.once);
    var list = s.listeners[type] || (s.listeners[type] = []);
    for (var i = 0; i < list.length; i++) if (list[i].callback === callback && list[i].capture === capture) return;
    list.push({ callback: callback, capture: capture, once: once, removed: false, attribute: false });
  });
  method(Target.prototype, 'removeEventListener', function (type, callback, options) {
    var s = this !== null && this !== undefined ? this.__idb : null;
    if (!s || !s.listeners) throw new TypeError('Illegal invocation');
    var capture = options === true || !!(options && typeof options === 'object' && options.capture);
    var list = s.listeners[String(type)];
    if (!list) return;
    for (var i = 0; i < list.length; i++) {
      if (!list[i].attribute && list[i].callback === callback && list[i].capture === capture) {
        list[i].removed = true;
        list.splice(i, 1);
        return;
      }
    }
  });
  var setOnEvent = function (ev, name, value) {
    try { Object.defineProperty(ev, name, { value: value, configurable: true, enumerable: true, writable: true }); }
    catch (e) { try { ev[name] = value; } catch (e2) {} }
  };
  // Dispatches `ev` at `target`, whose ancestors (nearest first) take part
  // in the capture and bubble phases. True when a listener threw.
  var dispatch = function (target, ev, parents) {
    var threw = false, stopped = false, stoppedNow = false, type = String(ev.type);
    setOnEvent(ev, 'target', target);
    setOnEvent(ev, 'srcElement', target);
    setOnEvent(ev, 'stopPropagation', function () { stopped = true; });
    setOnEvent(ev, 'stopImmediatePropagation', function () { stopped = stoppedNow = true; });
    var invoke = function (node, phase) {
      var s = node.__idb, list = s.listeners[type];
      if (!list || list.length === 0) return;
      setOnEvent(ev, 'currentTarget', node);
      setOnEvent(ev, 'eventPhase', phase);
      list = list.slice();
      for (var i = 0; i < list.length && !stoppedNow; i++) {
        var entry = list[i];
        if (entry.removed) continue;
        if (phase === 1 && !entry.capture) continue;
        if (phase === 3 && entry.capture) continue;
        if (entry.once) {
          entry.removed = true;
          var at = s.listeners[type].indexOf(entry);
          if (at >= 0) s.listeners[type].splice(at, 1);
        }
        var callback = entry.attribute ? s.handlers[type] : entry.callback;
        try {
          if (typeof callback === 'function') callback.call(node, ev);
          else if (callback && typeof callback.handleEvent === 'function') callback.handleEvent(ev);
        } catch (e) {
          threw = true;
          report(e);
        }
      }
    };
    var i;
)JS",
R"JS(    for (i = parents.length - 1; i >= 0 && !stopped; i--) invoke(parents[i], 1);
    if (!stopped) invoke(target, 2);
    if (ev.bubbles) for (i = 0; i < parents.length && !stopped; i++) invoke(parents[i], 3);
    setOnEvent(ev, 'currentTarget', null);
    setOnEvent(ev, 'eventPhase', 0);
    return threw;
  };
  var parentsOf = function (s) {
    if (s.kind === 'request') return s.ts ? [s.ts.obj, s.ts.dbs.obj] : [];
    if (s.kind === 'tx') return [s.dbs.obj];
    return [];
  };
  method(Target.prototype, 'dispatchEvent', function (ev) {
    var s = this !== null && this !== undefined ? this.__idb : null;
    if (!s || !s.listeners) throw new TypeError('Illegal invocation');
    if (ev === null || typeof ev !== 'object') throw new TypeError(failed('EventTarget', 'dispatchEvent', "parameter 1 is not of type 'Event'."));
    dispatch(this, ev, parentsOf(s));
    return !ev.defaultPrevented;
  });
  // An on<type> attribute: its handler runs where it was first set among the listeners
  var handler = function (proto, type) {
    getter(proto, 'on' + type, function () {
      var s = this !== null && this !== undefined ? this.__idb : null;
      if (!s || !s.listeners) throw new TypeError('Illegal invocation');
      var f = s.handlers[type];
      return f === undefined ? null : f;
    }, function (f) {
      var s = this !== null && this !== undefined ? this.__idb : null;
      if (!s || !s.listeners) throw new TypeError('Illegal invocation');
      var list = s.listeners[type] || (s.listeners[type] = []), i, at = -1;
      for (i = 0; i < list.length; i++) if (list[i].attribute) at = i;
      if (typeof f !== 'function' && !(f !== null && typeof f === 'object')) {
        s.handlers[type] = null;
        if (at >= 0) { list[at].removed = true; list.splice(at, 1); }
        return;
      }
      s.handlers[type] = f;
      if (at < 0) list.push({ callback: null, capture: false, once: false, removed: false, attribute: true });
    });
  };
  var makeEvent = function (type, bubbles, cancelable) {
    return new EventCtor(type, { bubbles: !!bubbles, cancelable: !!cancelable });
  };
  var targetState = function (state) {
    state.listeners = {};
    state.handlers = {};
    return state;
  };

  var IDBVersionChangeEvent = function IDBVersionChangeEvent(type, init) {
    if (!(this instanceof IDBVersionChangeEvent)) throw new TypeError("Failed to construct 'IDBVersionChangeEvent': Please use the 'new' operator.");
    if (arguments.length < 1) throw new TypeError("Failed to construct 'IDBVersionChangeEvent': 1 argument required, but only 0 present.");
    var ev = new EventCtor(String(type), init === undefined || init === null ? {} : init);
    try { Object.setPrototypeOf(ev, IDBVersionChangeEvent.prototype); } catch (e) {}
    var oldVersion = init && init.oldVersion !== undefined ? Number(init.oldVersion) : 0;
    var newVersion = init && init.newVersion !== undefined && init.newVersion !== null ? Number(init.newVersion) : null;
    setOnEvent(ev, 'oldVersion', oldVersion);
    setOnEvent(ev, 'newVersion', newVersion);
    return ev;
  };
  IDBVersionChangeEvent.prototype = Object.create(EventCtor.prototype);
  constant(IDBVersionChangeEvent.prototype, 'constructor', IDBVersionChangeEvent);
  define('IDBVersionChangeEvent', IDBVersionChangeEvent);
  var versionEvent = function (type, oldVersion, newVersion) {
    return new IDBVersionChangeEvent(type, { oldVersion: oldVersion, newVersion: newVersion });
  };

  // ---- interfaces ----
  var IDBRequest = iface('IDBRequest', Target);
  var IDBOpenDBRequest = iface('IDBOpenDBRequest', IDBRequest);
  var IDBTransaction = iface('IDBTransaction', Target);
  var IDBDatabase = iface('IDBDatabase', Target);
  var IDBObjectStore = iface('IDBObjectStore');
  var IDBIndex = iface('IDBIndex');
  var IDBCursor = iface('IDBCursor');
  var IDBCursorWithValue = iface('IDBCursorWithValue', IDBCursor);
  var IDBFactory = iface('IDBFactory');
  var IDBKeyRange = iface('IDBKeyRange');

  // ---- IDBKeyRange ----
  var makeRange = function (lower, upper, lowerOpen, upperOpen) {
    return make(IDBKeyRange.prototype, { kind: 'range', lower: lower, upper: upper, lowerOpen: !!lowerOpen, upperOpen: !!upperOpen });
  };
  var ALL = { lower: '', upper: '', lowerOpen: false, upperOpen: false };
  // A query argument as a range of keys ('' is no bound)
  var toRange = function (query, required, where) {
    if (query !== null && query !== undefined && query.__idb && query.__idb.kind === 'range') return query.__idb;
    if (query === undefined || query === null) {
      if (required) throw domError('DataError', where + 'No key or key range specified.');
      return ALL;
    }
    var key = needKey(query, where);
    return { lower: key, upper: key, lowerOpen: false, upperOpen: false };
  };
  var inRange = function (range, key) {
    if (range.lower !== '' && (key < range.lower || (range.lowerOpen && key === range.lower))) return false;
    if (range.upper !== '' && (key > range.upper || (range.upperOpen && key === range.upper))) return false;
    return true;
  };
  getter(IDBKeyRange.prototype, 'lower', function () {
    var s = stateOf(this, 'range');
    return s.lower === '' ? undefined : keyToValue(s.lower);
  });
  getter(IDBKeyRange.prototype, 'upper', function () {
    var s = stateOf(this, 'range');
    return s.upper === '' ? undefined : keyToValue(s.upper);
  });
  getter(IDBKeyRange.prototype, 'lowerOpen', function () { return stateOf(this, 'range').lowerOpen; });
  getter(IDBKeyRange.prototype, 'upperOpen', function () { return stateOf(this, 'range').upperOpen; });
  method(IDBKeyRange.prototype, 'includes', function (key) {
    var s = stateOf(this, 'range');
    if (arguments.length < 1) throw new TypeError(failed('IDBKeyRange', 'includes', '1 argument required, but only 0 present.'));
    return inRange(s, needKey(key, failed('IDBKeyRange', 'includes', '')));
  });
  method(IDBKeyRange, 'only', function (value) {
    if (arguments.length < 1) throw new TypeError(failed('IDBKeyRange', 'only', '1 argument required, but only 0 present.'));
    var key = needKey(value, failed('IDBKeyRange', 'only', ''));
    return makeRange(key, key, false, false);
  });
  method(IDBKeyRange, 'lowerBound', function (lower, open) {
    if (arguments.length < 1) throw new TypeError(failed('IDBKeyRange', 'lowerBound', '1 argument required, but only 0 present.'));
    return makeRange(needKey(lower, failed('IDBKeyRange', 'lowerBound', '')), '', open, true);
  });
  method(IDBKeyRange, 'upperBound', function (upper, open) {
    if (arguments.length < 1) throw new TypeError(failed('IDBKeyRange', 'upperBound', '1 argument required, but only 0 present.'));
    return makeRange('', needKey(upper, failed('IDBKeyRange', 'upperBound', '')), true, open);
  });
  method(IDBKeyRange, 'bound', function (lower, upper, lowerOpen, upperOpen) {
    if (arguments.length < 2) throw new TypeError(failed('IDBKeyRange', 'bound', '2 arguments required, but only ' + arguments.length + ' present.'));
    var where = failed('IDBKeyRange', 'bound', '');
    var lo = needKey(lower, where), hi = needKey(upper, where);
    if (lo > hi) throw domError('DataError', where + 'The lower key is greater than the upper key.');
    if (lo === hi && (lowerOpen || upperOpen)) throw domError('DataError', where + 'The lower key and upper key are equal and one of the bounds is open.');
    return makeRange(lo, hi, lowerOpen, upperOpen);
  });

  // ---- the event loop side: transactions, open requests, other pages ----
  var connections = {};      // connection id -> database state
  var waiting = [];          // transactions that could not start yet
  var jobs = [];             // open and delete requests in progress
  var wakePosted = false;

  var newRequest = function (proto, source, ts) {
    return make(proto, targetState({ kind: 'request', done: false, result: undefined, error: null, source: source, ts: ts,
                                     tx: ts ? ts.obj : null }));
  };
  var schedule = function (ts) {
    if (ts.scheduled || ts.state === 'finished') return;
    ts.scheduled = true;
    postTask(function () {
      ts.scheduled = false;
      step(ts);
    });
  };
  var forget = function (list, item) {
    var at = list.indexOf(item);
    if (at >= 0) list.splice(at, 1);
  };
  var postWake = function () {
    if (wakePosted) return;
    wakePosted = true;
    postTask(function () {
      wakePosted = false;
      wake();
    });
  };
  var finishClose = function (dbs) {
    if (dbs.closed) return;
    dbs.closed = true;
    dbs.lastNames = B.storeNames(dbs.conn) || dbs.lastNames || [];
    delete connections[dbs.conn];
    B.close(dbs.conn);
    postWake();
  };
  // A transaction ended: others may start, and a closing connection may close
  var transactionEnded = function (ts) {
    forget(ts.dbs.live, ts);
    forget(waiting, ts);
    if (ts.dbs.closePending && ts.dbs.live.length === 0) finishClose(ts.dbs);
    var again = waiting.slice();
    for (var i = 0; i < again.length; i++) schedule(again[i]);
  };
  var commitNow = function (ts) {
    if (ts.mode === 'versionchange') ts.lastNames = B.storeNames(ts.dbs.conn) || [];
    if (!B.txCommit(ts.id)) {
      // The browser closed the connection, and nothing was kept
      abortTransaction(ts, domError('AbortError', 'The connection was closed.'));
      return;
    }
    ts.state = 'finished';
    transactionEnded(ts);
    if (ts.dbs.upgrade === ts) ts.dbs.upgrade = null;
    dispatch(ts.obj, makeEvent('complete', false, false), [ts.dbs.obj]);
    if (ts.ended) ts.ended(true);
  };
  var abortTransaction = function (ts, error) {
    if (ts.state === 'finished') return;
    ts.state = 'finished';
    ts.error = error || null;
    B.txAbort(ts.id);
    if (ts.mode === 'versionchange') {
      ts.dbs.version = ts.oldVersion;
      ts.lastNames = B.storeNames(ts.dbs.conn) || [];
    }
    var pending = ts.queue;
    ts.queue = [];
    transactionEnded(ts);
    postTask(function () {
      for (var i = 0; i < pending.length; i++) {
        var req = pending[i].req;
        if (!req) continue;
        var rs = req.__idb;
        rs.done = true;
        rs.result = undefined;
        rs.error = domError('AbortError', 'The transaction was aborted, so the request cannot be fulfilled.');
        dispatch(req, makeEvent('error', true, true), [ts.obj, ts.dbs.obj]);
      }
      if (ts.dbs.upgrade === ts) ts.dbs.upgrade = null;
      dispatch(ts.obj, makeEvent('abort', true, false), [ts.dbs.obj]);
      if (ts.ended) ts.ended(false);
    });
  };
  // One turn of a transaction: its next request runs and reports, or with
  // nothing left to do the transaction commits
  var step = function (ts) {
    if (ts.state === 'finished') return;
    if (ts.state === 'active') ts.state = 'inactive';
    if (!ts.started) {
      if (!B.txCanStart(ts.id)) {
        if (waiting.indexOf(ts) < 0) waiting.push(ts);
        return;
      }
      ts.started = true;
      forget(waiting, ts);
    }
    if (ts.queue.length === 0) { commitNow(ts); return; }
    var op = ts.queue.shift(), result, error = null;
    try { result = op.run(); } catch (e) { error = e; }
    if (!op.req) {
      if (error) abortTransaction(ts, error);
      else schedule(ts);
      return;
    }
    var rs = op.req.__idb, threw, parents = [ts.obj, ts.dbs.obj];
    rs.done = true;
    if (ts.state === 'inactive') ts.state = 'active';
    if (error) {
      rs.result = undefined;
      rs.error = error;
      var ev = makeEvent('error', true, true);
      threw = dispatch(op.req, ev, parents);
      if (ts.state === 'finished') return;
      if (threw) {
        abortTransaction(ts, domError('AbortError', 'Uncaught exception in an error event handler.'));
        return;
      }
      if (!ev.defaultPrevented) { abortTransaction(ts, error); return; }
    } else {
      rs.result = result;
      rs.error = null;
      threw = dispatch(op.req, makeEvent('success', false, false), parents);
      if (ts.state === 'finished') return;
      if (threw) {
        abortTransaction(ts, domError('AbortError', 'Uncaught exception in a success event handler.'));
        return;
      }
    }
    schedule(ts);
  };
  var addOperation = function (ts, req, run) {
    ts.queue.push({ req: req, run: run });
    schedule(ts);
    return req;
  };
)JS",
R"JS(  var newTransaction = function (dbs, id, mode, scope, durability) {
    var ts = targetState({ kind: 'tx', dbs: dbs, id: id, mode: mode, scope: scope, durability: durability, state: 'active',
                           queue: [], started: false, scheduled: false, error: null, stores: {}, ended: null, oldVersion: 0 });
    make(IDBTransaction.prototype, ts);
    dbs.live.push(ts);
    return ts;
  };

  // The browser closed the connection (the user cleared the site's data):
  // what was going on over it fails
  var connectionLost = function (dbs) {
    var wasOpen = !dbs.closePending, live = dbs.live.slice(), i;
    dbs.closePending = true;
    for (i = 0; i < live.length; i++) abortTransaction(live[i], domError('AbortError', 'The connection was closed.'));
    finishClose(dbs);
    var opening = jobs.slice();
    for (i = 0; i < opening.length; i++) {
      if (opening[i].dbs !== dbs || opening[i].phase >= 4) continue;
      opening[i].phase = 4;
      endJob(opening[i]);
      failRequest(opening[i].req, domError('AbortError', 'The connection was closed.'));
    }
    if (wasOpen) dispatch(dbs.obj, makeEvent('close', false, false), []);
  };
  // What happened to this page's connections: versionchange events another
  // page (or this one) asked for, and connections the browser closed. Who
  // asked waits until all of them have run.
  var deliverNotices = function () {
    var notices = B.notices();
    if (!notices || notices.length === 0) return;
    try {
      for (var i = 0; i + 3 < notices.length; i += 4) {
        var dbs = connections[notices[i]];
        if (!dbs) continue;
        if (notices[i + 1]) { connectionLost(dbs); continue; }
        if (dbs.closePending) continue;
        dispatch(dbs.obj, versionEvent('versionchange', notices[i + 2], notices[i + 3] < 0 ? null : notices[i + 3]), []);
      }
    } finally {
      B.noticesDone();
    }
  };
  var endJob = function (job) {
    forget(jobs, job);
    B.dequeue(job.ticket);
    postWake();
  };
  var failRequest = function (req, error) {
    var rs = req.__idb;
    rs.done = true;
    rs.result = undefined;
    rs.error = error;
    dispatch(req, makeEvent('error', true, true), []);
  };
  var startUpgrade = function (job) {
    var dbs = job.dbs, rs = job.req.__idb, id = B.txBegin(dbs.conn, 2, []);
    if (!id) {
      var error = B.storeNames(dbs.conn) ? overLimit('') : domError('AbortError', 'The connection was closed.');
      dbs.closePending = true;
      finishClose(dbs);
      endJob(job);
      failRequest(job.req, error);
      return;
    }
    var ts = newTransaction(dbs, id, 'versionchange', [], 'default');
    B.txCanStart(ts.id);
    ts.started = true;
    ts.state = 'inactive';
    ts.oldVersion = job.oldVersion;
    var versionSet = B.setVersion(ts.id, job.version);
    dbs.version = job.version;
    dbs.upgrade = ts;
    rs.done = true;
    rs.result = dbs.obj;
    rs.error = null;
    rs.ts = null;
    rs.tx = ts.obj;
    ts.ended = function (committed) {
      dbs.upgrade = null;
      rs.tx = null;
      if (!committed || dbs.closePending) {
        dbs.closePending = true;
        finishClose(dbs);
        endJob(job);
        failRequest(job.req, domError('AbortError', committed ? 'The connection was closed.' : 'Version change transaction was aborted in upgradeneeded event handler.'));
        return;
      }
      endJob(job);
      dispatch(job.req, makeEvent('success', false, false), []);
    };
    if (!versionSet) { abortTransaction(ts, overLimit('')); return; }
    ts.state = 'active';
    var threw = dispatch(job.req, versionEvent('upgradeneeded', job.oldVersion, job.version), []);
    if (ts.state === 'finished') return;
    if (threw) {
      abortTransaction(ts, domError('AbortError', 'Uncaught exception in an upgradeneeded event handler.'));
      return;
    }
    schedule(ts);
  };
  // Moves an open or delete request on as far as it can go now; false while it waits
  var advance = function (job) {
    var rs = job.req.__idb, name = job.name;
    if (job.phase === 0) {
      if (!B.isFront(job.ticket)) return false;
      job.oldVersion = B.dbVersion(name);
      if (job.remove) {
        if (job.oldVersion === 0) job.phase = 3;
        else { B.notify(name, 0, job.oldVersion, -1); job.phase = 1; }
      } else {
        if (job.version === undefined) job.version = job.oldVersion === 0 ? 1 : job.oldVersion;
        if (job.version < job.oldVersion) {
          endJob(job);
          failRequest(job.req, domError('VersionError', 'The requested version (' + job.version + ') is less than the existing version (' + job.oldVersion + ').'));
          return true;
        }
        var opened = B.connect(name);
        if (!opened) {
          endJob(job);
          failRequest(job.req, overLimit(''));
          return true;
        }
        var dbs = targetState({ kind: 'db', name: name, conn: opened, version: job.oldVersion, closePending: false,
                                closed: false, live: [], upgrade: null });
        make(IDBDatabase.prototype, dbs);
        connections[dbs.conn] = dbs;
        job.dbs = dbs;
        if (job.version > job.oldVersion) { B.notify(name, dbs.conn, job.oldVersion, job.version); job.phase = 1; }
        else job.phase = 3;
      }
      if (job.phase === 1) deliverNotices();
    }
    var conn = job.dbs ? job.dbs.conn : 0;
    if (job.phase === 1) {
      if (B.pendingNotices(name) > 0) return false;
      if (B.others(name, conn) > 0) {
        dispatch(job.req, versionEvent('blocked', job.oldVersion, job.remove ? null : job.version), []);
      }
      job.phase = 2;
    }
    if (job.phase === 2) {
      if (B.others(name, conn) > 0) return false;
      job.phase = 3;
      if (!job.remove) {
        job.phase = 4;
        startUpgrade(job);
        return true;
      }
    }
    if (job.phase === 3) {
      job.phase = 4;
      // Before the next request has its turn: it is to find the database gone
      if (job.remove) B.deleteDb(name);
      endJob(job);
      rs.done = true;
      rs.error = null;
      if (job.remove) {
        rs.result = undefined;
        dispatch(job.req, versionEvent('success', job.oldVersion, null), []);
      } else {
        rs.result = job.dbs.obj;
        dispatch(job.req, makeEvent('success', false, false), []);
      }
    }
    return true;
  };
  var wake = function () {
    deliverNotices();
    var again = waiting.slice(), i;
    for (i = 0; i < again.length; i++) schedule(again[i]);
    var list = jobs.slice();
    for (i = 0; i < list.length; i++) if (jobs.indexOf(list[i]) >= 0 && list[i].phase < 4) advance(list[i]);
  };
  constant(B, 'wake', wake);

  // ---- IDBRequest ----
  getter(IDBRequest.prototype, 'result', function () {
    var s = stateOf(this, 'request');
    if (!s.done) throw domError('InvalidStateError', "Failed to read the 'result' property from 'IDBRequest': The request has not finished.");
    return s.result;
  });
  getter(IDBRequest.prototype, 'error', function () {
    var s = stateOf(this, 'request');
    if (!s.done) throw domError('InvalidStateError', "Failed to read the 'error' property from 'IDBRequest': The request has not finished.");
    return s.error;
  });
  getter(IDBRequest.prototype, 'source', function () { return stateOf(this, 'request').source; });
  getter(IDBRequest.prototype, 'transaction', function () { return stateOf(this, 'request').tx; });
  getter(IDBRequest.prototype, 'readyState', function () { return stateOf(this, 'request').done ? 'done' : 'pending'; });
  handler(IDBRequest.prototype, 'success');
  handler(IDBRequest.prototype, 'error');
  handler(IDBOpenDBRequest.prototype, 'blocked');
  handler(IDBOpenDBRequest.prototype, 'upgradeneeded');

  // ---- IDBFactory ----
  var startJob = function (name, version, remove) {
    var req = newRequest(IDBOpenDBRequest.prototype, null, null), ticket = B.enqueue(name);
    if (!ticket) {
      postTask(function () { failRequest(req, overLimit('')); });
      return req;
    }
    jobs.push({ req: req, name: name, version: version, remove: remove, ticket: ticket, phase: 0, dbs: null, oldVersion: 0 });
    postWake();
    return req;
  };
  method(IDBFactory.prototype, 'open', function (name, version) {
    stateOf(this, 'factory');
    if (arguments.length < 1) throw new TypeError(failed('IDBFactory', 'open', '1 argument required, but only 0 present.'));
    if (version !== undefined) {
      version = Math.floor(Number(version));
      if (!(version >= 1 && version <= MAX_SAFE)) throw new TypeError(failed('IDBFactory', 'open', 'The version provided must not be 0.'));
    }
    return startJob(String(name), version, false);
  });
  method(IDBFactory.prototype, 'deleteDatabase', function (name) {
    stateOf(this, 'factory');
    if (arguments.length < 1) throw new TypeError(failed('IDBFactory', 'deleteDatabase', '1 argument required, but only 0 present.'));
    return startJob(String(name), undefined, true);
  });
  method(IDBFactory.prototype, 'databases', function () {
    stateOf(this, 'factory');
    var list = B.list(), out = [];
    for (var i = 0; list && i + 1 < list.length; i += 2) out.push({ name: list[i], version: list[i + 1] });
    return Promise.resolve(out);
  });
  method(IDBFactory.prototype, 'cmp', function (first, second) {
    stateOf(this, 'factory');
    if (arguments.length < 2) throw new TypeError(failed('IDBFactory', 'cmp', '2 arguments required, but only ' + arguments.length + ' present.'));
    var where = failed('IDBFactory', 'cmp', '');
    var a = needKey(first, where), b = needKey(second, where);
    return a < b ? -1 : a > b ? 1 : 0;
  });

  // ---- IDBDatabase ----
  getter(IDBDatabase.prototype, 'name', function () { return stateOf(this, 'db').name; });
  getter(IDBDatabase.prototype, 'version', function () { return stateOf(this, 'db').version; });
  getter(IDBDatabase.prototype, 'objectStoreNames', function () {
    var s = stateOf(this, 'db');
    return nameList(s.closed ? s.lastNames || [] : B.storeNames(s.conn) || []);
  });
  var upgradeOf = function (dbs, member) {
    // An upgrade transaction that has finished is the connection's until its complete or abort event
    var ts = dbs.upgrade;
    if (!ts) {
      throw domError('InvalidStateError', failed('IDBDatabase', member, 'The database is not running a version change transaction.'));
    }
    if (ts.state !== 'active') throw domError('TransactionInactiveError', failed('IDBDatabase', member, 'The transaction is not active.'));
    return ts;
  };
  var storeHandle = function (ts, name) {
    var known = ts.stores[name];
    if (known) return known;
    var info = B.storeInfo(ts.dbs.conn, name);
    if (!info) return null;
    var ss = { kind: 'store', ts: ts, name: name, keyPath: JSON.parse(info[0]), autoIncrement: !!info[1], deleted: false, indexes: {} };
    ts.stores[name] = ss;
    make(IDBObjectStore.prototype, ss);
    return ss;
  };
  method(IDBDatabase.prototype, 'createObjectStore', function (name, options) {
    var s = stateOf(this, 'db'), where = failed('IDBDatabase', 'createObjectStore', '');
    if (arguments.length < 1) throw new TypeError(where + '1 argument required, but only 0 present.');
    name = String(name);
    var ts = upgradeOf(s, 'createObjectStore');
    var keyPath = options !== undefined && options !== null ? readKeyPath(options.keyPath, where) : null;
    var autoIncrement = !!(options !== undefined && options !== null && options.autoIncrement);
    if ((B.storeNames(s.conn) || []).indexOf(name) >= 0) {
      throw domError('ConstraintError', where + 'An object store with the specified name already exists.');
    }
    if (autoIncrement && (keyPath === '' || isArray(keyPath))) {
      throw domError('InvalidAccessError', where + 'The autoIncrement option was set but the keyPath option was empty or an array.');
    }
    if (!B.storeCreate(ts.id, name, JSON.stringify(keyPath), autoIncrement)) throw overLimit(where);
    return storeHandle(ts, name).obj;
  });
  method(IDBDatabase.prototype, 'deleteObjectStore', function (name) {
    var s = stateOf(this, 'db'), where = failed('IDBDatabase', 'deleteObjectStore', '');
    if (arguments.length < 1) throw new TypeError(where + '1 argument required, but only 0 present.');
    name = String(name);
    var ts = upgradeOf(s, 'deleteObjectStore');
    if ((B.storeNames(s.conn) || []).indexOf(name) < 0) throw domError('NotFoundError', where + 'The specified object store was not found.');
    var ss = ts.stores[name];
    if (ss) {
      ss.deleted = true;
      for (var k in ss.indexes) if (hasOwn.call(ss.indexes, k)) ss.indexes[k].deleted = true;
      delete ts.stores[name];
    }
    B.storeDelete(ts.id, name);
  });
  method(IDBDatabase.prototype, 'transaction', function (storeNames, mode, options) {
    var s = stateOf(this, 'db'), where = failed('IDBDatabase', 'transaction', '');
    if (arguments.length < 1) throw new TypeError(where + '1 argument required, but only 0 present.');
    if (s.upgrade && s.upgrade.state !== 'finished') throw domError('InvalidStateError', where + 'A version change transaction is running.');
    if (s.closePending) throw domError('InvalidStateError', where + 'The database connection is closing.');
    var scope = [], i;
    if (typeof storeNames === 'string' || storeNames === null || typeof storeNames !== 'object') {
      scope.push(String(storeNames));
    } else if (typeof storeNames.length === 'number') {
      for (i = 0; i < storeNames.length; i++) if (scope.indexOf(String(storeNames[i])) < 0) scope.push(String(storeNames[i]));
    } else if (typeof Symbol === 'function' && typeof storeNames[Symbol.iterator] === 'function') {
      var it = storeNames[Symbol.iterator](), next;
      while (!(next = it.next()).done) if (scope.indexOf(String(next.value)) < 0) scope.push(String(next.value));
    } else {
      scope.push(String(storeNames));
    }
)JS",
R"JS(    var existing = B.storeNames(s.conn);
    if (!existing) throw domError('InvalidStateError', where + 'The database connection is closed.');
    for (i = 0; i < scope.length; i++) {
      if (existing.indexOf(scope[i]) < 0) throw domError('NotFoundError', where + 'One of the specified object stores was not found.');
    }
    if (scope.length === 0) throw domError('InvalidAccessError', where + 'The storeNames parameter was empty.');
    mode = mode === undefined ? 'readonly' : String(mode);
    if (mode !== 'readonly' && mode !== 'readwrite') {
      throw new TypeError(where + "The provided value '" + mode + "' is not a valid enum value of type IDBTransactionMode.");
    }
    var durability = options !== undefined && options !== null && options.durability !== undefined ? String(options.durability) : 'default';
    if (durability !== 'default' && durability !== 'strict' && durability !== 'relaxed') {
      throw new TypeError(where + "The provided value '" + durability + "' is not a valid enum value of type IDBTransactionDurability.");
    }
    scope.sort();
    var id = B.txBegin(s.conn, mode === 'readwrite' ? 1 : 0, scope);
    if (!id) throw overLimit(where);
    var ts = newTransaction(s, id, mode, scope, durability);
    schedule(ts);
    return ts.obj;
  });
  method(IDBDatabase.prototype, 'close', function () {
    var s = stateOf(this, 'db');
    if (s.closePending) return;
    s.lastNames = B.storeNames(s.conn) || [];
    s.closePending = true;
    B.closing(s.conn);
    if (s.live.length === 0) finishClose(s);
  });
  handler(IDBDatabase.prototype, 'abort');
  handler(IDBDatabase.prototype, 'close');
  handler(IDBDatabase.prototype, 'error');
  handler(IDBDatabase.prototype, 'versionchange');

  // ---- IDBTransaction ----
  getter(IDBTransaction.prototype, 'objectStoreNames', function () {
    var s = stateOf(this, 'tx');
    if (s.mode !== 'versionchange') return nameList(s.scope);
    if (s.state === 'finished') return nameList(s.lastNames || []);
    return nameList(B.storeNames(s.dbs.conn) || []);
  });
  getter(IDBTransaction.prototype, 'mode', function () { return stateOf(this, 'tx').mode; });
  getter(IDBTransaction.prototype, 'durability', function () { return stateOf(this, 'tx').durability; });
  getter(IDBTransaction.prototype, 'db', function () { return stateOf(this, 'tx').dbs.obj; });
  getter(IDBTransaction.prototype, 'error', function () { return stateOf(this, 'tx').error; });
  method(IDBTransaction.prototype, 'objectStore', function (name) {
    var s = stateOf(this, 'tx'), where = failed('IDBTransaction', 'objectStore', '');
    if (arguments.length < 1) throw new TypeError(where + '1 argument required, but only 0 present.');
    name = String(name);
    if (s.state === 'finished') throw domError('InvalidStateError', where + 'The transaction has finished.');
    var ss = (s.mode === 'versionchange' || s.scope.indexOf(name) >= 0) ? storeHandle(s, name) : null;
    if (!ss) throw domError('NotFoundError', where + 'The specified object store was not found.');
    return ss.obj;
  });
  method(IDBTransaction.prototype, 'commit', function () {
    var s = stateOf(this, 'tx');
    if (s.state !== 'active') throw domError('InvalidStateError', failed('IDBTransaction', 'commit', 'The transaction is not active.'));
    s.state = 'committing';
    schedule(s);
  });
  method(IDBTransaction.prototype, 'abort', function () {
    var s = stateOf(this, 'tx');
    if (s.state === 'finished' || s.state === 'committing') {
      throw domError('InvalidStateError', failed('IDBTransaction', 'abort', 'The transaction has finished or is committing.'));
    }
    abortTransaction(s, null);
  });
  handler(IDBTransaction.prototype, 'abort');
  handler(IDBTransaction.prototype, 'complete');
  handler(IDBTransaction.prototype, 'error');

  // ---- records ----
  // Checks every request on a store or an index starts with
  var usable = function (ss, where, writes) {
    if (ss.deleted) throw domError('InvalidStateError', where + 'The object store has been deleted.');
    if (ss.ts.state !== 'active') throw domError('TransactionInactiveError', where + 'The transaction is not active.');
    if (writes && ss.ts.mode === 'readonly') throw domError('ReadOnlyError', where + 'The transaction is read-only.');
  };
  var indexInfo = function (ss, name) {
    var info = B.indexInfo(ss.ts.dbs.conn, ss.name, name);
    return info ? { name: name, keyPath: JSON.parse(info[0]), unique: !!info[1], multiEntry: !!info[2] } : null;
  };
  var unlimited = function (count, where) {
    if (count === undefined) return 0;
    count = Math.floor(Number(count));
    if (!(count >= 0 && count <= 4294967295)) throw new TypeError(where + 'Value is outside the \'unsigned long\' value range.');
    return count;
  };
  // Stores `value` under `key` (null: the store's generator makes one); what a put request runs
  var storeRecord = function (ss, key, value, text, noOverwrite) {
    var ts = ss.ts, tid = ts.id, where = "Failed to store record in an IDBObjectStore: ";
    // The generator's number before this request changed it: a request that fails puts it back
    var generatorWas = null;
    if (key === null) {
      var next = B.genGet(tid, ss.name);
      if (!(next < MAX_GENERATOR)) throw domError('ConstraintError', where + 'The key generator has reached its maximum.');
      generatorWas = next;
      B.genSet(tid, ss.name, next + 1);
      key = '1' + B.numKey(next);
      if (ss.keyPath !== null) {
        injectKey(value, ss.keyPath, next);
        text = serialize(value, where);
      }
    } else if (ss.autoIncrement && key.charAt(0) === '1') {
      var given = Math.floor(Math.min(B.keyNum(key.substr(1, 16)), MAX_GENERATOR)), current = B.genGet(tid, ss.name);
      if (given >= current) {
        generatorWas = current;
        B.genSet(tid, ss.name, given + 1);
      }
    }
    // What each index of the store holds for the record: name, key, name, key, ...
    var entries = [], names = B.indexNames(ts.dbs.conn, ss.name) || [];
    for (var i = 0; i < names.length; i++) {
      var info = indexInfo(ss, names[i]);
      if (!info) continue;
      var keys = indexKeysOf(value, info);
      for (var j = 0; j < keys.length; j++) entries.push(names[i], keys[j]);
    }
    var code = B.put(tid, ss.name, key, text, !!noOverwrite, entries);
    if (code !== 0 && generatorWas !== null) B.genSet(tid, ss.name, generatorWas);
    if (code === 1) throw domError('ConstraintError', where + 'Key already exists in the object store.');
    if (code === 2) throw domError('ConstraintError', where + 'A unique index already holds one of the record\'s keys.');
    if (code === 3) throw domError('QuotaExceededError', where + 'The storage quota of this origin was reached.');
    if (code !== 0) throw domError('UnknownError', where + 'The record could not be stored.');
    return keyToValue(key);
  };
  var putRecord = function (ss, source, value, keyArgument, hasKey, noOverwrite, member) {
    var where = failed('IDBObjectStore', member, ''), ts = ss.ts;
    usable(ss, where, true);
    var inLine = ss.keyPath !== null, key = null;
    if (inLine && hasKey) throw domError('DataError', where + 'The object store uses in-line keys and the key parameter was provided.');
    if (!inLine && !ss.autoIncrement && !hasKey) {
      throw domError('DataError', where + 'The object store uses out-of-line keys and has no key generator and the key parameter was not provided.');
    }
    if (hasKey) key = needKey(keyArgument, where);
    var copy;
    ts.state = 'inactive';
    try { copy = cloneValue(value, where); } finally { ts.state = 'active'; }
    if (inLine) {
      var found = evaluatePath(copy, ss.keyPath);
      if (found !== NONE) {
        key = valueToKey(found);
        if (key === null) throw domError('DataError', where + 'Evaluating the object store\'s key path yielded a value that is not a valid key.');
      } else if (!ss.autoIncrement) {
        throw domError('DataError', where + 'Evaluating the object store\'s key path did not yield a value.');
      } else if (!canInjectKey(copy, ss.keyPath)) {
        throw domError('DataError', where + 'A generated key could not be inserted into the value.');
      }
    }
    var text = serialize(copy, where);
    return addOperation(ts, newRequest(IDBRequest.prototype, source, ts), function () {
      return storeRecord(ss, key, copy, text, noOverwrite);
    });
  };
  // [key, primary key, value] of the first record of a store or index in `range`
  var firstIn = function (ss, indexName, range, wantValue) {
    return B.seek(ss.ts.id, ss.name, indexName, range.lower, range.lowerOpen, range.upper, range.upperOpen, 0, '', '', '', '', wantValue);
  };
  var readRequest = function (ss, source, run) {
    return addOperation(ss.ts, newRequest(IDBRequest.prototype, source, ss.ts), run);
  };
  var getRequest = function (ss, indexName, source, range, part) {
    return readRequest(ss, source, function () {
      var found = firstIn(ss, indexName, range, part === 2);
      if (!found) return undefined;
      return part === 2 ? deserialize(found[2]) : keyToValue(found[part]);
    });
  };
  var getAllRequest = function (ss, indexName, source, range, count, keys) {
    return readRequest(ss, source, function () {
      var list = B.getAll(ss.ts.id, ss.name, indexName, range.lower, range.lowerOpen, range.upper, range.upperOpen, count, keys) || [];
      var out = [];
      for (var i = 0; i < list.length; i++) out.push(keys ? keyToValue(list[i]) : deserialize(list[i]));
      return out;
    });
  };
  var countRequest = function (ss, indexName, source, range) {
    return readRequest(ss, source, function () {
      return B.count(ss.ts.id, ss.name, indexName, range.lower, range.lowerOpen, range.upper, range.upperOpen);
    });
  };

  // ---- cursors ----
  var DIRECTIONS = ['next', 'nextunique', 'prev', 'prevunique'];
  // Moves a cursor to its next record (at or past the given keys, when
  // given): the cursor, or null at the end
  var iterate = function (cs, targetKey, targetPrimary) {
    var range = cs.range, ss = cs.ss;
    var found = B.seek(ss.ts.id, ss.name, cs.onIndex ? cs.sourceState.name : '', range.lower, range.lowerOpen, range.upper, range.upperOpen, cs.dir,
                       cs.position, cs.primary, targetKey, targetPrimary, !cs.keyOnly);
    cs.keyValue = cs.primaryValue = cs.value = undefined;
    cs.hasKey = cs.hasPrimary = false;
    if (!found) { cs.gotValue = false; cs.position = cs.primary = ''; return null; }
    cs.position = found[0];
    cs.primary = found[1];
    if (!cs.keyOnly) cs.value = deserialize(found[2]);
    cs.gotValue = true;
    return cs.obj;
  };
  var openCursor = function (ss, indexName, source, query, direction, keyOnly, where) {
    var range = toRange(query, false, where);
    direction = direction === undefined ? 'next' : String(direction);
    var dir = DIRECTIONS.indexOf(direction);
    if (dir < 0) throw new TypeError(where + "The provided value '" + direction + "' is not a valid enum value of type IDBCursorDirection.");
    var req = newRequest(IDBRequest.prototype, source, ss.ts);
    var cs = { kind: 'cursor', ss: ss, onIndex: indexName !== '', source: source, range: range, dir: dir, direction: direction,
               keyOnly: keyOnly, position: '', primary: '', gotValue: false, req: req, value: undefined, keyValue: undefined,
               primaryValue: undefined, hasKey: false, hasPrimary: false, sourceState: source.__idb };
    make(keyOnly ? IDBCursor.prototype : IDBCursorWithValue.prototype, cs);
    return addOperation(ss.ts, req, function () { return iterate(cs, '', ''); });
  };
  var cursorState = function (o) { return stateOf(o, 'cursor'); };
  var cursorReady = function (cs, where, writes) {
    if (cs.ss.ts.state !== 'active') throw domError('TransactionInactiveError', where + 'The transaction is not active.');
    if (writes && cs.ss.ts.mode === 'readonly') throw domError('ReadOnlyError', where + 'The transaction is read-only.');
    if (cs.ss.deleted || cs.sourceState.deleted) throw domError('InvalidStateError', where + 'The cursor\'s source has been deleted.');
    if (!cs.gotValue) throw domError('InvalidStateError', where + 'The cursor is being iterated or has iterated past its end.');
  };
  var continueCursor = function (cs, run) {
    cs.gotValue = false;
    cs.req.__idb.done = false;
    addOperation(cs.ss.ts, cs.req, run);
  };
)JS",
R"JS(  getter(IDBCursor.prototype, 'source', function () { return cursorState(this).source; });
  getter(IDBCursor.prototype, 'direction', function () { return cursorState(this).direction; });
  getter(IDBCursor.prototype, 'request', function () { return cursorState(this).req; });
  getter(IDBCursor.prototype, 'key', function () {
    var cs = cursorState(this);
    if (!cs.hasKey && cs.position === '') return undefined;
    if (!cs.hasKey) { cs.keyValue = keyToValue(cs.position); cs.hasKey = true; }
    return cs.keyValue;
  });
  getter(IDBCursor.prototype, 'primaryKey', function () {
    var cs = cursorState(this);
    if (!cs.hasPrimary && cs.primary === '') return undefined;
    if (!cs.hasPrimary) { cs.primaryValue = keyToValue(cs.primary); cs.hasPrimary = true; }
    return cs.primaryValue;
  });
  getter(IDBCursorWithValue.prototype, 'value', function () {
    var cs = cursorState(this);
    if (cs.keyOnly) throw new TypeError('Illegal invocation');
    return cs.value;
  });
  method(IDBCursor.prototype, 'continue', function (key) {
    var cs = cursorState(this), where = failed('IDBCursor', 'continue', '');
    cursorReady(cs, where, false);
    var target = '';
    if (key !== undefined) {
      target = needKey(key, where);
      if (cs.dir < 2 ? target <= cs.position : target >= cs.position) {
        throw domError('DataError', where + 'The parameter is ' + (cs.dir < 2 ? 'less than or equal to' : 'greater than or equal to') + " this cursor's position.");
      }
    }
    continueCursor(cs, function () { return iterate(cs, target, ''); });
  });
  method(IDBCursor.prototype, 'advance', function (count) {
    var cs = cursorState(this), where = failed('IDBCursor', 'advance', '');
    if (arguments.length < 1) throw new TypeError(where + '1 argument required, but only 0 present.');
    count = Math.floor(Number(count));
    if (!(count >= 1 && count <= 4294967295)) throw new TypeError(where + 'A count argument with value 0 (zero) was supplied, must be greater than 0.');
    cursorReady(cs, where, false);
    continueCursor(cs, function () {
      var at = null;
      for (var i = 0; i < count; i++) {
        at = iterate(cs, '', '');
        if (!at) break;
      }
      return at;
    });
  });
  method(IDBCursor.prototype, 'continuePrimaryKey', function (key, primaryKey) {
    var cs = cursorState(this), where = failed('IDBCursor', 'continuePrimaryKey', '');
    if (arguments.length < 2) throw new TypeError(where + '2 arguments required, but only ' + arguments.length + ' present.');
    if (cs.ss.ts.state !== 'active') throw domError('TransactionInactiveError', where + 'The transaction is not active.');
    if (cs.ss.deleted || cs.sourceState.deleted) throw domError('InvalidStateError', where + 'The cursor\'s source has been deleted.');
    if (!cs.onIndex) throw domError('InvalidAccessError', where + 'The cursor\'s source is not an index.');
    if (cs.dir !== 0 && cs.dir !== 2) throw domError('InvalidAccessError', where + 'The cursor\'s direction is not \'next\' or \'prev\'.');
    if (!cs.gotValue) throw domError('InvalidStateError', where + 'The cursor is being iterated or has iterated past its end.');
    var target = needKey(key, where), targetPrimary = needKey(primaryKey, where);
    var forward = cs.dir === 0;
    if (forward ? target < cs.position : target > cs.position) throw domError('DataError', where + 'The key is before this cursor\'s position.');
    if (target === cs.position && (forward ? targetPrimary <= cs.primary : targetPrimary >= cs.primary)) {
      throw domError('DataError', where + 'The primary key is at or before this cursor\'s position.');
    }
    continueCursor(cs, function () { return iterate(cs, target, targetPrimary); });
  });
  method(IDBCursor.prototype, 'update', function (value) {
    var cs = cursorState(this), where = failed('IDBCursor', 'update', ''), ss = cs.ss, ts = ss.ts;
    if (arguments.length < 1) throw new TypeError(where + '1 argument required, but only 0 present.');
    cursorReady(cs, where, true);
    if (cs.keyOnly) throw domError('InvalidStateError', where + 'The cursor is a key cursor.');
    var copy, primary = cs.primary;
    ts.state = 'inactive';
    try { copy = cloneValue(value, where); } finally { ts.state = 'active'; }
    if (ss.keyPath !== null) {
      var found = evaluatePath(copy, ss.keyPath);
      if (found === NONE || valueToKey(found) !== primary) {
        throw domError('DataError', where + 'The effective object store of this cursor uses in-line keys and evaluating the key path of the value parameter results in a different value than the cursor\'s effective key.');
      }
    }
    var text = serialize(copy, where);
    return addOperation(ts, newRequest(IDBRequest.prototype, this, ts), function () {
      return storeRecord(ss, primary, copy, text, false);
    });
  });
  method(IDBCursor.prototype, 'delete', function () {
    var cs = cursorState(this), where = failed('IDBCursor', 'delete', ''), ss = cs.ss;
    cursorReady(cs, where, true);
    if (cs.keyOnly) throw domError('InvalidStateError', where + 'The cursor is a key cursor.');
    var primary = cs.primary;
    return addOperation(ss.ts, newRequest(IDBRequest.prototype, this, ss.ts), function () {
      B.del(ss.ts.id, ss.name, primary, false, primary, false);
      return undefined;
    });
  });

  // ---- IDBObjectStore ----
  var storeState = function (o) { return stateOf(o, 'store'); };
  var keyPathValue = function (path) { return isArray(path) ? path.slice() : path; };
  getter(IDBObjectStore.prototype, 'name', function () { return storeState(this).name; }, function (value) {
    var ss = storeState(this), where = "Failed to set the 'name' property on 'IDBObjectStore': ", ts = ss.ts;
    value = String(value);
    if (ss.deleted) throw domError('InvalidStateError', where + 'The object store has been deleted.');
    if (ts.mode !== 'versionchange') throw domError('InvalidStateError', where + 'The database is not running a version change transaction.');
    if (ts.state !== 'active') throw domError('TransactionInactiveError', where + 'The transaction is not active.');
    if (value === ss.name) return;
    if ((B.storeNames(ts.dbs.conn) || []).indexOf(value) >= 0) {
      throw domError('ConstraintError', where + 'An object store with the specified name already exists.');
    }
    if (!B.storeRename(ts.id, ss.name, value)) throw overLimit(where);
    delete ts.stores[ss.name];
    ss.name = value;
    ts.stores[value] = ss;
  });
  getter(IDBObjectStore.prototype, 'keyPath', function () { return keyPathValue(storeState(this).keyPath); });
  getter(IDBObjectStore.prototype, 'autoIncrement', function () { return storeState(this).autoIncrement; });
  getter(IDBObjectStore.prototype, 'transaction', function () { return storeState(this).ts.obj; });
  getter(IDBObjectStore.prototype, 'indexNames', function () {
    var ss = storeState(this);
    if (ss.deleted || ss.ts.state === 'finished') return nameList(ss.lastIndexNames || []);
    return nameList(ss.lastIndexNames = B.indexNames(ss.ts.dbs.conn, ss.name) || []);
  });
  method(IDBObjectStore.prototype, 'put', function (value, key) {
    var ss = storeState(this);
    if (arguments.length < 1) throw new TypeError(failed('IDBObjectStore', 'put', '1 argument required, but only 0 present.'));
    return putRecord(ss, this, value, key, key !== undefined, false, 'put');
  });
  method(IDBObjectStore.prototype, 'add', function (value, key) {
    var ss = storeState(this);
    if (arguments.length < 1) throw new TypeError(failed('IDBObjectStore', 'add', '1 argument required, but only 0 present.'));
    return putRecord(ss, this, value, key, key !== undefined, true, 'add');
  });
  method(IDBObjectStore.prototype, 'delete', function (query) {
    var ss = storeState(this), where = failed('IDBObjectStore', 'delete', '');
    if (arguments.length < 1) throw new TypeError(where + '1 argument required, but only 0 present.');
    usable(ss, where, true);
    var range = toRange(query, true, where);
    return readRequest(ss, this, function () {
      B.del(ss.ts.id, ss.name, range.lower, range.lowerOpen, range.upper, range.upperOpen);
      return undefined;
    });
  });
  method(IDBObjectStore.prototype, 'clear', function () {
    var ss = storeState(this);
    usable(ss, failed('IDBObjectStore', 'clear', ''), true);
    return readRequest(ss, this, function () {
      B.clear(ss.ts.id, ss.name);
      return undefined;
    });
  });
  method(IDBObjectStore.prototype, 'get', function (query) {
    var ss = storeState(this), where = failed('IDBObjectStore', 'get', '');
    if (arguments.length < 1) throw new TypeError(where + '1 argument required, but only 0 present.');
    usable(ss, where, false);
    return getRequest(ss, '', this, toRange(query, true, where), 2);
  });
  method(IDBObjectStore.prototype, 'getKey', function (query) {
    var ss = storeState(this), where = failed('IDBObjectStore', 'getKey', '');
    if (arguments.length < 1) throw new TypeError(where + '1 argument required, but only 0 present.');
    usable(ss, where, false);
    return getRequest(ss, '', this, toRange(query, true, where), 0);
  });
  method(IDBObjectStore.prototype, 'getAll', function (query, count) {
    var ss = storeState(this), where = failed('IDBObjectStore', 'getAll', '');
    count = unlimited(count, where);
    usable(ss, where, false);
    return getAllRequest(ss, '', this, toRange(query, false, where), count, false);
  });
  method(IDBObjectStore.prototype, 'getAllKeys', function (query, count) {
    var ss = storeState(this), where = failed('IDBObjectStore', 'getAllKeys', '');
    count = unlimited(count, where);
    usable(ss, where, false);
    return getAllRequest(ss, '', this, toRange(query, false, where), count, true);
  });
  method(IDBObjectStore.prototype, 'count', function (query) {
    var ss = storeState(this), where = failed('IDBObjectStore', 'count', '');
    usable(ss, where, false);
    return countRequest(ss, '', this, toRange(query, false, where));
  });
  method(IDBObjectStore.prototype, 'openCursor', function (query, direction) {
    var ss = storeState(this), where = failed('IDBObjectStore', 'openCursor', '');
    usable(ss, where, false);
    return openCursor(ss, '', this, query, direction, false, where);
  });
  method(IDBObjectStore.prototype, 'openKeyCursor', function (query, direction) {
    var ss = storeState(this), where = failed('IDBObjectStore', 'openKeyCursor', '');
    usable(ss, where, false);
    return openCursor(ss, '', this, query, direction, true, where);
  });
  var indexHandle = function (ss, name) {
    var known = ss.indexes[name];
    if (known) return known;
    var info = indexInfo(ss, name);
    if (!info) return null;
    var xs = { kind: 'index', ss: ss, name: name, keyPath: info.keyPath, unique: info.unique, multiEntry: info.multiEntry, deleted: false };
    ss.indexes[name] = xs;
    make(IDBIndex.prototype, xs);
    return xs;
  };
  method(IDBObjectStore.prototype, 'index', function (name) {
    var ss = storeState(this), where = failed('IDBObjectStore', 'index', '');
    if (arguments.length < 1) throw new TypeError(where + '1 argument required, but only 0 present.');
    if (ss.deleted) throw domError('InvalidStateError', where + 'The object store has been deleted.');
    if (ss.ts.state === 'finished') throw domError('InvalidStateError', where + 'The transaction has finished.');
    var xs = indexHandle(ss, String(name));
    if (!xs) throw domError('NotFoundError', where + 'The specified index was not found.');
    return xs.obj;
  });
  method(IDBObjectStore.prototype, 'createIndex', function (name, keyPath, options) {
    var ss = storeState(this), where = failed('IDBObjectStore', 'createIndex', ''), ts = ss.ts;
    if (arguments.length < 2) throw new TypeError(where + '2 arguments required, but only ' + arguments.length + ' present.');
    name = String(name);
)JS",
R"JS(    if (ts.mode !== 'versionchange') throw domError('InvalidStateError', where + 'The database is not running a version change transaction.');
    if (ss.deleted) throw domError('InvalidStateError', where + 'The object store has been deleted.');
    if (ts.state !== 'active') throw domError('TransactionInactiveError', where + 'The transaction is not active.');
    if ((B.indexNames(ts.dbs.conn, ss.name) || []).indexOf(name) >= 0) {
      throw domError('ConstraintError', where + 'An index with the specified name already exists.');
    }
    var path = readKeyPath(keyPath, where);
    if (path === null) throw domError('SyntaxError', where + 'The keyPath argument contains an invalid key path.');
    var unique = !!(options !== undefined && options !== null && options.unique);
    var multiEntry = !!(options !== undefined && options !== null && options.multiEntry);
    if (isArray(path) && multiEntry) {
      throw domError('InvalidAccessError', where + 'The keyPath argument was an array and the multiEntry option is true.');
    }
    if (!B.indexCreate(ts.id, ss.name, name, JSON.stringify(path), unique, multiEntry)) throw overLimit(where);
    var xs = indexHandle(ss, name);
    // The records the store already holds enter the index in the
    // transaction's turn; a clash with `unique` aborts the transaction
    addOperation(ts, null, function () {
      if (xs.deleted || ss.deleted) return;
      var position = '';
      for (;;) {
        var found = B.seek(ts.id, ss.name, '', '', false, '', false, 0, position, '', '', '', true);
        if (!found) break;
        position = found[0];
        var keys = indexKeysOf(deserialize(found[2]), xs);
        for (var i = 0; i < keys.length; i++) {
          var code = B.indexAdd(ts.id, ss.name, xs.name, keys[i], position);
          if (code === 3) throw overLimit(where);
          if (code !== 0) {
            throw domError('ConstraintError', "Unable to add key to index '" + xs.name + "': at least one key does not satisfy the uniqueness requirements.");
          }
        }
      }
    });
    return xs.obj;
  });
  method(IDBObjectStore.prototype, 'deleteIndex', function (name) {
    var ss = storeState(this), where = failed('IDBObjectStore', 'deleteIndex', ''), ts = ss.ts;
    if (arguments.length < 1) throw new TypeError(where + '1 argument required, but only 0 present.');
    name = String(name);
    if (ts.mode !== 'versionchange') throw domError('InvalidStateError', where + 'The database is not running a version change transaction.');
    if (ss.deleted) throw domError('InvalidStateError', where + 'The object store has been deleted.');
    if (ts.state !== 'active') throw domError('TransactionInactiveError', where + 'The transaction is not active.');
    if ((B.indexNames(ts.dbs.conn, ss.name) || []).indexOf(name) < 0) throw domError('NotFoundError', where + 'The specified index was not found.');
    if (ss.indexes[name]) {
      ss.indexes[name].deleted = true;
      delete ss.indexes[name];
    }
    B.indexDelete(ts.id, ss.name, name);
  });

  // ---- IDBIndex ----
  var indexState = function (o) { return stateOf(o, 'index'); };
  var indexUsable = function (xs, where) {
    if (xs.deleted || xs.ss.deleted) throw domError('InvalidStateError', where + 'The index or its object store has been deleted.');
    if (xs.ss.ts.state !== 'active') throw domError('TransactionInactiveError', where + 'The transaction is not active.');
  };
  getter(IDBIndex.prototype, 'name', function () { return indexState(this).name; }, function (value) {
    var xs = indexState(this), where = "Failed to set the 'name' property on 'IDBIndex': ", ss = xs.ss, ts = ss.ts;
    value = String(value);
    if (ts.mode !== 'versionchange') throw domError('InvalidStateError', where + 'The database is not running a version change transaction.');
    if (ts.state !== 'active') throw domError('TransactionInactiveError', where + 'The transaction is not active.');
    if (xs.deleted || ss.deleted) throw domError('InvalidStateError', where + 'The index or its object store has been deleted.');
    if (value === xs.name) return;
    if ((B.indexNames(ts.dbs.conn, ss.name) || []).indexOf(value) >= 0) {
      throw domError('ConstraintError', where + 'An index with the specified name already exists.');
    }
    if (!B.indexRename(ts.id, ss.name, xs.name, value)) throw overLimit(where);
    delete ss.indexes[xs.name];
    xs.name = value;
    ss.indexes[value] = xs;
  });
  getter(IDBIndex.prototype, 'objectStore', function () { return indexState(this).ss.obj; });
  getter(IDBIndex.prototype, 'keyPath', function () { return keyPathValue(indexState(this).keyPath); });
  getter(IDBIndex.prototype, 'multiEntry', function () { return indexState(this).multiEntry; });
  getter(IDBIndex.prototype, 'unique', function () { return indexState(this).unique; });
  method(IDBIndex.prototype, 'get', function (query) {
    var xs = indexState(this), where = failed('IDBIndex', 'get', '');
    if (arguments.length < 1) throw new TypeError(where + '1 argument required, but only 0 present.');
    indexUsable(xs, where);
    return getRequest(xs.ss, xs.name, this, toRange(query, true, where), 2);
  });
  method(IDBIndex.prototype, 'getKey', function (query) {
    var xs = indexState(this), where = failed('IDBIndex', 'getKey', '');
    if (arguments.length < 1) throw new TypeError(where + '1 argument required, but only 0 present.');
    indexUsable(xs, where);
    return getRequest(xs.ss, xs.name, this, toRange(query, true, where), 1);
  });
  method(IDBIndex.prototype, 'getAll', function (query, count) {
    var xs = indexState(this), where = failed('IDBIndex', 'getAll', '');
    count = unlimited(count, where);
    indexUsable(xs, where);
    return getAllRequest(xs.ss, xs.name, this, toRange(query, false, where), count, false);
  });
  method(IDBIndex.prototype, 'getAllKeys', function (query, count) {
    var xs = indexState(this), where = failed('IDBIndex', 'getAllKeys', '');
    count = unlimited(count, where);
    indexUsable(xs, where);
    return getAllRequest(xs.ss, xs.name, this, toRange(query, false, where), count, true);
  });
  method(IDBIndex.prototype, 'count', function (query) {
    var xs = indexState(this), where = failed('IDBIndex', 'count', '');
    indexUsable(xs, where);
    return countRequest(xs.ss, xs.name, this, toRange(query, false, where));
  });
  method(IDBIndex.prototype, 'openCursor', function (query, direction) {
    var xs = indexState(this), where = failed('IDBIndex', 'openCursor', '');
    indexUsable(xs, where);
    return openCursor(xs.ss, xs.name, this, query, direction, false, where);
  });
  method(IDBIndex.prototype, 'openKeyCursor', function (query, direction) {
    var xs = indexState(this), where = failed('IDBIndex', 'openKeyCursor', '');
    indexUsable(xs, where);
    return openCursor(xs.ss, xs.name, this, query, direction, true, where);
  });

  var factory = make(IDBFactory.prototype, { kind: 'factory' });
  define('indexedDB', factory);
})(typeof window !== 'undefined' ? window : globalThis);
)JS",
};

}  // namespace

const char* indexedDbScript() {
    static const std::string script = [] {
        std::string all;
        for (const char* part : kParts) all += part;
        return all;
    }();
    return script.c_str();
}

} // namespace Zepra::WebCore
