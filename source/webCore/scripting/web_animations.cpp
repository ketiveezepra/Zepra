// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file web_animations.cpp
 * @brief The Web Animations API (Web Animations 1), written in script.
 *
 * Timing follows the spec's model: an Animation has a start time or a hold
 * time on the document timeline (performance.now()), its KeyframeEffect
 * turns the animation's current time into an iteration progress (delay,
 * iterations, direction, easing, fill), and the keyframes are interpolated
 * at that progress per property.
 *
 * The values an element's animations produce are handed to the engine as
 * CSS text with __zepraSetAnimatedStyle(element, text). The style resolver
 * applies them in the animations origin of the cascade (above the style
 * attribute, below !important), so getComputedStyle, layout and paint all
 * see them, and the page's own inline style is never touched. While any
 * animation runs, one requestAnimationFrame loop samples them all.
 *
 * Values interpolate as numbers in the same places of the same text; a
 * transform as its list of functions (CSS Transforms 1 §10: "none" and a
 * shorter list are padded with identity functions) and, when the lists do
 * not match, as the decomposed 2D matrices; anything else whose texts differ
 * (a named colour against rgb(), em against px) is first resolved by the
 * engine on the element. Composite "add" and "accumulate" add to the value
 * the animations below produce. A finished animation every property of which
 * a later one replaces is removed (Web Animations 1 §5.5).
 *
 * Not done: ScrollTimeline, per-keyframe composite, iterationComposite, and
 * accumulate apart from add for transform lists.
 *
 * CSS animations and transitions run in the engine (css_animations.hpp).
 * getAnimations() gives them as CSSAnimation and CSSTransition objects,
 * whose members act on the engine's (__zepraCssAnimations); once one is
 * gone there, its object is an Animation of this script, finished or idle.
 * Changing the timing or keyframes of their effects does not reach the engine.
 */

#include "scripting/web_animations.hpp"

