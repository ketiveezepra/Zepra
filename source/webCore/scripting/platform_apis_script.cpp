// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file platform_apis_script.cpp
 * @brief The script classes over __zepraPlatform (platform_apis_realm.cpp):
 *        BroadcastChannel (HTML §9.6), LockManager and Lock (Web Locks),
 *        CompressionStream and DecompressionStream (Compression Standard),
 *        Clipboard and ClipboardItem (Clipboard API), StorageManager
 *        (Storage Standard), Permissions and PermissionStatus (Permissions),
 *        navigator.onLine with the online and offline events, and
 *        structuredClone with { transfer }
 *
 * One script for pages and workers; __zepraPlatform.worker tells them apart
 * (the clipboard is a page's only). The APIs that need a secure context
 * (locks, storage, clipboard) are kept on __zepraPlatform as nav_<name>; the
 * realm puts them on navigator only where the page is one.
 */

#include "scripting/platform_apis_realm.hpp"

namespace Zepra::WebCore {

const char* platformApisScript() {
    return R"JS(
(function () {
  'use strict';
  var P = typeof __zepraPlatform === 'object' ? __zepraPlatform : null;
  if (!P || typeof EventTarget !== 'function' || typeof DOMException !== 'function') return;
  var def = __zepraDefineGlobal;
  var scope = P.worker ? self : window;
  var scopeName = P.worker ? 'WorkerGlobalScope' : 'Window';
  var nav = typeof navigator !== 'undefined' ? navigator : null;

  var hidden = function (o, k, v) { Object.defineProperty(o, k, { value: v, writable: true, configurable: true }); };
  var methods = function (C, m) { for (var k in m) hidden(C.prototype, k, m[k]); };
  var getter = function (o, k, get) { Object.defineProperty(o, k, { get: get, enumerable: true, configurable: true }); };
  var domError = function (name, message) { return new DOMException(message, name); };
  var failed = function (iface, member, text) { return "Failed to execute '" + member + "' on '" + iface + "': " + text; };
  var needsNew = function (name) {
    return new TypeError("Failed to construct '" + name + "': Please use the 'new' operator, this DOM object constructor cannot be called as a function.");
  };
  var tooFew = function (name, needed, given) {
    return new TypeError("Failed to construct '" + name + "': " + needed + " argument required, but only " + given + " present.");
  };
  // An interface that is an EventTarget: its objects are made by newTarget
  var targetClass = function (C) {
    C.prototype = Object.create(EventTarget.prototype);
    hidden(C.prototype, 'constructor', C);
  };
  var newTarget = function (proto) {
    var t = new EventTarget();
    Object.setPrototypeOf(t, proto);
    return t;
  };
  // The private state of an object of an interface, or a TypeError
  var stateOf = function (map, object) {
    var s = map.get(object);
    if (!s) throw new TypeError('Illegal invocation');
    return s;
  };
  var isObject = function (v) { return v !== null && (typeof v === 'object' || typeof v === 'function'); };

  // ---- structuredClone(value, { transfer }) ----
  // The clone holds a copy of each transferred ArrayBuffer's bytes and the
  // original is detached, which is what a transfer leaves behind.
  var structuredCloneImpl = function structuredClone(value, options) {
    if (arguments.length < 1) throw new TypeError(failed(scopeName, 'structuredClone', '1 argument required, but only 0 present.'));
    if (options !== undefined && options !== null && !isObject(options)) {
      throw new TypeError(failed(scopeName, 'structuredClone', "The provided value is not of type 'StructuredSerializeOptions'."));
    }
    var transfer = options ? options.transfer : undefined;
    if (transfer === undefined) return P.clone(value);
    if (!isObject(transfer) || typeof transfer[Symbol.iterator] !== 'function') {
      throw new TypeError(failed(scopeName, 'structuredClone', "Failed to read the 'transfer' property from 'StructuredSerializeOptions': The provided value cannot be converted to a sequence."));
    }
    var list = Array.from(transfer);
    for (var i = 0; i < list.length; i++) {
      var item = list[i];
      if (!(item instanceof ArrayBuffer)) {
        throw domError('DataCloneError', failed(scopeName, 'structuredClone', 'Value at index ' + i + ' does not have a transferable type.'));
      }
      if (item.detached) {
        throw domError('DataCloneError', failed(scopeName, 'structuredClone', 'ArrayBuffer at index ' + i + ' is already detached.'));
      }
      if (list.indexOf(item) !== i) {
        throw domError('DataCloneError', failed(scopeName, 'structuredClone', 'ArrayBuffer at index ' + i + ' is a duplicate of an earlier ArrayBuffer.'));
      }
    }
    var result = P.clone(value);
    for (var j = 0; j < list.length; j++) list[j].transfer();
    return result;
  };

  // ---- BroadcastChannel ----
  var channels = {};                 // the open channels of this realm, by id
  var channelState = new WeakMap();  // channel -> { id, name, closed }
  var BroadcastChannel = function BroadcastChannel(name) {
    if (!(this instanceof BroadcastChannel)) throw needsNew('BroadcastChannel');
    if (arguments.length < 1) throw tooFew('BroadcastChannel', 1, 0);
    var channel = newTarget(Object.getPrototypeOf(this));
    var s = { id: 0, name: String(name), closed: false };
    s.id = P.channelOpen(s.name);
    channelState.set(channel, s);
    channels[s.id] = channel;
    channel.onmessage = null;
    channel.onmessageerror = null;
    return channel;
  };
  targetClass(BroadcastChannel);
  getter(BroadcastChannel.prototype, 'name', function () { return stateOf(channelState, this).name; });
  methods(BroadcastChannel, {
    postMessage: function (message) {
      var s = stateOf(channelState, this);
      if (arguments.length < 1) throw new TypeError(failed('BroadcastChannel', 'postMessage', '1 argument required, but only 0 present.'));
      if (s.closed) throw domError('InvalidStateError', failed('BroadcastChannel', 'postMessage', 'Channel is closed'));
      P.channelPost(s.id, message);
    },
    close: function () {
      var s = stateOf(channelState, this);
      if (s.closed) return;
      s.closed = true;
      delete channels[s.id];
      P.channelClose(s.id);
    }
  });
  var messageEvent = function (type, data, origin) {
    var init = { data: data, origin: origin, lastEventId: '', source: null, ports: [] };
    var ev = new MessageEvent(type, init);
    for (var k in init) {
      if (ev[k] === init[k]) continue;
      try { Object.defineProperty(ev, k, { value: init[k], enumerable: true, configurable: true }); } catch (e) {}
    }
    return ev;
  };

  // ---- Web Locks ----
  var lockRequests = {};          // by request id, until the request is over
  var lockState = new WeakMap();  // Lock -> { name, mode }
  var Lock = function Lock() { throw new TypeError('Illegal constructor'); };
  getter(Lock.prototype, 'name', function () { return stateOf(lockState, this).name; });
  getter(Lock.prototype, 'mode', function () { return stateOf(lockState, this).mode; });
  var LockManager = function LockManager() { throw new TypeError('Illegal constructor'); };
  var lockOptions = function (options) {
    if (options === undefined || options === null) options = {};
    else if (!isObject(options)) throw new TypeError(failed('LockManager', 'request', "The provided value is not of type 'LockOptions'."));
    var o = { mode: 'exclusive', ifAvailable: !!options.ifAvailable, steal: !!options.steal, signal: options.signal };
    if (options.mode !== undefined) {
      o.mode = String(options.mode);
      if (o.mode !== 'exclusive' && o.mode !== 'shared') {
        throw new TypeError(failed('LockManager', 'request', "Failed to read the 'mode' property from 'LockOptions': The provided value '" + o.mode + "' is not a valid enum value of type LockMode."));
      }
    }
    if (o.signal !== undefined && !(typeof AbortSignal === 'function' && o.signal instanceof AbortSignal)) {
      throw new TypeError(failed('LockManager', 'request', "Failed to read the 'signal' property from 'LockOptions': Failed to convert value to 'AbortSignal'."));
    }
    return o;
  };
  methods(LockManager, {
    request: function (name, optionsOrCallback, maybeCallback) {
      var options, callback, signal;
      try {
        if (arguments.length < 2) throw new TypeError(failed('LockManager', 'request', '2 arguments required, but only ' + arguments.length + ' present.'));
        name = String(name);
        callback = arguments.length === 2 ? optionsOrCallback : maybeCallback;
        if (typeof callback !== 'function') throw new TypeError(failed('LockManager', 'request', "The callback provided is not a function."));
        options = lockOptions(arguments.length === 2 ? undefined : optionsOrCallback);
        signal = options.signal;
        if (!P.mayLock()) throw domError('SecurityError', failed('LockManager', 'request', 'Access to the Locks API is denied in this context.'));
        if (name.charAt(0) === '-') throw domError('NotSupportedError', failed('LockManager', 'request', "Names cannot start with '-'."));
        if (options.steal && options.ifAvailable) throw domError('NotSupportedError', failed('LockManager', 'request', "The 'steal' and 'ifAvailable' options cannot be used together."));
        if (options.steal && options.mode !== 'exclusive') throw domError('NotSupportedError', failed('LockManager', 'request', "The 'steal' option may only be used with 'exclusive' locks."));
        if (signal && (options.steal || options.ifAvailable)) throw domError('NotSupportedError', failed('LockManager', 'request', "The 'signal' option cannot be used with 'steal' or 'ifAvailable'."));
        if (signal && signal.aborted) throw signal.reason;
      } catch (e) {
        return Promise.reject(e);
      }
      return new Promise(function (resolve, reject) {
        var id = P.lockRequest(name, options.mode === 'shared', options.ifAvailable, options.steal);
        if (!id) { reject(domError('SecurityError', failed('LockManager', 'request', 'Access to the Locks API is denied in this context.'))); return; }
        var r = { name: name, mode: options.mode, callback: callback, resolve: resolve, reject: reject,
                  signal: signal, onabort: null, granted: false };
        lockRequests[id] = r;
        if (signal) {
          // Only a request that still waits can be aborted
          r.onabort = function () {
            if (r.granted || lockRequests[id] !== r) return;
            delete lockRequests[id];
            P.lockRelease(id);
            reject(signal.reason);
          };
          signal.addEventListener('abort', r.onabort);
        }
      });
    },
    query: function () {
      if (!P.mayLock()) return Promise.reject(domError('SecurityError', failed('LockManager', 'query', 'Access to the Locks API is denied in this context.')));
      return Promise.resolve(JSON.parse(P.lockQuery()));
    }
  });
  var lockAnswer = function (id, answer) {
    var r = lockRequests[id];
    if (!r) {
      // The request was aborted while its grant was on the way
      if (answer === 'granted') P.lockRelease(id);
      return;
    }
    if (answer === 'stolen') {
      // The callback may still run; its lock is gone
      delete lockRequests[id];
      r.reject(domError('AbortError', "Lock broken by another request with the 'steal' option."));
      return;
    }
    if (r.signal && r.onabort) r.signal.removeEventListener('abort', r.onabort);
    if (answer === 'unavailable') {
      delete lockRequests[id];
      try { r.resolve(r.callback.call(undefined, null)); } catch (e) { r.reject(e); }
      return;
    }
    r.granted = true;
    var lock = Object.create(Lock.prototype);
    lockState.set(lock, { name: r.name, mode: r.mode });
    var result;
    try { result = Promise.resolve(r.callback.call(undefined, lock)); } catch (e) { result = Promise.reject(e); }
    // The lock is held until what the callback returned settles
    var release = function () {
      if (lockRequests[id] !== r) return;
      delete lockRequests[id];
      P.lockRelease(id);
    };
    result.then(function (value) { release(); r.resolve(value); }, function (error) { release(); r.reject(error); });
  };

  // ---- CompressionStream / DecompressionStream ----
  var codecSlice = 65536;   // input bytes handed to the codec at a time
  var streamState = new WeakMap();
  var bufferOf = function (chunk) {
    if (chunk instanceof ArrayBuffer) return chunk;
    if (ArrayBuffer.isView(chunk)) return chunk.buffer.slice(chunk.byteOffset, chunk.byteOffset + chunk.byteLength);
    throw new TypeError('The provided value is not of type (ArrayBuffer or ArrayBufferView)');
  };
  var codecStream = function (name, decompress) {
    var C = function (format) {
      if (!(this instanceof C)) throw needsNew(name);
      if (arguments.length < 1) throw tooFew(name, 1, 0);
      var codec = P.codecCreate(String(format), decompress);
      var emit = function (controller, buffer) {
        if (buffer.byteLength) controller.enqueue(new Uint8Array(buffer));
      };
      var transform = new TransformStream({
        transform: function (chunk, controller) {
          try {
            var input = bufferOf(chunk);
            if (input.byteLength <= codecSlice) {
              emit(controller, P.codecWrite(codec, input));
            } else {
              for (var at = 0; at < input.byteLength; at += codecSlice) {
                emit(controller, P.codecWrite(codec, input.slice(at, Math.min(at + codecSlice, input.byteLength))));
              }
            }
          } catch (e) {
            controller.error(e);
            throw e;
          }
        },
        flush: function (controller) {
          try {
            emit(controller, P.codecFinish(codec));
          } catch (e) {
            controller.error(e);
            throw e;
          }
        }
      });
      streamState.set(this, transform);
    };
    Object.defineProperty(C, 'name', { value: name, configurable: true });
    getter(C.prototype, 'readable', function () { return stateOf(streamState, this).readable; });
    getter(C.prototype, 'writable', function () { return stateOf(streamState, this).writable; });
    return C;
  };

  // ---- navigator.storage ----
  var StorageManager = function StorageManager() { throw new TypeError('Illegal constructor'); };
  var storageAnswer = function (member, answer) {
    if (!P.hasStorageKey()) return Promise.reject(new TypeError(failed('StorageManager', member, 'The origin of this context is opaque.')));
    return Promise.resolve(answer());
  };
  methods(StorageManager, {
    estimate: function () {
      return storageAnswer('estimate', function () { return { usage: P.storageUsage(), quota: P.storageQuota() }; });
    },
    // Nothing is kept from eviction, and there is no way to ask the user for it
    persisted: function () { return storageAnswer('persisted', function () { return false; }); },
    persist: function () { return storageAnswer('persist', function () { return false; }); }
  });

  // ---- navigator.permissions ----
  var permissionNames = ['accelerometer', 'ambient-light-sensor', 'background-fetch', 'background-sync', 'bluetooth',
    'camera', 'captured-surface-control', 'clipboard-read', 'clipboard-write', 'display-capture', 'geolocation',
    'gyroscope', 'idle-detection', 'local-fonts', 'magnetometer', 'microphone', 'midi', 'nfc', 'notifications',
    'payment-handler', 'periodic-background-sync', 'persistent-storage', 'push', 'screen-wake-lock',
    'speaker-selection', 'storage-access', 'top-level-storage-access', 'window-management'];
  // What the browser would answer now. It has no permission prompt, so what
  // needs one is denied; writing to the clipboard needs none.
  var permissionState = function (name) {
    if (P.worker || !P.secure()) return 'denied';
    if (name === 'clipboard-write') return 'granted';
    if (name === 'clipboard-read') return P.clipboardReadAsks() ? 'prompt' : 'denied';
    return 'denied';
  };
  var statusState = new WeakMap();
  var PermissionStatus = function PermissionStatus() { throw new TypeError('Illegal constructor'); };
  targetClass(PermissionStatus);
  getter(PermissionStatus.prototype, 'name', function () { return stateOf(statusState, this).name; });
  getter(PermissionStatus.prototype, 'state', function () { return stateOf(statusState, this).state; });
  var Permissions = function Permissions() { throw new TypeError('Illegal constructor'); };
  methods(Permissions, {
    query: function (descriptor) {
      var name;
      try {
        if (arguments.length < 1) throw new TypeError(failed('Permissions', 'query', '1 argument required, but only 0 present.'));
        if (!isObject(descriptor)) throw new TypeError(failed('Permissions', 'query', 'parameter 1 is not an object.'));
        name = descriptor.name;
        if (name === undefined) throw new TypeError(failed('Permissions', 'query', "Failed to read the 'name' property from 'PermissionDescriptor': Required member is undefined."));
        name = String(name);
        if (permissionNames.indexOf(name) < 0) {
          throw new TypeError(failed('Permissions', 'query', "Failed to read the 'name' property from 'PermissionDescriptor': The provided value '" + name + "' is not a valid enum value of type PermissionName."));
        }
      } catch (e) {
        return Promise.reject(e);
      }
      var status = newTarget(PermissionStatus.prototype);
      statusState.set(status, { name: name, state: permissionState(name) });
      status.onchange = null;
      return Promise.resolve(status);
    }
  });

  // ---- navigator.clipboard (pages only) ----
  var Clipboard = function Clipboard() { throw new TypeError('Illegal constructor'); };
  targetClass(Clipboard);
  var itemState = new WeakMap();   // ClipboardItem -> { types, data, presentationStyle }
  var ClipboardItem = function ClipboardItem(items, options) {
    if (!(this instanceof ClipboardItem)) throw needsNew('ClipboardItem');
    if (arguments.length < 1) throw tooFew('ClipboardItem', 1, 0);
    if (!isObject(items)) throw new TypeError("Failed to construct 'ClipboardItem': parameter 1 is not of type 'object'.");
    var types = Object.keys(items);
    if (!types.length) throw new TypeError("Failed to construct 'ClipboardItem': Empty dictionary argument");
    var data = {};
    for (var i = 0; i < types.length; i++) data[types[i]] = items[types[i]];
    var style = 'unspecified';
    if (isObject(options) && options.presentationStyle !== undefined) {
      style = String(options.presentationStyle);
      if (style !== 'unspecified' && style !== 'inline' && style !== 'attachment') {
        throw new TypeError("Failed to construct 'ClipboardItem': The provided value '" + style + "' is not a valid enum value of type PresentationStyle.");
      }
    }
    itemState.set(this, { types: types, data: data, presentationStyle: style });
  };
  getter(ClipboardItem.prototype, 'types', function () { return Object.freeze(stateOf(itemState, this).types.slice()); });
  getter(ClipboardItem.prototype, 'presentationStyle', function () { return stateOf(itemState, this).presentationStyle; });
  methods(ClipboardItem, {
    getType: function (type) {
      var s;
      try { s = stateOf(itemState, this); } catch (e) { return Promise.reject(e); }
      type = String(type);
      if (s.types.indexOf(type) < 0) return Promise.reject(domError('NotFoundError', failed('ClipboardItem', 'getType', 'The type was not found')));
      return Promise.resolve(s.data[type]).then(function (value) {
        return typeof value === 'string' ? new Blob([value], { type: type }) : value;
      });
    }
  });
  hidden(ClipboardItem, 'supports', function (type) { return String(type) === 'text/plain'; });
  // What became of a native clipboard call: 1 not allowed, 2 no clipboard
  var clipboardError = function (member, code) {
    if (code === 2) return domError('NotAllowedError', failed('Clipboard', member, 'The clipboard is not available.'));
    if (!P.activation()) return domError('NotAllowedError', failed('Clipboard', member, 'Must be handling a user gesture to use the clipboard.'));
    return domError('NotAllowedError', failed('Clipboard', member, member === 'writeText' || member === 'write' ? 'Write permission denied.' : 'Read permission denied.'));
  };
  var clipboardWrite = function (member, text) {
    var code = P.clipboardWrite(text);
    if (code !== 0) throw clipboardError(member, code);
  };
  var clipboardRead = function (member) {
    var text = P.clipboardRead();
    if (typeof text !== 'string') throw clipboardError(member, text);
    return text;
  };
  methods(Clipboard, {
    writeText: function (data) {
      try {
        if (arguments.length < 1) throw new TypeError(failed('Clipboard', 'writeText', '1 argument required, but only 0 present.'));
        clipboardWrite('writeText', String(data));
      } catch (e) {
        return Promise.reject(e);
      }
      return Promise.resolve();
    },
    readText: function () {
      try { return Promise.resolve(clipboardRead('readText')); } catch (e) { return Promise.reject(e); }
    },
    write: function (data) {
      var source;
      try {
        if (arguments.length < 1) throw new TypeError(failed('Clipboard', 'write', '1 argument required, but only 0 present.'));
        if (!isObject(data) || typeof data[Symbol.iterator] !== 'function') throw new TypeError(failed('Clipboard', 'write', 'The provided value cannot be converted to a sequence.'));
        var items = Array.from(data);
        for (var i = 0; i < items.length; i++) {
          if (!itemState.has(items[i])) throw new TypeError(failed('Clipboard', 'write', "Failed to convert value to 'ClipboardItem'."));
        }
        if (!P.activation()) throw clipboardError('write', 1);
        if (items.length !== 1) throw domError('NotAllowedError', failed('Clipboard', 'write', 'Support for multiple ClipboardItems is not implemented.'));
        var s = itemState.get(items[0]);
        for (var j = 0; j < s.types.length; j++) {
          if (s.types[j] !== 'text/plain') throw domError('NotAllowedError', failed('Clipboard', 'write', 'Type ' + s.types[j] + ' not supported on write.'));
        }
        source = s.data['text/plain'];
      } catch (e) {
        return Promise.reject(e);
      }
      return Promise.resolve(source).then(function (value) {
        if (typeof value === 'string') return value;
        if (value && typeof value.text === 'function') return value.text();
        throw new TypeError(failed('Clipboard', 'write', 'The text/plain representation is neither a string nor a Blob.'));
      }).then(function (text) { clipboardWrite('write', String(text)); });
    },
    read: function () {
      var text;
      try { text = clipboardRead('read'); } catch (e) { return Promise.reject(e); }
      if (text === '') return Promise.resolve([]);
      return Promise.resolve([new ClipboardItem({ 'text/plain': new Blob([text], { type: 'text/plain' }) })]);
    }
  });

  // ---- what other realms and the browser caused, one task each ----
  P.deliver = function (kind, id, a, b, c) {
    if (kind === 'message') {
      var channel = channels[id];
      if (channel) channel.dispatchEvent(messageEvent(c ? 'message' : 'messageerror', c ? a : null, b));
    } else if (kind === 'lock') {
      lockAnswer(id, a);
    } else if (kind === 'online') {
      scope.dispatchEvent(new Event(a ? 'online' : 'offline'));
    }
  };

  // ---- the globals and navigator's members ----
  var globals = {
    structuredClone: structuredCloneImpl, BroadcastChannel: BroadcastChannel, LockManager: LockManager, Lock: Lock,
    StorageManager: StorageManager, Permissions: Permissions, PermissionStatus: PermissionStatus
  };
  if (P.codecAvailable() && typeof TransformStream === 'function') {
    globals.CompressionStream = codecStream('CompressionStream', false);
    globals.DecompressionStream = codecStream('DecompressionStream', true);
  }
  if (!P.worker) {
    globals.Clipboard = Clipboard;
    globals.ClipboardItem = ClipboardItem;
  }
  for (var g in globals) def(g, globals[g]);

  if (nav) {
    var member = function (name, get) {
      try { Object.defineProperty(nav, name, { get: get, enumerable: true, configurable: true }); } catch (e) {}
    };
    var permissions = Object.create(Permissions.prototype);
    member('onLine', function () { return P.online(); });
    member('permissions', function () { return permissions; });
  }
  // navigator's secure-context members: the realm defines them over these
  hidden(P, 'nav_locks', Object.create(LockManager.prototype));
  hidden(P, 'nav_storage', Object.create(StorageManager.prototype));
  if (!P.worker) hidden(P, 'nav_clipboard', newTarget(Clipboard.prototype));
})();
)JS";
}

} // namespace Zepra::WebCore