namespace Zepra::WebCore {

const char* webAnimationsScript() {
    return R"JS(
(function (g) {
  var E = typeof Element !== 'undefined' ? Element.prototype : null;
  if (!E || typeof __zepraSetAnimatedStyle !== 'function') return;
  var report = __zepraReportThrown;   // the browser's own: the page may replace reportError
  var setAnimated = __zepraSetAnimatedStyle;
  var now = function () { return (g.performance && performance.now) ? performance.now() : Date.now(); };
  // The browser's own from here on: zone.js (Angular) replaces these, and the
  // loop below would keep the page's zone busy on every frame
  var frameOf = g.requestAnimationFrame, microtaskOf = g.queueMicrotask, setTimeout = g.setTimeout, Map = g.Map;
  var raf = frameOf ? function (f) { return frameOf.call(g, f); } : function (f) { return setTimeout(function () { f(now()); }, 16); };
  var microtask = microtaskOf ? function (f) { microtaskOf.call(g, f); } : function (f) { Promise.resolve().then(f); };
  var abortError = function (msg) {
    if (typeof DOMException === 'function') return new DOMException(msg, 'AbortError');
    var e = new Error(msg); e.name = 'AbortError'; return e;
  };

  // ---------------------------------------------------------------- easing
  // <easing-function> (CSS Easing 1): linear, the cubic-bezier keywords,
  // cubic-bezier(), steps(), step-start/step-end
  function cubicBezier(x1, y1, x2, y2) {
    function sample(a, b, t) { return ((1 - 3 * b + 3 * a) * t + (3 * b - 6 * a)) * t * t + 3 * a * t; }
    function slope(a, b, t) { return 3 * (1 - 3 * b + 3 * a) * t * t + 2 * (3 * b - 6 * a) * t + 3 * a; }
    return function (x) {
      if (x <= 0) return x1 > 0 ? (y1 / x1) * x : (x2 > 0 ? (y2 / x2) * x : 0);
      if (x >= 1) return x2 < 1 ? 1 + ((y2 - 1) / (x2 - 1)) * (x - 1) : 1;
      var t = x;
      for (var i = 0; i < 8; i++) {           // Newton
        var err = sample(x1, x2, t) - x, d = slope(x1, x2, t);
        if (Math.abs(err) < 1e-7) return sample(y1, y2, t);
        if (Math.abs(d) < 1e-7) break;
        t -= err / d;
      }
      var lo = 0, hi = 1; t = x;               // bisection fallback
      for (var j = 0; j < 40; j++) {
        var v = sample(x1, x2, t);
        if (Math.abs(v - x) < 1e-7) break;
        if (v < x) lo = t; else hi = t;
        t = (lo + hi) / 2;
      }
      return sample(y1, y2, t);
    };
  }
  function steps(n, pos) {
    var jumps = pos === 'jump-both' ? n + 1 : pos === 'jump-none' ? n - 1 : n;
    return function (x, before) {
      var step = Math.floor(x * n);
      if (pos === 'jump-start' || pos === 'start' || pos === 'jump-both') step++;
      if (before && Math.floor(x * n) === x * n) step--;   // the before flag (CSS Easing 1 §3.1)
      if (x >= 0 && step < 0) step = 0;
      if (x <= 1 && step > jumps) step = jumps;
      return step / jumps;
    };
  }
  // linear(<stop>#) (CSS Easing 2 §2): each stop an output with up to two
  // input percentages; stops without one are spread evenly between their
  // neighbours, and inputs never go backwards
  function linearEasing(body) {
    var pts = [], parts = body.split(',');
    for (var i = 0; i < parts.length; i++) {
      var tok = parts[i].trim().split(/\s+/);
      if (!tok[0] || tok.length > 3 || !/^[-+]?(?:\d+\.?\d*|\.\d+)(?:e[-+]?\d+)?$/i.test(tok[0])) return null;
      var out = +tok[0], ins = [];
      for (var k = 1; k < tok.length; k++) {
        if (!/^[-+]?(?:\d+\.?\d*|\.\d+)(?:e[-+]?\d+)?%$/i.test(tok[k])) return null;
        ins.push(parseFloat(tok[k]) / 100);
      }
      pts.push({ out: out, input: ins.length ? ins[0] : null });
      if (ins.length === 2) pts.push({ out: out, input: ins[1] });
    }
    if (pts.length < 2) return null;
    if (pts[0].input === null) pts[0].input = 0;
    if (pts[pts.length - 1].input === null) pts[pts.length - 1].input = 1;
    var largest = -Infinity;
    for (var a = 0; a < pts.length; a++) {
      if (pts[a].input === null) continue;
      pts[a].input = largest = Math.max(pts[a].input, largest);
    }
    for (var b = 1; b < pts.length; ) {
      if (pts[b].input !== null) { b++; continue; }
      var e = b; while (pts[e].input === null) e++;
      var from = pts[b - 1].input, to = pts[e].input;
      for (var c = b; c < e; c++) pts[c].input = from + (to - from) * (c - b + 1) / (e - b + 1);
      b = e;
    }
    return function (x) {
      var at = 0;
      for (var i = 0; i < pts.length; i++) if (pts[i].input <= x) at = i;
      if (at === pts.length - 1) at--;
      var A = pts[at], B = pts[at + 1];
      if (A.input === B.input) return B.out;
      return A.out + (x - A.input) / (B.input - A.input) * (B.out - A.out);
    };
  }
  var easingCache = {};
  function parseEasing(text) {
    var s = String(text === undefined ? 'linear' : text).trim().toLowerCase();
    if (easingCache[s]) return easingCache[s];
    var fn = null, m;
    if (s === 'linear') fn = function (x) { return x; };
    else if (s === 'ease') fn = cubicBezier(0.25, 0.1, 0.25, 1);
    else if (s === 'ease-in') fn = cubicBezier(0.42, 0, 1, 1);
    else if (s === 'ease-out') fn = cubicBezier(0, 0, 0.58, 1);
    else if (s === 'ease-in-out') fn = cubicBezier(0.42, 0, 0.58, 1);
    else if (s === 'step-start') fn = steps(1, 'jump-start');
    else if (s === 'step-end') fn = steps(1, 'jump-end');
    else if ((m = /^cubic-bezier\(\s*([^,]+),([^,]+),([^,]+),([^)]+)\)$/.exec(s))) {
      var a = [+m[1], +m[2], +m[3], +m[4]];
      if (a.every(isFinite) && a[0] >= 0 && a[0] <= 1 && a[2] >= 0 && a[2] <= 1) fn = cubicBezier(a[0], a[1], a[2], a[3]);
    } else if ((m = /^steps\(\s*(\d+)\s*(?:,\s*(jump-start|jump-end|jump-none|jump-both|start|end)\s*)?\)$/.exec(s))) {
      var n = parseInt(m[1], 10), p = m[2] || 'jump-end';
      if (n > 0 && !(p === 'jump-none' && n < 2)) fn = steps(n, p);
    } else if ((m = /^linear\(([^()]*)\)$/.exec(s))) {
      fn = linearEasing(m[1]);
    }
    if (!fn) throw new TypeError("'" + text + "' is not a valid value for easing");
    easingCache[s] = fn;
    return fn;
  }

  // ---------------------------------------------------------------- values
  function cssName(prop) {
    if (prop === 'cssFloat') return 'float';
    if (prop.indexOf('--') === 0) return prop;
    var name = prop.replace(/[A-Z]/g, function (c) { return '-' + c.toLowerCase(); });
    if (/^(webkit|moz|ms)-/.test(name)) name = '-' + name;
    return name;
  }
  function propName(css) {   // the name a keyframe object has it under
    if (css === 'float') return 'cssFloat';
    return css.indexOf('--') === 0 ? css : css.replace(/^-(?=(?:webkit|moz|ms)-)/, '').replace(/-([a-z])/g, function (m, c) { return c.toUpperCase(); });
  }
  var NUM = /[-+]?(?:\d+\.?\d*|\.\d+)(?:e[-+]?\d+)?/gi;
  function hexToRgb(v) {
    return v.replace(/#([0-9a-f]{3,8})\b/gi, function (all, h) {
      if (h.length === 3 || h.length === 4) h = h.replace(/./g, function (c) { return c + c; });
      if (h.length !== 6 && h.length !== 8) return all;
      var r = parseInt(h.substr(0, 2), 16), gg = parseInt(h.substr(2, 2), 16), b = parseInt(h.substr(4, 2), 16);
      var a = h.length === 8 ? parseInt(h.substr(6, 2), 16) / 255 : 1;
      return 'rgba(' + r + ', ' + gg + ', ' + b + ', ' + a + ')';
    }).replace(/\brgb\(([^)]*)\)/gi, function (all, inner) {
      return inner.split(',').length === 3 ? 'rgba(' + inner + ', 1)' : all;
    }).replace(/\btransparent\b/gi, 'rgba(0, 0, 0, 0)');
  }
  function shape(v) { return { nums: (v.match(NUM) || []).map(Number), rest: v.split(NUM) }; }
  function sameShape(A, B) {
    if (A.nums.length !== B.nums.length || !A.nums.length || A.rest.length !== B.rest.length) return false;
    for (var i = 0; i < A.rest.length; i++) if (A.rest[i].trim() !== B.rest[i].trim()) return false;
    return true;
  }
  // Colour channels are whole numbers in [0, 255], alpha is in [0, 1]
  function clampColours(text) {
    return text.replace(/rgba\(([^)]*)\)/gi, function (all, inner) {
      var c = inner.split(',').map(function (x) { return +x; });
      if (c.length !== 4 || !c.every(isFinite)) return all;
      return 'rgba(' + [0, 1, 2].map(function (i) { return Math.max(0, Math.min(255, Math.round(c[i]))); }).join(', ') +
             ', ' + Math.max(0, Math.min(1, c[3])) + ')';
    });
  }
  function round4(x) { return Math.round(x * 10000) / 10000; }
  // Numbers in the same places of the same text, mixed by `mix`; null when
  // the texts differ in anything but their numbers
  function mixNumbers(sa, sb, mix) {
    var A = shape(hexToRgb(sa)), B = shape(hexToRgb(sb));
    if (!sameShape(A, B)) return null;
    var out = A.rest[0];
    for (var k = 0; k < A.nums.length; k++) out += round4(mix(A.nums[k], B.nums[k])) + A.rest[k + 1];
    return clampColours(out);
  }

  // ------------------------------------------------------------ transforms
  var FN = /([a-z][a-z0-9]*)\(([^()]*(?:\([^()]*\)[^()]*)*)\)/gi;
  // A transform list as [{ name, args }]; [] for none; null when it is not
  // a plain list of functions
  function parseFns(v) {
    v = String(v).trim();
    if (v === 'none' || v === '') return [];
    var out = [], m, last = 0;
    FN.lastIndex = 0;
    while ((m = FN.exec(v))) {
      if (v.slice(last, m.index).trim()) return null;
      out.push({ name: m[1], kind: m[1].toLowerCase(), args: m[2].split(',').map(function (x) { return x.trim(); }) });
      last = FN.lastIndex;
    }
    if (v.slice(last).trim() || !out.length) return null;
    return out;
  }
  var DIM = /^([-+]?(?:\d+\.?\d*|\.\d+)(?:e[-+]?\d+)?)([a-z%]*)$/i;
  var ANGLE = { deg: 1, grad: 0.9, rad: 180 / Math.PI, turn: 360 };
  // The function that does nothing, of the same kind as `f`
  function identityFn(f) {
    var n = f.kind, args;
    if (n === 'matrix') args = ['1', '0', '0', '1', '0', '0'];
    else if (n === 'matrix3d') args = ['1', '0', '0', '0', '0', '1', '0', '0', '0', '0', '1', '0', '0', '0', '0', '1'];
    else if (n === 'perspective') return null;
    else if (n.indexOf('scale') === 0) args = f.args.map(function () { return '1'; });
    else if (n === 'rotate3d') args = f.args.slice(0, 3).concat(['0deg']);
    else {
      args = [];
      for (var i = 0; i < f.args.length; i++) {
        var m = DIM.exec(f.args[i]);
        if (!m) return null;
        args.push('0' + m[2]);
      }
    }
    return { name: f.name, kind: n, args: args };
  }
  function mixArg(a, b, t) {
    var A = DIM.exec(a), B = DIM.exec(b);
    if (!A || !B) return null;
    var x = +A[1], y = +B[1], ua = A[2].toLowerCase(), ub = B[2].toLowerCase();
    if (ua !== ub) {
      if (x === 0 && !ua) ua = ub;
      else if (y === 0 && !ub) ub = ua;
    }
    if (ua === ub) return round4(x + (y - x) * t) + ua;
    if (ANGLE[ua] && ANGLE[ub]) return round4(x * ANGLE[ua] + (y * ANGLE[ub] - x * ANGLE[ua]) * t) + 'deg';
    if (!ua || !ub || ANGLE[ua] || ANGLE[ub]) return null;
    return 'calc(' + round4(x * (1 - t)) + ua + ' + ' + round4(y * t) + ub + ')';   // two kinds of length
  }
  function mixFn(a, b, t) {
    if (a.kind !== b.kind) return null;
    var x = a.args, y = b.args;
    if (x.length !== y.length) {
      // translate(x) is translate(x, 0); scale(s) is scale(s, s); skew(a) is skew(a, 0)
      var fill = function (l) {
        if (l.length !== 1) return l;
        if (a.kind === 'translate') return [l[0], '0px'];
        if (a.kind === 'scale') return [l[0], l[0]];
        if (a.kind === 'skew') return [l[0], '0deg'];
        return l;
      };
      x = fill(x); y = fill(y);
      if (x.length !== y.length) return null;
    }
    var out = [];
    for (var i = 0; i < x.length; i++) {
      var v = mixArg(x[i], y[i], t);
      if (v === null) return null;
      out.push(v);
    }
    return a.name + '(' + out.join(', ') + ')';
  }
  function toMatrix(v) {
    if (v === null || v === undefined) return null;
    v = String(v).trim();
    if (v === 'none' || v === '') return [1, 0, 0, 1, 0, 0];
    var m = /^matrix\(([^)]*)\)$/i.exec(v);
    if (!m) return null;
    var n = m[1].split(',').map(Number);
    return n.length === 6 && n.every(isFinite) ? n : null;
  }
  // CSS Transforms 1 §12.1: a 2D matrix as translation, scale, angle and
  // what is left of the 2x2 part
  function decompose(m) {
    var a = m[0], b = m[1], c = m[2], d = m[3];
    var sx = Math.sqrt(a * a + b * b), sy = Math.sqrt(c * c + d * d);
    if (a * d - b * c < 0) { if (a < d) sx = -sx; else sy = -sy; }
    if (sx) { a /= sx; b /= sx; }
    if (sy) { c /= sy; d /= sy; }
    var angle = Math.atan2(b, a);
    if (angle) {
      var sn = -b, cs = a, m11 = a, m12 = b, m21 = c, m22 = d;
      a = cs * m11 + sn * m21; b = cs * m12 + sn * m22;
      c = -sn * m11 + cs * m21; d = -sn * m12 + cs * m22;
    }
    return { tx: m[4], ty: m[5], sx: sx, sy: sy, angle: angle * 180 / Math.PI, m: [a, b, c, d] };
  }
  function mixMatrix(ma, mb, t) {
    var A = decompose(ma), B = decompose(mb);
    if ((A.sx < 0 && B.sy < 0) || (A.sy < 0 && B.sx < 0)) {
      A.sx = -A.sx; A.sy = -A.sy;
      A.angle += A.angle < 0 ? 180 : -180;
    }
    if (!A.angle) A.angle = 360;
    if (!B.angle) B.angle = 360;
    if (Math.abs(A.angle - B.angle) > 180) { if (A.angle > B.angle) A.angle -= 360; else B.angle -= 360; }
    var l = function (x, y) { return x + (y - x) * t; };
    var tx = l(A.tx, B.tx), ty = l(A.ty, B.ty), sx = l(A.sx, B.sx), sy = l(A.sy, B.sy);
    var rad = l(A.angle, B.angle) * Math.PI / 180, cos = Math.cos(rad), sin = Math.sin(rad);
    var m11 = l(A.m[0], B.m[0]), m12 = l(A.m[1], B.m[1]), m21 = l(A.m[2], B.m[2]), m22 = l(A.m[3], B.m[3]);
    var e = tx * m11 + ty * m21, f = tx * m12 + ty * m22;
    var r11 = m11 * cos + m21 * sin, r12 = m12 * cos + m22 * sin;
    var r21 = -m11 * sin + m21 * cos, r22 = -m12 * sin + m22 * cos;
    var r6 = function (x) { return Math.round(x * 1e6) / 1e6; };
    return 'matrix(' + [r6(r11 * sx), r6(r12 * sx), r6(r21 * sy), r6(r22 * sy), r6(e), r6(f)].join(', ') + ')';
  }
  // CSS Transforms 1 §10: function by function when the lists match (none
  // and a shorter list stand for identity functions), else by matrix
  function mixTransform(a, b, t, resolve) {
    var A = parseFns(a), B = parseFns(b);
    if (A && B) {
      var n = Math.max(A.length, B.length), parts = [], ok = true;
      for (var i = 0; ok && i < n; i++) {
        var fa = A[i] || identityFn(B[i]), fb = B[i] || identityFn(A[i]);
        var part = fa && fb ? mixFn(fa, fb, t) : null;
        if (part === null) ok = false; else parts.push(part);
      }
      if (ok) return parts.length ? parts.join(' ') : 'none';
    }
    var ma = toMatrix(resolve ? resolve(a) : a), mb = toMatrix(resolve ? resolve(b) : b);
    return ma && mb ? mixMatrix(ma, mb, t) : null;
  }
  // translate, rotate and scale: none is the value that does nothing, with
  // as many parts as the other value
  function individualIdentity(prop, other) {
    return other.split(/\s+/).map(function (tok) {
      var m = DIM.exec(tok);
      return prop === 'scale' ? '1' : m ? '0' + m[2] : tok;
    }).join(' ');
  }

  // Interpolates two values of `prop` (a CSS name): numbers in the same
  // places of the same text (lengths, rgba() colours), transforms by their
  // functions or matrices, the values the engine resolves them to on the
  // element (`resolve`, when there is one) when their texts differ, else
  // the second value from half way on (discrete animation)
  function interpolate(a, b, t, prop, resolve) {
    if (t === 0) return a;
    if (t === 1) return b;
    var sa = String(a).trim(), sb = String(b).trim();
    if (sa === sb) return a;
    if (prop === 'visibility') return (sa === 'visible' || sb === 'visible') && t > 0 && t < 1 ? 'visible' : (t < 0.5 ? a : b);
    if (prop === 'transform') {
      var tr = mixTransform(sa, sb, t, resolve);
      if (tr !== null) return tr;
    }
    if (prop === 'translate' || prop === 'rotate' || prop === 'scale') {
      if (sa === 'none' && sb !== 'none') sa = individualIdentity(prop, sb);
      else if (sb === 'none' && sa !== 'none') sb = individualIdentity(prop, sa);
    }
    if (/^-?0$/.test(sa) && /\d[a-z%]+$/i.test(sb)) sa = '0' + sb.replace(/^.*\d/, '');
    if (/^-?0$/.test(sb) && /\d[a-z%]+$/i.test(sa)) sb = '0' + sa.replace(/^.*\d/, '');
    var mix = function (x, y) { return x + (y - x) * t; };
    var out = mixNumbers(sa, sb, mix);
    if (out === null && resolve && prop !== 'transform') {
      var ra = resolve(a), rb = resolve(b);
      if (ra && rb) out = mixNumbers(String(ra).trim(), String(rb).trim(), mix);
    }
    return out === null ? (t < 0.5 ? a : b) : out;
  }
  // Composite "add"/"accumulate" (Web Animations 1 §5.4.3): the value on
  // top of the one under it. Lists (transform, filter) are joined; numbers
  // in the same places add up; anything else replaces.
  function addValues(prop, under, v) {
    under = String(under === undefined || under === null ? '' : under).trim();
    v = String(v).trim();
    if (!under) return v;
    if (prop === 'transform' || prop === 'filter' || prop === 'backdrop-filter') {
      if (under === 'none') return v;
      return v === 'none' ? under : under + ' ' + v;
    }
    var sum = mixNumbers(under, v, function (x, y) { return x + y; });
    return sum === null ? v : sum;
  }

  // ------------------------------------------------------------- keyframes
  // Keyframes in either form (Web Animations 1 §5.3.3): an array of
  // keyframe objects, or one object of property -> value(s)
  function normalizeKeyframes(input) {
    var frames = [];
    if (input === null || input === undefined) return frames;
    if (typeof input !== 'object') throw new TypeError("Failed to execute 'animate' on 'Element': The provided value is not of type '(sequence<object> or object)'.");
    var iter = typeof Symbol !== 'undefined' && Symbol.iterator && typeof input[Symbol.iterator] === 'function';
    if (Array.isArray(input) || iter) {
      var list = Array.isArray(input) ? input : Array.from(input);
      for (var i = 0; i < list.length; i++) {
        var src = list[i], f = { offset: null, easing: 'linear', composite: 'replace', props: {} };
        if (src === null || typeof src !== 'object') throw new TypeError('Keyframes must be objects');
        for (var k in src) {
          if (k === 'offset') f.offset = src[k] === null || src[k] === undefined ? null : +src[k];
          else if (k === 'easing') f.easing = String(src[k]);
          else if (k === 'composite') f.composite = String(src[k]);
          else if (src[k] !== undefined) f.props[k] = String(src[k]);
        }
        frames.push(f);
      }
    } else {
      // Property-indexed: each property's values are spaced evenly
      var props = Object.keys(input).filter(function (k) { return k !== 'offset' && k !== 'easing' && k !== 'composite'; });
      var count = 0;
      props.forEach(function (p) { var v = input[p]; count = Math.max(count, Array.isArray(v) ? v.length : 1); });
      var offsets = Array.isArray(input.offset) ? input.offset : input.offset !== undefined ? [input.offset] : [];
      var easings = Array.isArray(input.easing) ? input.easing : input.easing !== undefined ? [input.easing] : [];
      props.forEach(function (p) {
        var values = Array.isArray(input[p]) ? input[p] : [input[p]];
        values.forEach(function (v, idx) {
          var off = values.length === 1 ? 1 : idx / (values.length - 1);
          var f = null;
          for (var j = 0; j < frames.length; j++) if (frames[j]._computed === off) { f = frames[j]; break; }
          if (!f) { f = { offset: null, _computed: off, easing: 'linear', composite: 'replace', props: {} }; frames.push(f); }
          f.props[p] = String(v);
        });
      });
      frames.sort(function (a, b) { return a._computed - b._computed; });
      frames.forEach(function (f, idx) {
        if (offsets[idx] !== undefined && offsets[idx] !== null) f.offset = +offsets[idx];
        if (easings.length) f.easing = String(easings[idx % easings.length]);
        f.offset = f.offset === null ? f._computed : f.offset;
        delete f._computed;
      });
    }
    var last = -Infinity;
    frames.forEach(function (f) {
      if (f.offset !== null) {
        if (!(f.offset >= 0 && f.offset <= 1)) throw new TypeError('Offsets must be null or in the range [0,1].');
        if (f.offset < last) throw new TypeError('Offsets must be monotonically non-decreasing.');
        last = f.offset;
      }
      parseEasing(f.easing);
    });
    return frames;
  }
  // Missing offsets: first 0 (1 when alone), last 1, the rest evenly between
  function computedOffsets(frames) {
    var n = frames.length, out = frames.map(function (f) { return f.offset; });
    if (!n) return out;
    if (out[n - 1] === null) out[n - 1] = 1;
    if (n > 1 && out[0] === null) out[0] = 0;
    for (var i = 1; i < n; ) {
      if (out[i] !== null) { i++; continue; }
      var j = i; while (out[j] === null) j++;
      var a = out[i - 1], b = out[j];
      for (var k = i; k < j; k++) out[k] = a + (b - a) * (k - i + 1) / (j - i + 1);
      i = j;
    }
    return out;
  }

  // ---------------------------------------------------------------- timing
  function normalizeTiming(options, base) {
    var t = base ? Object.assign({}, base) : { delay: 0, endDelay: 0, fill: 'auto', iterationStart: 0, iterations: 1,
                                               duration: 'auto', direction: 'normal', easing: 'linear' };
    if (typeof options === 'number') options = { duration: options };
    if (options && typeof options === 'object') {
      ['delay', 'endDelay', 'iterationStart', 'iterations'].forEach(function (k) { if (options[k] !== undefined) t[k] = +options[k]; });
      if (options.duration !== undefined) t.duration = options.duration === 'auto' ? 'auto' : +options.duration;
      if (options.fill !== undefined) t.fill = String(options.fill);
      if (options.direction !== undefined) t.direction = String(options.direction);
      if (options.easing !== undefined) t.easing = String(options.easing);
    }
    if (t.duration !== 'auto' && !(t.duration >= 0)) throw new TypeError("Failed to execute 'animate' on 'Element': duration must be non-negative or auto.");
    if (!(t.iterations >= 0)) throw new TypeError("Failed to execute 'animate' on 'Element': iterations must be non-negative.");
    if (!(t.iterationStart >= 0) || !isFinite(t.iterationStart)) throw new TypeError('iterationStart must be a non-negative number.');
    if (!isFinite(t.delay) || !isFinite(t.endDelay)) throw new TypeError('delay and endDelay must be finite.');
    if (['none', 'forwards', 'backwards', 'both', 'auto'].indexOf(t.fill) < 0) throw new TypeError("'" + t.fill + "' is not a valid fill mode");
    if (['normal', 'reverse', 'alternate', 'alternate-reverse'].indexOf(t.direction) < 0) throw new TypeError("'" + t.direction + "' is not a valid direction");
    parseEasing(t.easing);
    return t;
  }

  // ---------------------------------------------------------- KeyframeEffect
  function AnimationEffect() { throw new TypeError('Illegal constructor'); }
  function KeyframeEffect(target, keyframes, options) {
    if (target !== null && target !== undefined && !(target instanceof Element)) throw new TypeError("Failed to construct 'KeyframeEffect': parameter 1 is not of type 'Element'.");
    this.pseudoElement = null;
    this.composite = 'replace';
    this.iterationComposite = 'replace';
    if (keyframes instanceof KeyframeEffect) {      // copy constructor
      var src = keyframes;
      this._target = src._target; this._frames = src._frames.slice(); this._timing = Object.assign({}, src._timing);
      this.pseudoElement = src.pseudoElement; this.composite = src.composite;
    } else {
      this._target = target || null;
      this._frames = normalizeKeyframes(keyframes);
      this._timing = normalizeTiming(options);
      if (options && typeof options === 'object') {
        if (options.composite !== undefined) {
          var comp = String(options.composite);
          if (['replace', 'add', 'accumulate'].indexOf(comp) < 0) throw new TypeError("'" + comp + "' is not a valid value for composite");
          this.composite = comp;
        }
        if (options.pseudoElement !== undefined && options.pseudoElement !== null) this.pseudoElement = String(options.pseudoElement);
      }
    }
    this._animation = null;
  }
  KeyframeEffect.prototype = Object.create(AnimationEffect.prototype);
  KeyframeEffect.prototype.constructor = KeyframeEffect;
  Object.defineProperty(KeyframeEffect.prototype, 'target', {
    get: function () { return this._target; },
    set: function (v) { var old = this._target; this._target = v || null; this._underlying = null; this._resolvedValues = null; touch(old); touch(this._target); },
    configurable: true
  });
  KeyframeEffect.prototype.getKeyframes = function () {
    var offs = computedOffsets(this._frames);
    return this._frames.map(function (f, i) {
      var o = { offset: f.offset, computedOffset: offs[i], easing: f.easing, composite: 'auto' };
      for (var p in f.props) o[p] = f.props[p];
      return o;
    });
  };
  KeyframeEffect.prototype.setKeyframes = function (k) { this._frames = normalizeKeyframes(k); this._underlying = null; this._resolvedValues = null; touch(this._target); };
  KeyframeEffect.prototype.getTiming = function () {
    var t = Object.assign({}, this._timing);
    return t;
  };
  KeyframeEffect.prototype.updateTiming = function (o) { this._timing = normalizeTiming(o || {}, this._timing); if (this._animation) this._animation._update(); };
  KeyframeEffect.prototype._duration = function () { return this._timing.duration === 'auto' ? 0 : this._timing.duration; };
  KeyframeEffect.prototype._activeDuration = function () {
    var d = this._duration(), n = this._timing.iterations;
    return d === 0 || n === 0 ? 0 : d * n;
  };
  KeyframeEffect.prototype._endTime = function () {
    return Math.max(this._timing.delay + this._activeDuration() + this._timing.endDelay, 0);
  };
  // Web Animations 1 §4.8: local time -> iteration progress (null: no effect)
  KeyframeEffect.prototype._computed = function (localTime, rate) {
    var t = this._timing, d = this._duration(), ad = this._activeDuration(), end = this._endTime();
    var fill = t.fill === 'auto' ? 'none' : t.fill;
    var r = { localTime: localTime, activeDuration: ad, endTime: end, progress: null, currentIteration: null, phase: 'idle' };
    if (localTime === null) return r;
    var beforeEnd = Math.max(Math.min(t.delay, end), 0), activeEnd = Math.max(Math.min(t.delay + ad, end), 0);
    var phase;
    if (localTime < beforeEnd || (rate < 0 && localTime === beforeEnd)) phase = 'before';
    else if (localTime > activeEnd || (rate >= 0 && localTime === activeEnd)) phase = 'after';
    else phase = 'active';
    r.phase = phase;
    var activeTime = null;
    if (phase === 'before') { if (fill === 'backwards' || fill === 'both') activeTime = Math.max(localTime - t.delay, 0); }
    else if (phase === 'active') activeTime = localTime - t.delay;
    else if (fill === 'forwards' || fill === 'both') activeTime = Math.max(Math.min(localTime - t.delay, ad), 0);
    if (activeTime === null) return r;
    var overall = d === 0 ? (phase === 'before' ? t.iterationStart : t.iterationStart + t.iterations) : activeTime / d + t.iterationStart;
    var simple = overall === Infinity ? t.iterationStart % 1 : overall % 1;
    if (simple === 0 && (phase === 'after' || (phase === 'active' && activeTime === ad && ad > 0)) && t.iterations !== 0 && overall !== 0) simple = 1;
    var iteration = phase === 'after' && t.iterations === Infinity ? Infinity : simple === 1 ? Math.floor(overall) - 1 : Math.floor(overall);
    // The iteration's direction (§4.9.1): an infinite one counts as forwards
    var forwards = t.direction === 'normal';
    if (t.direction === 'alternate' || t.direction === 'alternate-reverse') {
      var dIter = t.direction === 'alternate-reverse' ? iteration + 1 : iteration;
      forwards = dIter === Infinity || dIter % 2 === 0;
    }
    var directed = forwards ? simple : 1 - simple;
    var beforeFlag = (phase === 'before' && forwards) || (phase === 'after' && !forwards);
    r.progress = parseEasing(t.easing)(directed, beforeFlag);
    r.currentIteration = iteration;
    return r;
  };
  KeyframeEffect.prototype.getComputedTiming = function () {
    var a = this._animation;
    var c = this._computed(a ? a.currentTime : null, a ? a.playbackRate : 1);
    var t = this.getTiming();
    t.duration = this._duration();
    t.fill = t.fill === 'auto' ? 'none' : t.fill;
    t.activeDuration = c.activeDuration; t.endTime = c.endTime; t.localTime = c.localTime;
    t.progress = c.progress; t.currentIteration = c.currentIteration;
    return t;
  };
  // The effect's value of each property at `progress` (Web Animations 1 §5.3.4)
  KeyframeEffect.prototype._values = function (progress) {
    var out = {}, frames = this._frames, offs = computedOffsets(frames), self = this;
    var names = {};
    frames.forEach(function (f) { for (var p in f.props) names[p] = true; });
    Object.keys(names).forEach(function (p) {
      var list = [];
      frames.forEach(function (f, i) { if (p in f.props) list.push({ offset: offs[i], value: f.props[p], easing: f.easing }); });
      // An implicit keyframe at 0 or 1 holds the underlying value
      if (!list.length) return;
      if (list[0].offset !== 0) list.unshift({ offset: 0, value: self._underlyingValue(p), easing: 'linear' });
      if (list[list.length - 1].offset !== 1) list.push({ offset: 1, value: self._underlyingValue(p), easing: 'linear' });
      var a, b;
      if (progress < 0 && list.length > 1) { a = list[0]; b = list[1]; }
      else if (progress >= 1) {
        var lastAt1 = list.length - 1;
        if (progress === 1) { out[p] = list[lastAt1].value; return; }
        a = list[list.length - 2]; b = list[list.length - 1];
        if (!a) { out[p] = b.value; return; }
      } else {
        var i = 0;
        while (i < list.length - 1 && list[i + 1].offset <= progress) i++;
        a = list[i]; b = list[Math.min(i + 1, list.length - 1)];
        if (a === b) { out[p] = a.value; return; }
      }
      var span = b.offset - a.offset;
      var local = span === 0 ? 0 : (progress - a.offset) / span;
      out[p] = interpolate(a.value, b.value, parseEasing(a.easing)(local), cssName(p),
                           function (v) { return self._resolved(p, v); });
    });
    return out;
  };
  // What the engine resolves `value` of property `p` to on the target (a
  // named colour as rgb(), em as px, a transform list as its matrix), read
  // once per value; null when there is nothing to ask (no target, or one
  // that is not rendered)
  KeyframeEffect.prototype._resolved = function (p, value) {
    if (!this._resolvedValues) this._resolvedValues = {};
    var key = p + '\n' + value;
    if (!(key in this._resolvedValues)) {
      var v = null;
      try {
        var t = this._target;
        if (t) {
          var saved = t.__zepraAnimatedText || '';
          setAnimated(t, cssName(p) + ': ' + value + ';');
          v = getComputedStyle(t).getPropertyValue(cssName(p)) || null;
          setAnimated(t, saved);
        }
      } catch (e) { v = null; }
      this._resolvedValues[key] = v;
    }
    return this._resolvedValues[key];
  };
  // The value of a property under this effect: the element's computed
  // value without its script animations, read once and kept
  KeyframeEffect.prototype._underlyingValue = function (p) {
    if (!this._underlying) this._underlying = {};
    if (!(p in this._underlying)) {
      var v = '';
      try {
        if (this._target) {
          var t = this._target, saved = t.__zepraAnimatedText || '';
          if (saved) setAnimated(t, '');
          v = getComputedStyle(t).getPropertyValue(cssName(p));
          if (saved) setAnimated(t, saved);
        }
      } catch (e) {}
      this._underlying[p] = v;
    }
    return this._underlying[p];
  };

  // --------------------------------------------------------------- timeline
  function AnimationTimeline() { throw new TypeError('Illegal constructor'); }
  function DocumentTimeline(options) {
    this._origin = options && options.originTime ? +options.originTime : 0;
  }
  DocumentTimeline.prototype = Object.create(AnimationTimeline.prototype);
  DocumentTimeline.prototype.constructor = DocumentTimeline;
  Object.defineProperty(DocumentTimeline.prototype, 'currentTime', {
    get: function () { return now() - this._origin; }, configurable: true
  });
  var docTimeline = new DocumentTimeline();

  // -------------------------------------------------------------- Animation
  var all = [];          // every animation not idle, in creation order (composite order)
  var touched = [];      // elements whose animated style must be recomposed
  var frameRequested = false;
  function touch(el) { if (el && touched.indexOf(el) < 0) touched.push(el); }

  function Animation(effect, timeline) {
    this._effect = effect || null;
    if (this._effect) this._effect._animation = this;
    this._timeline = timeline === undefined ? docTimeline : timeline;
    this._startTime = null;
    this._holdTime = null;
    this._rate = 1;
    this._pendingRate = null;
    this._state = 'idle';
    this._listeners = {};
    this._finishedSettled = false;
    this.id = '';
    this.onfinish = null;
    this.oncancel = null;
    this.onremove = null;
    this.replaceState = 'active';
    this.pending = false;
    this._newPromises();
    this._seq = ++Animation._count;
  }
  Animation._count = 0;
  Animation.prototype._newPromises = function () {
    var self = this;
    this._finished = new Promise(function (res, rej) { self._resolveFinished = res; self._rejectFinished = rej; });
    this._finished.catch(function () {});   // a cancel's rejection is not an unhandled one
    this._finishedSettled = false;
    this._ready = Promise.resolve(this);
  };
  Object.defineProperty(Animation.prototype, 'finished', { get: function () { return this._finished; }, configurable: true });
  Object.defineProperty(Animation.prototype, 'ready', { get: function () { return this._ready; }, configurable: true });
  Object.defineProperty(Animation.prototype, 'timeline', {
    get: function () { return this._timeline; }, set: function (t) { this._timeline = t; }, configurable: true
  });
  Object.defineProperty(Animation.prototype, 'effect', {
    get: function () { return this._effect; },
    set: function (e) {
      if (this._effect) { this._effect._animation = null; touch(this._effect._target); }
      this._effect = e || null;
      if (e) e._animation = this;
      this._update();
    }, configurable: true
  });
  Object.defineProperty(Animation.prototype, 'playbackRate', {
    get: function () { return this._rate; },
    set: function (r) {
      this._pendingRate = null;
      var ct = this.currentTime; this._rate = +r; if (ct !== null) this.currentTime = ct;
    }, configurable: true
  });
  // The rate play() and the play state go by: the one asked for last (§4.4.15.1)
  Animation.prototype._effectiveRate = function () { return this._pendingRate !== null ? this._pendingRate : this._rate; };
  // play(), pause() and updatePlaybackRate() take effect with the next
  // frame: until then the animation is pending (§4.4.8 to §4.4.10)
  var waiting = [];
  Animation.prototype._pend = function () {
    if (!this.pending) {
      this.pending = true;
      var self = this;
      this._ready = new Promise(function (res, rej) { self._resolveReady = res; self._rejectReady = rej; });
      this._ready.catch(function () {});
      waiting.push(this);
    }
    if (!frameRequested) { frameRequested = true; raf(frame); }
  };
  // The pending task's work: the start time, or the hold time of a pause
  Animation.prototype._start = function () {
    var tt = this._timelineTime();
    if (tt === null) return;
    if (this._state === 'running') {
      if (this._holdTime === null && this._startTime !== null) {
        if (this._pendingRate !== null) {
          var ct = (tt - this._startTime) * this._rate;
          if (this._pendingRate === 0) { this._holdTime = ct; this._startTime = tt; }
          else this._startTime = tt - ct / this._pendingRate;
        }
      } else if (this._holdTime !== null) {
        var rate = this._effectiveRate();
        if (rate !== 0) { this._startTime = tt - this._holdTime / rate; this._holdTime = null; }
        else this._startTime = tt;
      }
    }
    this._settlePending();
  };
  Animation.prototype._settlePending = function () {
    if (this._pendingRate !== null) { this._rate = this._pendingRate; this._pendingRate = null; }
    if (!this.pending) return;
    this.pending = false;
    var i = waiting.indexOf(this);
    if (i >= 0) waiting.splice(i, 1);
    this._resolveReady(this);
  };
  Animation.prototype._timelineTime = function () { return this._timeline ? this._timeline.currentTime : null; };
  Object.defineProperty(Animation.prototype, 'currentTime', {
    get: function () {
      if (this._holdTime !== null) return this._holdTime;
      var tt = this._timelineTime();
      if (tt === null || this._startTime === null) return null;
      return (tt - this._startTime) * this._rate;
    },
    set: function (v) {
      if (v === null) { if (this._holdTime !== null || this._startTime !== null) throw new TypeError('currentTime cannot be set to null'); return; }
      v = +v;
      var tt = this._timelineTime();
      if (this._startTime === null || tt === null || this._rate === 0) this._holdTime = v;
      else { this._startTime = tt - v / this._rate; this._holdTime = null; }
      if (this._state === 'idle') this._state = 'paused';
      if (this._state === 'finished') this._state = 'running';
      this._finishedSettled = false;
      this._update();
    }, configurable: true
  });
  Object.defineProperty(Animation.prototype, 'startTime', {
    get: function () { return this._startTime; },
    set: function (v) {
      if (v === null) { var ct = this.currentTime; this._startTime = null; this._holdTime = ct; if (ct !== null) this._state = 'paused'; }
      else { this._startTime = +v; this._holdTime = null; if (this._state === 'idle' || this._state === 'paused') this._state = 'running'; }
      this._settlePending();
      this._register();
      this._update();
    }, configurable: true
  });
  Object.defineProperty(Animation.prototype, 'playState', {
    get: function () {
      if (this._state === 'idle' || this.currentTime === null) return 'idle';
      if (this._state === 'paused') return 'paused';
      return this._isFinished() ? 'finished' : 'running';
    }, configurable: true
  });
  Animation.prototype._effectEnd = function () { return this._effect ? this._effect._endTime() : 0; };
  Animation.prototype._isFinished = function () {
    var ct = this.currentTime;
    if (ct === null) return false;
    var rate = this._effectiveRate();
    return (rate > 0 && ct >= this._effectEnd()) || (rate < 0 && ct <= 0);
  };
  Animation.prototype._register = function () {
    if (all.indexOf(this) < 0) { all.push(this); all.sort(function (a, b) { return a._seq - b._seq; }); }
  };
  Animation.prototype.play = function () {
    var ct = this.currentTime, end = this._effectEnd(), rate = this._effectiveRate();
    var seek = rate > 0 && (ct === null || ct < 0 || ct >= end) ? 0
             : rate < 0 && (ct === null || ct <= 0 || ct > end) ? end
             : rate === 0 && ct === null ? 0 : null;
    if (seek === Infinity) throw new (g.DOMException || Error)('Cannot play reversed Animation with infinite target effect end.', 'InvalidStateError');
    // One that plays goes on as it does
    if (seek === null && this._state === 'running' && this._holdTime === null && this._pendingRate === null) return;
    if (seek !== null) ct = seek;
    this._holdTime = ct;
    this._startTime = null;
    this._newPromisesIfSettled();   // a settled finished promise is replaced
    this._state = 'running';
    this._register();
    this._pend();
    this._update();
  };
  Animation.prototype._newPromisesIfSettled = function () { if (this._finishedSettled) this._newPromises(); };
  Animation.prototype.pause = function () {
    if (this._state === 'paused') return;
    var ct = this.currentTime;
    if (ct === null) ct = this._rate >= 0 ? 0 : this._effectEnd();
    this._holdTime = ct;
    this._startTime = null;
    this._newPromisesIfSettled();
    this._state = 'paused';
    this._register();
    this._pend();
    this._update();
  };
  Animation.prototype.finish = function () {
    var end = this._effectEnd();
    if (this._pendingRate !== null) { this._rate = this._pendingRate; this._pendingRate = null; }
    if (this._rate === 0 || (this._rate > 0 && end === Infinity)) throw new (g.DOMException || Error)('Cannot finish Animation', 'InvalidStateError');
    var limit = this._rate > 0 ? end : 0;
    var tt = this._timelineTime();
    if (tt !== null) { this._startTime = tt - limit / this._rate; this._holdTime = null; }
    else this._holdTime = limit;
    if (this._state === 'idle' || this._state === 'paused') this._state = 'running';
    this._settlePending();
    this._register();
    this._update(true);
  };
  Animation.prototype.cancel = function () {
    if (this._pendingRate !== null) { this._rate = this._pendingRate; this._pendingRate = null; }
    if (this.pending) {
      this.pending = false;
      var w = waiting.indexOf(this);
      if (w >= 0) waiting.splice(w, 1);
      this._rejectReady(abortError('The user aborted a request.'));
    }
    if (this._state !== 'idle') {
      if (!this._finishedSettled) { this._finishedSettled = true; this._rejectFinished(abortError('The user aborted a request.')); }
      this._newPromises();
      var self = this;
      microtask(function () { self._dispatch('cancel', { type: 'cancel', currentTime: null, timelineTime: self._timelineTime() }); });
    }
    this._state = 'idle';
    this._holdTime = null;
    this._startTime = null;
    var i = all.indexOf(this);
    if (i >= 0) all.splice(i, 1);
    if (this._effect) touch(this._effect._target);
    flush();
  };
  Animation.prototype.reverse = function () {
    var before = this._pendingRate;
    this._pendingRate = -this._effectiveRate();
    try { this.play(); } catch (e) { this._pendingRate = before; throw e; }
  };
  Animation.prototype.updatePlaybackRate = function (r) {
    r = +r;
    var state = this.playState;
    this._pendingRate = r;
    if (this.pending) return;
    if (state === 'running') { this._pend(); return; }
    // Nothing moves: at once
    var ct = this.currentTime;
    this._rate = r;
    this._pendingRate = null;
    if (state === 'finished' && r !== 0) { this._startTime = this._timelineTime() - ct / r; this._holdTime = null; }
    this._update();
  };
  Animation.prototype.persist = function () { this.replaceState = 'persisted'; };
  Animation.prototype.commitStyles = function () {
    var e = this._effect, el = e && e._target;
    if (!el || !el.style) return;
    var c = e._computed(this.currentTime, this._rate);
    if (c.progress === null) return;
    var vals = e._values(c.progress);
    for (var p in vals) el.style.setProperty(cssName(p), vals[p]);
  };
  Animation.prototype.addEventListener = function (type, fn) {
    if (typeof fn !== 'function' && !(fn && typeof fn.handleEvent === 'function')) return;
    (this._listeners[type] = this._listeners[type] || []).push(fn);
  };
  Animation.prototype.removeEventListener = function (type, fn) {
    var l = this._listeners[type]; if (!l) return;
    var i = l.indexOf(fn); if (i >= 0) l.splice(i, 1);
  };
  Animation.prototype.dispatchEvent = function (ev) { this._dispatch(ev.type, ev); return true; };
  Animation.prototype._dispatch = function (type, ev) {
    ev.target = ev.currentTarget = this;
    var h = this['on' + type];
    if (typeof h === 'function') { try { h.call(this, ev); } catch (e) { report(e); } }
    (this._listeners[type] || []).slice().forEach(function (fn) {
      try { typeof fn === 'function' ? fn.call(this, ev) : fn.handleEvent(ev); } catch (e) { report(e); }
    }, this);
  };
  // Updates the finished state (Web Animations 1 §4.4.15) and the styles
  Animation.prototype._update = function (synchronous) {
    this._checkFinished(synchronous);
    if (this._effect) touch(this._effect._target);
    flush();
  };
  Animation.prototype._checkFinished = function (synchronous) {
    if (!this.pending && this._state !== 'idle' && this._state !== 'paused' && this._isFinished()) {
      // A finished animation holds at its end
      var limit = this._rate > 0 ? this._effectEnd() : 0;
      var ct = this.currentTime;
      if ((this._rate > 0 && ct > limit) || (this._rate < 0 && ct < limit)) {
        this._holdTime = limit;
      }
      if (!this._finishedSettled) {
        this._finishedSettled = true;
        var self = this;
        // The finished promise resolves first; the finish event is a task
        // queued after it (§4.4.15 "finish notification steps")
        var fire = function () {
          var ev = { type: 'finish', currentTime: self.currentTime, timelineTime: self._timelineTime() };
          setTimeout(function () { self._dispatch('finish', ev); }, 0);
        };
        var notify = function () {
          if (self.playState !== 'finished') { self._finishedSettled = false; return; }
          self._resolveFinished(self);
          fire();
        };
        if (synchronous) { self._resolveFinished(self); fire(); }
        else microtask(notify);
      }
    }
  };

  // Web Animations 1 §5.5 "Replacing animations": a finished animation of
  // the document timeline is removed once later animations of its target
  // set every property it sets. Its replaceState becomes "removed", `remove`
  // is fired at it, and it has no effect any more; persist() keeps it.
  function removeReplaced() {
    var covered = new Map(), removed = [];
    for (var i = all.length - 1; i >= 0; i--) {
      var a = all[i], e = a._effect, el = e && e._target;
      if (!el || e.pseudoElement) continue;
      var names = {};
      e._frames.forEach(function (f) { for (var p in f.props) names[cssName(p)] = true; });
      var set = covered.get(el);
      if (!set) { set = {}; covered.set(el, set); }
      var replaced = a.replaceState === 'active' && a._timeline === docTimeline && a.playState === 'finished';
      if (replaced) {
        var any = false;
        for (var n in names) { any = true; if (!set[n]) { replaced = false; break; } }
        if (!any) replaced = false;
      }
      if (replaced) { all.splice(i, 1); removed.push(a); continue; }
      for (var k in names) set[k] = true;
    }
    removed.reverse().forEach(function (a) {
      a.replaceState = 'removed';
      if (a._effect) touch(a._effect._target);
      var ev = { type: 'remove', currentTime: a.currentTime, timelineTime: a._timelineTime() };
      setTimeout(function () { a._dispatch('remove', ev); }, 0);
    });
  }

  // Composes each touched element's animated style from its animations
  function flush() {
    removeReplaced();
    var targets = touched; touched = [];
    var running = false;
    var perTarget = new Map();
    for (var i = 0; i < all.length; i++) {
      var a = all[i], e = a._effect;
      if (a._state === 'running' && !a._isFinished()) running = true;
      if (!e || !e._target) continue;
      if (!perTarget.has(e._target)) perTarget.set(e._target, []);
      perTarget.get(e._target).push(a);
    }
    perTarget.forEach(function (list, el) { if (targets.indexOf(el) < 0) targets.push(el); });
    targets.forEach(function (el) {
      var vals = {};
      (perTarget.get(el) || []).forEach(function (a) {
        // (an effect on ::before or ::after does not style the element)
        if (a._effect.pseudoElement) return;
        var c = a._effect._computed(a.currentTime, a._rate);
        if (c.progress === null) return;
        var v = a._effect._values(c.progress), add = a._effect.composite !== 'replace';
        for (var p in v) {
          var name = cssName(p);
          // Later animations replace earlier ones, or add to what is under them
          vals[name] = add ? addValues(name, name in vals ? vals[name] : a._effect._underlyingValue(p), v[p]) : v[p];
        }
      });
      var text = Object.keys(vals).map(function (p) { return p + ': ' + vals[p]; }).join('; ');
      if (text) text += ';';
      if ((el.__zepraAnimatedText || '') !== text) {
        try { Object.defineProperty(el, '__zepraAnimatedText', { value: text, writable: true, configurable: true, enumerable: false }); }
        catch (x) { el.__zepraAnimatedText = text; }
        setAnimated(el, text);
      }
    });
    if (running && !frameRequested) { frameRequested = true; raf(frame); }
  }
  function frame() {
        frameRequested = false;
        waiting.slice().forEach(function (a) { a._start(); });
        var list = all.slice();
        for (var i = 0; i < list.length; i++) {
          var a = list[i];
          a._checkFinished(false);
          if (a._effect) touch(a._effect._target);
          // A finished animation that does not fill has no more effect
          if (a.playState === 'finished' && (!a._effect || a._effect._computed(a.currentTime, a._rate).progress === null)) {
            var at = all.indexOf(a);
            if (at >= 0) all.splice(at, 1);
          }
        }
        flush();
  }

  // ------------------------------------------- CSSAnimation, CSSTransition
  var native = typeof __zepraCssAnimations === 'function' ? __zepraCssAnimations : null;
  var known = new Map();      // the objects of the engine's animations, by id
  var watched = [];           // those a script waits for the end of
  var watching = false;
  var baseOf = {};
  ['currentTime', 'startTime', 'playbackRate', 'playState', 'finished'].forEach(function (k) { baseOf[k] = Object.getOwnPropertyDescriptor(Animation.prototype, k); });
  function CSSAnimation() { throw new TypeError('Illegal constructor'); }
  function CSSTransition() { throw new TypeError('Illegal constructor'); }
  function fromNative(entry) {
    var made = known.get(entry[0]);
    if (made) return made;
    var a = Object.create((entry[2] ? CSSTransition : CSSAnimation).prototype);
    Animation.call(a, null, undefined);
    var effect = new KeyframeEffect(entry[1], null, { duration: entry[4], delay: entry[5], iterations: entry[6], direction: entry[7], fill: entry[8] });
    effect._frames = entry[10].map(function (k) {
      var props = {};
      for (var i = 2; i < k.length; i += 2) props[propName(k[i])] = k[i + 1];
      return { offset: k[0], easing: k[1], props: props };
    });
    if (entry[2]) effect._timing.easing = entry[9];
    a._effect = effect;
    effect._animation = a;
    a._native = entry[0];
    a._state = 'running';
    Object.defineProperty(a, entry[2] ? 'transitionProperty' : 'animationName', { value: entry[3], enumerable: true });
    known.set(entry[0], a);
    return a;
  }
  // The engine's state of `a` ([currentTime, rate, paused, ended]); null once
  // it has none: `a` is a finished or cancelled animation of its own then
  function sync(a) {
    if (!a._native) return null;
    var s = native('read', a._native);
    if (typeof s === 'object') {
      if (s[3] && !s[2]) {
        if (!a._finishedSettled) finishedNow(a, s[0]);
      } else if (a._finishedSettled) a._newPromises();   // it plays again
      return s;
    }
    known.delete(a._native);
    a._native = 0;
    if (s) {
      a._holdTime = a._rate < 0 ? 0 : a._effectEnd();
      if (!a._finishedSettled) finishedNow(a, a._holdTime);
    } else {
      Animation.prototype.cancel.call(a);
    }
    return null;
  }
  function finishedNow(a, at) {
    a._finishedSettled = true;
    a._resolveFinished(a);
    setTimeout(function () { a._dispatch('finish', { type: 'finish', currentTime: at, timelineTime: a._timelineTime() }); }, 0);
  }
  function watch(a) {
    if (!a._native || watched.indexOf(a) >= 0) return;
    watched.push(a);
    look();
  }
  function look() {
    if (watching) return;
    var moving = false;
    watched = watched.filter(function (a) {
      var s = sync(a);
      if (s && !s[2] && !s[3]) moving = true;
      return s && !a._finishedSettled;
    });
    if (!watched.length) return;
    watching = true;
    var again = function () { watching = false; look(); };
    // (a paused one may go on by the page's style)
    if (moving) raf(again); else setTimeout(again, 100);
  }
  var control = function (a, what, value) { native(what, a._native, value); sync(a); };
  var overrides = {
    currentTime: {
      get: function () { var s = sync(this); return s ? s[0] : baseOf.currentTime.get.call(this); },
      set: function (v) { if (sync(this) && v !== null) control(this, 'seek', +v); else baseOf.currentTime.set.call(this, v); }
    },
    startTime: {
      get: function () {
        var s = sync(this);
        return !s ? baseOf.startTime.get.call(this) : s[2] || s[1] === 0 ? null : this._timelineTime() - s[0] / s[1];
      },
      set: function (v) {
        var s = sync(this);
        if (!s) baseOf.startTime.set.call(this, v);
        else if (v === null) control(this, 'pause');
        else { control(this, 'play'); control(this, 'seek', (this._timelineTime() - v) * s[1]); }
      }
    },
    playbackRate: {
      get: function () { var s = sync(this); return s ? s[1] : baseOf.playbackRate.get.call(this); },
      set: function (r) { if (sync(this)) { this._rate = +r; control(this, 'rate', +r); } else baseOf.playbackRate.set.call(this, r); }
    },
    playState: {
      get: function () { var s = sync(this); return !s ? baseOf.playState.get.call(this) : s[2] ? 'paused' : s[3] ? 'finished' : 'running'; }
    },
    finished: { get: function () { if (sync(this)) watch(this); return this._finished; } }
  };
  var methods = {
    play: function () { if (sync(this)) control(this, 'play'); else Animation.prototype.play.call(this); },
    pause: function () { if (sync(this)) control(this, 'pause'); else Animation.prototype.pause.call(this); },
    cancel: function () {
      if (!sync(this)) { Animation.prototype.cancel.call(this); return; }
      control(this, 'cancel');
    },
    finish: function () {
      var s = sync(this);
      if (!s) { Animation.prototype.finish.call(this); return; }
      if (s[1] === 0 || (s[1] > 0 && this._effectEnd() === Infinity)) throw new (g.DOMException || Error)('Cannot finish Animation with an infinite target effect end.', 'InvalidStateError');
      control(this, 'finish');
    },
    reverse: function () {
      var s = sync(this);
      if (!s) { Animation.prototype.reverse.call(this); return; }
      if (s[1] > 0 && s[0] <= 0 && this._effectEnd() === Infinity) throw new (g.DOMException || Error)('Cannot play reversed Animation with infinite target effect end.', 'InvalidStateError');
      this._rate = -s[1];
      native('rate', this._native, -s[1]);
      control(this, 'play');
    },
    updatePlaybackRate: function (r) { if (sync(this)) this.playbackRate = r; else Animation.prototype.updatePlaybackRate.call(this, r); },
    addEventListener: function (type, fn) { Animation.prototype.addEventListener.call(this, type, fn); watch(this); },
    // (its styles are the engine's)
    _update: function (synchronous) { if (!this._native) Animation.prototype._update.call(this, synchronous); }
  };
  [CSSAnimation, CSSTransition].forEach(function (C) {
    Object.setPrototypeOf(C, Animation);
    C.prototype = Object.create(Animation.prototype, { constructor: { value: C, writable: true, configurable: true } });
    for (var k in overrides) Object.defineProperty(C.prototype, k, { get: overrides[k].get, set: overrides[k].set, configurable: true });
    for (var m in methods) Object.defineProperty(C.prototype, m, { value: methods[m], writable: true, configurable: true });
    ['onfinish', 'oncancel'].forEach(function (name) {
      Object.defineProperty(C.prototype, name, {
        get: function () { return this['_' + name] || null; },
        set: function (fn) { this['_' + name] = fn; if (typeof fn === 'function') watch(this); }, configurable: true
      });
    });
  });
  // Those with an effect on `root`, in composite order; the ones scripts
  // have hear first of what the style change this makes ends
  function cssAnimations(root, subtree) {
    if (!native) return [];
    var list = native('list', root, subtree);
    known.forEach(sync);
    return list.map(fromNative);
  }

  // ---------------------------------------------------------------- install
  E.animate = function animate(keyframes, options) {
    var effect = new KeyframeEffect(this, keyframes, options);
    var timeline = options && typeof options === 'object' && options.timeline !== undefined ? options.timeline : docTimeline;
    var a = new Animation(effect, timeline);
    if (options && typeof options === 'object' && options.id !== undefined) a.id = String(options.id);
    a.play();
    return a;
  };
  function relevant(a) {
    if (a._state === 'idle' || !a._effect) return false;
    if (a.playState !== 'finished') return true;
    var c = a._effect._computed(a.currentTime, a._rate);
    return c.progress !== null;   // still filling
  }
  E.getAnimations = function getAnimations(options) {
    var el = this, sub = options && options.subtree;
    return cssAnimations(el, !!sub).concat(all.filter(function (a) {
      var t = a._effect && a._effect._target;
      return relevant(a) && t && (t === el || (sub && el.contains && el.contains(t)));
    }));
  };
  // On Document.prototype: the page's document object can be made after this
  // script runs (a navigation keeps the realm)
  var D = typeof Document !== 'undefined' && Document.prototype ? Document.prototype
        : (typeof document !== 'undefined' ? document : null);
  if (D) {
    D.getAnimations = function getAnimations() { return cssAnimations(this, true).concat(all.filter(relevant)); };
    try { Object.defineProperty(D, 'timeline', { get: function () { return docTimeline; }, configurable: true }); }
    catch (x) { D.timeline = docTimeline; }
  }
  var def = typeof __zepraDefineGlobal === 'function' ? __zepraDefineGlobal : function (n, v) { g[n] = v; };
  def('Animation', Animation);
  def('CSSAnimation', CSSAnimation);
  def('CSSTransition', CSSTransition);
  def('AnimationEffect', AnimationEffect);
  def('KeyframeEffect', KeyframeEffect);
  def('AnimationTimeline', AnimationTimeline);
  def('DocumentTimeline', DocumentTimeline);
})(typeof globalThis !== 'undefined' ? globalThis : this);
)JS";
}

} // namespace Zepra::WebCore
