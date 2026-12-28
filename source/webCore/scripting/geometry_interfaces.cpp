// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file geometry_interfaces.cpp
 * @brief DOMPoint and DOMMatrix (Geometry Interfaces Module Level 1 §2, §6),
 *        written in script.
 *
 * A matrix is its sixteen numbers m11..m44 in the order the spec lists them
 * (column by column: m41, m42, m43 are the translation). a..f are the 2D
 * names of m11, m12, m21, m22, m41, m42. The methods that return a new matrix
 * live on DOMMatrixReadOnly; the ...Self methods, the setters and
 * setMatrixValue() on DOMMatrix. A matrix is made from nothing (identity),
 * from 6 or 16 numbers, or from a CSS transform list whose lengths are in px
 * ("matrix(1, 0, 0, 1, 10, 20)", "translate(10px) rotate(45deg)", "none"),
 * which is what getComputedStyle(el).transform gives.
 *
 * is2D is worked out from the numbers (the spec keeps a flag that 3D
 * operations clear even when they change nothing).
 *
 * DOMRect's prototypes and the rectangles of elements are native
 * (dom_bindings.cpp); this gives them their constructors.
 */

#include "scripting/geometry_interfaces.hpp"

namespace Zepra::WebCore {

const char* geometryInterfacesScript() {
    return R"JS(
(function (g) {
  if (typeof g.DOMMatrix === 'function' && typeof g.DOMPoint === 'function') return;
  var def = typeof __zepraDefineGlobal === 'function' ? __zepraDefineGlobal : function (n, v) { g[n] = v; };
  var hidden = function (o, k, v) { Object.defineProperty(o, k, { value: v, writable: true, configurable: true, enumerable: false }); };
  var method = function (C, name, fn) { Object.defineProperty(C.prototype, name, { value: fn, writable: true, configurable: true }); };
  var domError = function (msg, name) {
    if (typeof g.DOMException === 'function') return new g.DOMException(msg, name);
    var e = new Error(msg); e.name = name; return e;
  };
  var num = function (v, fallback) { return v === undefined ? fallback : +v; };

  // ------------------------------------------------------------- DOMPoint
  function DOMPointReadOnly(x, y, z, w) {
    if (!(this instanceof DOMPointReadOnly)) throw new TypeError("Failed to construct 'DOMPointReadOnly': Please use the 'new' operator.");
    hidden(this, '_p', [num(x, 0), num(y, 0), num(z, 0), num(w, 1)]);
  }
  function DOMPoint(x, y, z, w) {
    if (!(this instanceof DOMPoint)) throw new TypeError("Failed to construct 'DOMPoint': Please use the 'new' operator.");
    hidden(this, '_p', [num(x, 0), num(y, 0), num(z, 0), num(w, 1)]);
  }
  DOMPoint.prototype = Object.create(DOMPointReadOnly.prototype);
  Object.defineProperty(DOMPoint.prototype, 'constructor', { value: DOMPoint, writable: true, configurable: true });
  ['x', 'y', 'z', 'w'].forEach(function (k, i) {
    Object.defineProperty(DOMPointReadOnly.prototype, k, { get: function () { return this._p[i]; }, configurable: true, enumerable: true });
    Object.defineProperty(DOMPoint.prototype, k, { get: function () { return this._p[i]; }, set: function (v) { this._p[i] = +v; },
                                                  configurable: true, enumerable: true });
  });
  var pointInit = function (o) { o = o || {}; return [num(o.x, 0), num(o.y, 0), num(o.z, 0), num(o.w, 1)]; };
  DOMPointReadOnly.fromPoint = function (o) { var p = pointInit(o); return new DOMPointReadOnly(p[0], p[1], p[2], p[3]); };
  DOMPoint.fromPoint = function (o) { var p = pointInit(o); return new DOMPoint(p[0], p[1], p[2], p[3]); };
  method(DOMPointReadOnly, 'matrixTransform', function (m) { return matrixFrom(m).transformPoint(this); });
  method(DOMPointReadOnly, 'toJSON', function () { return { x: this.x, y: this.y, z: this.z, w: this.w }; });

  // ------------------------------------------------------------ DOMMatrix
  var NAMES = ['m11', 'm12', 'm13', 'm14', 'm21', 'm22', 'm23', 'm24', 'm31', 'm32', 'm33', 'm34', 'm41', 'm42', 'm43', 'm44'];
  var ALIAS = { a: 0, b: 1, c: 4, d: 5, e: 12, f: 13 };
  var identity = function () { return [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1]; };
  // a * b: the transform that applies b first, then a
  var product = function (a, b) {
    var out = new Array(16);
    for (var c = 0; c < 4; c++) {
      for (var r = 0; r < 4; r++) {
        var s = 0;
        for (var k = 0; k < 4; k++) s += a[k * 4 + r] * b[c * 4 + k];
        out[c * 4 + r] = s;
      }
    }
    return out;
  };
  var from2D = function (v) { return [v[0], v[1], 0, 0, v[2], v[3], 0, 0, 0, 0, 1, 0, v[4], v[5], 0, 1]; };
  var translation = function (x, y, z) { var m = identity(); m[12] = x; m[13] = y; m[14] = z; return m; };
  var scaling = function (x, y, z) { var m = identity(); m[0] = x; m[5] = y; m[10] = z; return m; };
  var RAD = Math.PI / 180;
  // Geometry Interfaces §6.3 rotateAxisAngle: about the axis (x, y, z).
  // Quarter turns are exact, so rotate(90deg) is matrix(0, 1, -1, 0, 0, 0).
  var axisRotation = function (x, y, z, degrees) {
    var len = Math.sqrt(x * x + y * y + z * z);
    if (!len) return identity();
    x /= len; y /= len; z /= len;
    if (Math.abs(x) + Math.abs(y) + Math.abs(z) === 1) {
      var turns = degrees / 90, q = ((turns % 4) + 4) % 4, whole = turns % 1 === 0;
      var c = whole ? [1, 0, -1, 0][q] : Math.cos(degrees * RAD), s = whole ? [0, 1, 0, -1][q] : Math.sin(degrees * RAD);
      if (x + y + z < 0) s = -s;
      var n = s ? -s : 0;
      if (x) return [1, 0, 0, 0, 0, c, s, 0, 0, n, c, 0, 0, 0, 0, 1];
      if (y) return [c, 0, n, 0, 0, 1, 0, 0, s, 0, c, 0, 0, 0, 0, 1];
      return [c, s, 0, 0, n, c, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1];
    }
    var half = degrees * RAD / 2, sc = Math.sin(half) * Math.cos(half), sq = Math.sin(half) * Math.sin(half);
    return [1 - 2 * (y * y + z * z) * sq, 2 * (x * y * sq + z * sc), 2 * (x * z * sq - y * sc), 0,
            2 * (x * y * sq - z * sc), 1 - 2 * (x * x + z * z) * sq, 2 * (y * z * sq + x * sc), 0,
            2 * (x * z * sq + y * sc), 2 * (y * z * sq - x * sc), 1 - 2 * (x * x + y * y) * sq, 0,
            0, 0, 0, 1];
  };
  var skewing = function (xDegrees, yDegrees) {
    var m = identity();
    m[4] = Math.tan(xDegrees * RAD);
    m[1] = Math.tan(yDegrees * RAD);
    return m;
  };
  var inverted = function (m) {
    var inv = new Array(16);
    inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
    inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
    inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
    inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
    inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
    inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
    inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
    inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
    inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
    inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
    inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
    inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
    inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
    inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
    inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
    inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
    var det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
    if (!det || !isFinite(det)) return null;
    for (var i = 0; i < 16; i++) inv[i] /= det;
    return inv;
  };

  // A CSS transform list (lengths in px, angles in deg/rad/grad/turn) as a
  // matrix; SyntaxError for anything else (Geometry Interfaces §6.1 "parse
  // a string into an abstract matrix": relative lengths are not allowed)
  var ANGLE = { deg: 1, grad: 0.9, rad: 180 / Math.PI, turn: 360 };
  var parseList = function (text) {
    var s = String(text).trim();
    if (s === '' || s === 'none') return identity();
    var fail = function () { return domError("Failed to parse '" + text + "'.", 'SyntaxError'); };
    var re = /([a-zA-Z][a-zA-Z0-9]*)\(([^()]*)\)/g, m, last = 0, out = identity();
    var length = function (tok) {
      var x = /^([-+]?(?:\d+\.?\d*|\.\d+)(?:e[-+]?\d+)?)(px)?$/i.exec(tok);
      if (!x || (!x[2] && +x[1] !== 0)) throw fail();
      return +x[1];
    };
    var number = function (tok) {
      var x = /^([-+]?(?:\d+\.?\d*|\.\d+)(?:e[-+]?\d+)?)(%)?$/i.exec(tok);
      if (!x) throw fail();
      return x[2] ? +x[1] / 100 : +x[1];
    };
    var angle = function (tok) {
      var x = /^([-+]?(?:\d+\.?\d*|\.\d+)(?:e[-+]?\d+)?)([a-z]*)$/i.exec(tok);
      if (!x) throw fail();
      var unit = x[2].toLowerCase();
      if (!unit) { if (+x[1] !== 0) throw fail(); return 0; }
      if (!ANGLE[unit]) throw fail();
      return +x[1] * ANGLE[unit];
    };
    while ((m = re.exec(s))) {
      if (s.slice(last, m.index).trim()) throw fail();
      last = re.lastIndex;
      var name = m[1].toLowerCase(), a = m[2].trim() === '' ? [] : m[2].split(',').map(function (x) { return x.trim(); });
      var n = a.length, f = null;
      if (name === 'matrix' && n === 6) f = from2D(a.map(number));
      else if (name === 'matrix3d' && n === 16) f = a.map(number);
      else if (name === 'translate' && (n === 1 || n === 2)) f = translation(length(a[0]), n === 2 ? length(a[1]) : 0, 0);
      else if (name === 'translatex' && n === 1) f = translation(length(a[0]), 0, 0);
      else if (name === 'translatey' && n === 1) f = translation(0, length(a[0]), 0);
      else if (name === 'translatez' && n === 1) f = translation(0, 0, length(a[0]));
      else if (name === 'translate3d' && n === 3) f = translation(length(a[0]), length(a[1]), length(a[2]));
      else if (name === 'scale' && (n === 1 || n === 2)) f = scaling(number(a[0]), number(a[n - 1]), 1);
      else if (name === 'scalex' && n === 1) f = scaling(number(a[0]), 1, 1);
      else if (name === 'scaley' && n === 1) f = scaling(1, number(a[0]), 1);
      else if (name === 'scalez' && n === 1) f = scaling(1, 1, number(a[0]));
      else if (name === 'scale3d' && n === 3) f = scaling(number(a[0]), number(a[1]), number(a[2]));
      else if ((name === 'rotate' || name === 'rotatez') && n === 1) f = axisRotation(0, 0, 1, angle(a[0]));
      else if (name === 'rotatex' && n === 1) f = axisRotation(1, 0, 0, angle(a[0]));
      else if (name === 'rotatey' && n === 1) f = axisRotation(0, 1, 0, angle(a[0]));
      else if (name === 'rotate3d' && n === 4) f = axisRotation(number(a[0]), number(a[1]), number(a[2]), angle(a[3]));
      else if (name === 'skew' && (n === 1 || n === 2)) f = skewing(angle(a[0]), n === 2 ? angle(a[1]) : 0);
      else if (name === 'skewx' && n === 1) f = skewing(angle(a[0]), 0);
      else if (name === 'skewy' && n === 1) f = skewing(0, angle(a[0]));
      else if (name === 'perspective' && n === 1) {
        f = identity();
        if (a[0].toLowerCase() !== 'none') { var d = length(a[0]); if (d > 0) f[11] = -1 / d; }
      } else throw fail();
      out = product(out, f);
    }
    if (last === 0 || s.slice(last).trim()) throw fail();
    return out;
  };
  var listOf = function (init, what) {
    if (init === undefined) return identity();
    if (typeof init === 'string') return parseList(init);
    if (init !== null && typeof init === 'object' && typeof init.length === 'number') {
      var v = Array.prototype.map.call(init, Number);
      if (v.length === 6) return from2D(v);
      if (v.length === 16) return v;
      throw new TypeError("Failed to construct '" + what + "': The sequence must contain 6 elements for a 2D matrix or 16 elements for a 3D matrix.");
    }
    throw new TypeError("Failed to construct '" + what + "': The provided value is not a string or a sequence of numbers.");
  };

  function DOMMatrixReadOnly(init) {
    if (!(this instanceof DOMMatrixReadOnly)) throw new TypeError("Failed to construct 'DOMMatrixReadOnly': Please use the 'new' operator.");
    hidden(this, '_m', listOf(init, 'DOMMatrixReadOnly'));
  }
  function DOMMatrix(init) {
    if (!(this instanceof DOMMatrix)) throw new TypeError("Failed to construct 'DOMMatrix': Please use the 'new' operator.");
    hidden(this, '_m', listOf(init, 'DOMMatrix'));
  }
  DOMMatrix.prototype = Object.create(DOMMatrixReadOnly.prototype);
  Object.defineProperty(DOMMatrix.prototype, 'constructor', { value: DOMMatrix, writable: true, configurable: true });
  var wrap = function (m) { var out = new DOMMatrix(); out._m = m; return out; };
  // A DOMMatrix, a DOMMatrixReadOnly or a DOMMatrixInit dictionary
  var matrixFrom = function (o) {
    if (o instanceof DOMMatrixReadOnly) return o;
    if (o === undefined || o === null) return wrap(identity());
    if (typeof o !== 'object') throw new TypeError('The provided value is not of type DOMMatrixInit.');
    var m = identity();
    for (var k in ALIAS) if (o[k] !== undefined) m[ALIAS[k]] = +o[k];
    for (var i = 0; i < 16; i++) if (o[NAMES[i]] !== undefined) m[i] = +o[NAMES[i]];
    return wrap(m);
  };
  var define = function (name, index) {
    Object.defineProperty(DOMMatrixReadOnly.prototype, name, { get: function () { return this._m[index]; }, configurable: true, enumerable: true });
    Object.defineProperty(DOMMatrix.prototype, name, { get: function () { return this._m[index]; }, set: function (v) { this._m[index] = +v; },
                                                       configurable: true, enumerable: true });
  };
  NAMES.forEach(define);
  for (var alias in ALIAS) define(alias, ALIAS[alias]);
  Object.defineProperty(DOMMatrixReadOnly.prototype, 'is2D', { configurable: true, enumerable: true, get: function () {
    var m = this._m;
    return m[2] === 0 && m[3] === 0 && m[6] === 0 && m[7] === 0 && m[8] === 0 && m[9] === 0 && m[10] === 1 && m[11] === 0 &&
           m[14] === 0 && m[15] === 1;
  } });
  Object.defineProperty(DOMMatrixReadOnly.prototype, 'isIdentity', { configurable: true, enumerable: true, get: function () {
    var m = this._m, id = identity();
    for (var i = 0; i < 16; i++) if (m[i] !== id[i]) return false;
    return true;
  } });
  [DOMMatrixReadOnly, DOMMatrix].forEach(function (C) {
    C.fromMatrix = function (o) { var out = new C(); out._m = matrixFrom(o)._m.slice(); return out; };
    C.fromFloat32Array = C.fromFloat64Array = function (a) { return new C(a); };
  });

  // In place (DOMMatrix); each read-only method is the same on a copy
  var self = {
    multiplySelf: function (o) { this._m = product(this._m, matrixFrom(o)._m); return this; },
    preMultiplySelf: function (o) { this._m = product(matrixFrom(o)._m, this._m); return this; },
    translateSelf: function (x, y, z) { this._m = product(this._m, translation(num(x, 0), num(y, 0), num(z, 0))); return this; },
    scaleSelf: function (sx, sy, sz, ox, oy, oz) {
      sx = num(sx, 1); sy = num(sy, sx); sz = num(sz, 1); ox = num(ox, 0); oy = num(oy, 0); oz = num(oz, 0);
      var m = product(this._m, translation(ox, oy, oz));
      m = product(m, scaling(sx, sy, sz));
      this._m = product(m, translation(-ox, -oy, -oz));
      return this;
    },
    scale3dSelf: function (s, ox, oy, oz) { s = num(s, 1); return self.scaleSelf.call(this, s, s, s, ox, oy, oz); },
    rotateSelf: function (rx, ry, rz) {
      if (ry === undefined && rz === undefined) { rz = num(rx, 0); rx = 0; ry = 0; }
      else { rx = num(rx, 0); ry = num(ry, 0); rz = num(rz, 0); }
      var m = this._m;
      if (rz) m = product(m, axisRotation(0, 0, 1, rz));
      if (ry) m = product(m, axisRotation(0, 1, 0, ry));
      if (rx) m = product(m, axisRotation(1, 0, 0, rx));
      this._m = m;
      return this;
    },
    rotateFromVectorSelf: function (x, y) {
      x = num(x, 0); y = num(y, 0);
      var degrees = x === 0 && y === 0 ? 0 : Math.atan2(y, x) / RAD;
      this._m = product(this._m, axisRotation(0, 0, 1, degrees));
      return this;
    },
    rotateAxisAngleSelf: function (x, y, z, angle) {
      this._m = product(this._m, axisRotation(num(x, 0), num(y, 0), num(z, 0), num(angle, 0)));
      return this;
    },
    skewXSelf: function (sx) { this._m = product(this._m, skewing(num(sx, 0), 0)); return this; },
    skewYSelf: function (sy) { this._m = product(this._m, skewing(0, num(sy, 0))); return this; },
    invertSelf: function () {
      var inv = inverted(this._m);
      if (!inv) { inv = []; for (var i = 0; i < 16; i++) inv.push(NaN); }
      this._m = inv;
      return this;
    },
    setMatrixValue: function (text) { this._m = parseList(text); return this; }
  };
  var copyOf = function (m) { return wrap(m._m.slice()); };
  for (var name in self) {
    method(DOMMatrix, name, self[name]);
    if (name === 'setMatrixValue') continue;
    (function (selfName, readName) {
      method(DOMMatrixReadOnly, readName, function () { return self[selfName].apply(copyOf(this), arguments); });
    })(name, name === 'invertSelf' ? 'inverse' : name.replace(/Self$/, ''));
  }
  method(DOMMatrixReadOnly, 'scaleNonUniform', function (sx, sy) { return self.scaleSelf.call(copyOf(this), num(sx, 1), num(sy, 1), 1, 0, 0, 0); });
  method(DOMMatrixReadOnly, 'flipX', function () { return wrap(product(this._m, scaling(-1, 1, 1))); });
  method(DOMMatrixReadOnly, 'flipY', function () { return wrap(product(this._m, scaling(1, -1, 1))); });
  method(DOMMatrixReadOnly, 'transformPoint', function (p) {
    var v = p instanceof DOMPointReadOnly ? p._p : pointInit(p), m = this._m, out = [0, 0, 0, 0];
    for (var r = 0; r < 4; r++) out[r] = m[r] * v[0] + m[4 + r] * v[1] + m[8 + r] * v[2] + m[12 + r] * v[3];
    return new DOMPoint(out[0], out[1], out[2], out[3]);
  });
  method(DOMMatrixReadOnly, 'toFloat32Array', function () { return new Float32Array(this._m); });
  method(DOMMatrixReadOnly, 'toFloat64Array', function () { return new Float64Array(this._m); });
  method(DOMMatrixReadOnly, 'toJSON', function () {
    var out = {};
    for (var k in ALIAS) out[k] = this._m[ALIAS[k]];
    for (var i = 0; i < 16; i++) out[NAMES[i]] = this._m[i];
    out.is2D = this.is2D; out.isIdentity = this.isIdentity;
    return out;
  });
  method(DOMMatrixReadOnly, 'toString', function () {
    var m = this._m;
    for (var i = 0; i < 16; i++) if (!isFinite(m[i])) throw domError('The matrix has non-finite values.', 'InvalidStateError');
    if (this.is2D) return 'matrix(' + [m[0], m[1], m[4], m[5], m[12], m[13]].join(', ') + ')';
    return 'matrix3d(' + m.join(', ') + ')';
  });

  // ------------------------------------------------------------- DOMRect
  // x, y, width and height are the object's; the edges follow from them
  var rectClass = function (name, proto) {
    var C = { DOMRect: function DOMRect(x, y, width, height) { return build(this, DOMRect, [x, y, width, height]); },
              DOMRectReadOnly: function DOMRectReadOnly(x, y, width, height) { return build(this, DOMRectReadOnly, [x, y, width, height]); } }[name];
    var build = function (self, C, v) {
      if (!(self instanceof C)) throw new TypeError("Failed to construct '" + name + "': Please use the 'new' operator.");
      self.x = num(v[0], 0); self.y = num(v[1], 0); self.width = num(v[2], 0); self.height = num(v[3], 0);
      return self;
    };
    C.prototype = proto;
    Object.defineProperty(proto, 'constructor', { value: C, writable: true, configurable: true });
    hidden(C, 'fromRect', function fromRect(o) { o = o || {}; return new C(o.x, o.y, o.width, o.height); });
    def(name, C);
    return C;
  };
  var Rect = g.DOMRect;
  if (typeof g.DOMRect === 'function' && typeof g.DOMRectReadOnly === 'function') {
    var rectProto = g.DOMRect.prototype, readOnlyProto = g.DOMRectReadOnly.prototype;
    var ReadOnly = rectClass('DOMRectReadOnly', readOnlyProto);
    Rect = rectClass('DOMRect', rectProto);
    Object.setPrototypeOf(Rect, ReadOnly);
  }

  // ------------------------------------------------------------- DOMQuad
  function DOMQuad(p1, p2, p3, p4) {
    if (!(this instanceof DOMQuad)) throw new TypeError("Failed to construct 'DOMQuad': Please use the 'new' operator.");
    var self = this;
    [p1, p2, p3, p4].forEach(function (p, i) {
      Object.defineProperty(self, 'p' + (i + 1), { value: DOMPoint.fromPoint(p), enumerable: true, configurable: true });
    });
  }
  DOMQuad.fromRect = function (o) {
    o = o || {};
    var x = num(o.x, 0), y = num(o.y, 0), w = num(o.width, 0), h = num(o.height, 0);
    return new DOMQuad({ x: x, y: y }, { x: x + w, y: y }, { x: x + w, y: y + h }, { x: x, y: y + h });
  };
  DOMQuad.fromQuad = function (o) { o = o || {}; return new DOMQuad(o.p1, o.p2, o.p3, o.p4); };
  method(DOMQuad, 'getBounds', function () {
    var xs = [this.p1.x, this.p2.x, this.p3.x, this.p4.x], ys = [this.p1.y, this.p2.y, this.p3.y, this.p4.y];
    var x = Math.min.apply(null, xs), y = Math.min.apply(null, ys);
    return new Rect(x, y, Math.max.apply(null, xs) - x, Math.max.apply(null, ys) - y);
  });
  method(DOMQuad, 'toJSON', function () { return { p1: this.p1, p2: this.p2, p3: this.p3, p4: this.p4 }; });

  def('DOMQuad', DOMQuad);
  def('DOMPointReadOnly', DOMPointReadOnly);
  def('DOMPoint', DOMPoint);
  def('DOMMatrixReadOnly', DOMMatrixReadOnly);
  def('DOMMatrix', DOMMatrix);
  // The legacy names of DOMMatrix (Geometry Interfaces §6, [LegacyWindowAlias])
  if (typeof g.WebKitCSSMatrix === 'undefined') def('WebKitCSSMatrix', DOMMatrix);
  if (typeof g.SVGMatrix === 'undefined') def('SVGMatrix', DOMMatrix);
})(typeof globalThis !== 'undefined' ? globalThis : this);
)JS";
}

const char* svgInterfacesScript() {
    return R"JS(
(function (g) {
  if (typeof g.SVGElement !== 'function' || typeof g.DOMMatrix !== 'function' || typeof g.SVGTransform === 'function') return;
  // (kept: a page may replace the globals)
  var DOMMatrix = g.DOMMatrix, DOMPoint = g.DOMPoint, DOMPointReadOnly = g.DOMPointReadOnly, DOMRect = g.DOMRect;
  var def = typeof __zepraDefineGlobal === 'function' ? __zepraDefineGlobal : function (n, v) { g[n] = v; };
  var hidden = function (o, k, v) { Object.defineProperty(o, k, { value: v, writable: true, configurable: true, enumerable: false }); };
  var method = function (C, name, fn) { Object.defineProperty(C.prototype, name, { value: fn, writable: true, configurable: true }); };
  var getter = function (C, name, get, set) { Object.defineProperty(C.prototype, name, { get: get, set: set, configurable: true, enumerable: true }); };
  var NUMBER = /[-+]?(?:\d+\.?\d*|\.\d+)(?:e[-+]?\d+)?/gi;
  var numbers = function (s) { return (String(s).match(NUMBER) || []).map(Number); };
  var indexError = function () {
    var m = 'The index provided is greater than the maximum bound.';
    return typeof g.DOMException === 'function' ? new g.DOMException(m, 'IndexSizeError') : new Error(m);
  };
  // An interface pages can name but not construct
  var secret = {};
  var illegal = function (key) { if (key !== secret) throw new TypeError('Illegal constructor'); };

  // -------------------------------------------------------- SVGTransform
  var TYPES = { matrix: 1, translate: 2, scale: 3, rotate: 4, skewx: 5, skewy: 6 };
  var WRITTEN = ['', 'matrix', 'translate', 'scale', 'rotate', 'skewX', 'skewY'];
  function SVGTransform(key, type, values) { illegal(key); hidden(this, '_t', type); hidden(this, '_v', values); hidden(this, '_l', null); }
  var changed = function (t, type, values) { t._t = type; t._v = values; if (t._l) t._l._write(); };
  getter(SVGTransform, 'type', function () { return this._t; });
  getter(SVGTransform, 'angle', function () { return this._t >= 4 ? this._v[0] : 0; });
  getter(SVGTransform, 'matrix', function () {
    var v = this._v, m = new DOMMatrix();
    switch (this._t) {
      case 1: return new DOMMatrix(v);
      case 2: return m.translateSelf(v[0], v.length > 1 ? v[1] : 0);
      case 3: return m.scaleSelf(v[0], v.length > 1 ? v[1] : v[0]);
      case 4: return v.length > 2 ? m.translateSelf(v[1], v[2]).rotateSelf(v[0]).translateSelf(-v[1], -v[2]) : m.rotateSelf(v[0]);
      case 5: return m.skewXSelf(v[0]);
      default: return m.skewYSelf(v[0]);
    }
  });
  var six = function (m) { m = m || {}; return m.a === undefined ? [1, 0, 0, 1, 0, 0] : [+m.a, +m.b, +m.c, +m.d, +m.e, +m.f]; };
  method(SVGTransform, 'setMatrix', function (m) { changed(this, 1, six(m)); });
  method(SVGTransform, 'setTranslate', function (x, y) { changed(this, 2, [+x, +y]); });
  method(SVGTransform, 'setScale', function (x, y) { changed(this, 3, [+x, +y]); });
  method(SVGTransform, 'setRotate', function (a, x, y) { changed(this, 4, +x || +y ? [+a, +x, +y] : [+a]); });
  method(SVGTransform, 'setSkewX', function (a) { changed(this, 5, [+a]); });
  method(SVGTransform, 'setSkewY', function (a) { changed(this, 6, [+a]); });
  WRITTEN.forEach(function (n, i) {
    var name = 'SVG_TRANSFORM_' + (i ? n.toUpperCase() : 'UNKNOWN');
    Object.defineProperty(SVGTransform, name, { value: i, enumerable: true });
    Object.defineProperty(SVGTransform.prototype, name, { value: i, enumerable: true });
  });

  // ---------------------------------------------- lists over an attribute
  // The items are read again when the attribute has changed since; a change
  // to the list (or to an item in it) writes the attribute
  var listClass = function (name, parse, write, adopt) {
    var C = { SVGTransformList: function SVGTransformList(k, e, a) { init(this, k, e, a); },
              SVGPointList: function SVGPointList(k, e, a) { init(this, k, e, a); } }[name];
    var init = function (self, key, element, attribute) {
      illegal(key);
      hidden(self, '_e', element); hidden(self, '_a', attribute); hidden(self, '_s', null); hidden(self, '_i', []);
    };
    // list[0]: accessors on the prototype, as many as the longest list so far
    // needed (up to a bound; getItem reads the rest)
    var indexes = 0;
    var index = function (n) {
      for (n = Math.min(n, 1024); indexes < n; indexes++) (function (i) {
        Object.defineProperty(C.prototype, i, { get: function () { return sync(this)[i]; }, set: function (v) { this.replaceItem(v, i); }, configurable: true });
      })(indexes);
    };
    var sync = function (list) {
      var text = list._e.getAttribute(list._a) || '';
      if (text === list._s) return list._i;
      list._i.forEach(function (item) { if (item._l === list) item._l = null; });
      list._s = text;
      list._i = parse(text);
      index(list._i.length);
      list._i.forEach(function (item) { if ('_l' in item) item._l = list; });
      return list._i;
    };
    hidden(C.prototype, '_write', function () { index(this._i.length); this._s = write(this._i); this._e.setAttribute(this._a, this._s); });
    var at = function (list, i) { var items = sync(list); if (!(i >= 0 && i < items.length)) throw indexError(); return items; };
    var take = function (list, item) { item = adopt(item); if ('_l' in item) item._l = list; return item; };
    getter(C, 'numberOfItems', function () { return sync(this).length; });
    getter(C, 'length', function () { return sync(this).length; });
    method(C, 'getItem', function (i) { return at(this, i)[i]; });
    method(C, 'clear', function () { sync(this); this._i = []; this._write(); });
    method(C, 'initialize', function (item) { sync(this); this._i = [take(this, item)]; this._write(); return this._i[0]; });
    method(C, 'appendItem', function (item) { sync(this); item = take(this, item); this._i.push(item); this._write(); return item; });
    method(C, 'insertItemBefore', function (item, i) { sync(this); item = take(this, item); this._i.splice(i, 0, item); this._write(); return item; });
    method(C, 'replaceItem', function (item, i) { at(this, i); item = take(this, item); this._i[i] = item; this._write(); return item; });
    method(C, 'removeItem', function (i) { var out = at(this, i).splice(i, 1)[0]; if ('_l' in out) out._l = null; this._write(); return out; });
    Object.defineProperty(C.prototype, Symbol.iterator, { value: function () { return sync(this).slice()[Symbol.iterator](); }, writable: true, configurable: true });
    def(name, C);
    return C;
  };
  var parseTransforms = function (text) {
    var out = [], re = /([a-z]+)\s*\(([^)]*)\)/gi, m;
    while ((m = re.exec(text))) {
      var type = TYPES[m[1].toLowerCase()], v = numbers(m[2]);
      if (!type || !v.length || (type === 1 && v.length !== 6)) return [];
      out.push(new SVGTransform(secret, type, v));
    }
    return out;
  };
  var writeTransforms = function (items) {
    return items.map(function (t) { return WRITTEN[t._t] + '(' + t._v.join(' ') + ')'; }).join(' ');
  };
  var SVGTransformList = listClass('SVGTransformList', parseTransforms, writeTransforms, function (t) {
    if (!(t instanceof SVGTransform)) throw new TypeError("parameter 1 is not of type 'SVGTransform'.");
    return t;
  });
  method(SVGTransformList, 'createSVGTransformFromMatrix', function (m) { return new SVGTransform(secret, 1, six(m)); });
  method(SVGTransformList, 'consolidate', function () {
    var n = this.numberOfItems;
    if (!n) return null;
    if (n > 1) {
      var m = this.getItem(0).matrix;
      for (var i = 1; i < n; i++) m = m.multiply(this.getItem(i).matrix);
      this.initialize(new SVGTransform(secret, 1, six(m)));
    }
    return this.getItem(0);
  });
  // A point of a list: setting its x or y writes the attribute
  var listPoint = function (x, y) {
    var p = new DOMPoint(x, y);
    hidden(p, '_l', null);
    ['x', 'y'].forEach(function (key) {
      var own = Object.getOwnPropertyDescriptor(DOMPoint.prototype, key) || Object.getOwnPropertyDescriptor(DOMPointReadOnly.prototype, key);
      if (!own || !own.set) return;
      Object.defineProperty(p, key, { configurable: true, enumerable: true, get: function () { return own.get.call(p); },
        set: function (v) { own.set.call(p, v); if (p._l) p._l._write(); } });
    });
    return p;
  };
  var SVGPointList = listClass('SVGPointList', function (text) {
    var v = numbers(text), out = [];
    for (var i = 0; i + 1 < v.length; i += 2) out.push(listPoint(v[i], v[i + 1]));
    return out;
  }, function (items) { return items.map(function (p) { return p.x + ',' + p.y; }).join(' '); }, function (p) { return listPoint(p.x, p.y); });

  // ----------------------------------------------------------- SVGLength
  var UNITS = ['', '', '%', 'em', 'ex', 'px', 'cm', 'mm', 'in', 'pt', 'pc'];
  var PX = { '': 1, px: 1, cm: 96 / 2.54, mm: 96 / 25.4, 'in': 96, pt: 96 / 72, pc: 16 };
  function SVGLength(key, element, attribute, axis, initial) {
    illegal(key);
    hidden(this, '_e', element); hidden(this, '_a', attribute); hidden(this, '_x', axis); hidden(this, '_d', initial);
  }
  var read = function (l) {
    var text = l._e ? l._e.getAttribute(l._a) : l._d, m = /^\s*([-+]?(?:\d+\.?\d*|\.\d+)(?:e[-+]?\d+)?)\s*([a-z%]*)\s*$/i.exec(text || '');
    if (!m) m = /^([-+\d.]+)(.*)$/.exec(l._d) || ['', 0, ''];
    return [+m[1], m[2].toLowerCase()];
  };
  var reference = function (l) {
    var root = l._e && (l._e.ownerSVGElement || l._e), box = root && root.viewBox && root.viewBox.baseVal;
    var w = box && box.width, h = box && box.height;
    if (!w || !h || root === l._e) { w = root ? root.clientWidth : 0; h = root ? root.clientHeight : 0; }
    return l._x === 'x' ? w : l._x === 'y' ? h : Math.sqrt((w * w + h * h) / 2);
  };
  var unitSize = function (l, unit) {
    if (unit === '%') return reference(l) / 100;
    if (unit === 'em' || unit === 'ex') return (l._e && parseFloat(getComputedStyle(l._e).fontSize) || 16) * (unit === 'em' ? 1 : 0.5);
    return PX[unit] || 1;
  };
  var store = function (l, text) { if (l._e) l._e.setAttribute(l._a, text); else l._d = text; };
  getter(SVGLength, 'unitType', function () { var i = UNITS.lastIndexOf(read(this)[1]); return i < 0 ? 0 : i; });
  getter(SVGLength, 'value', function () { var v = read(this); return v[0] * unitSize(this, v[1]); },
         function (v) { var unit = read(this)[1]; store(this, +v / (unitSize(this, unit) || 1) + unit); });
  getter(SVGLength, 'valueInSpecifiedUnits', function () { return read(this)[0]; }, function (v) { store(this, +v + read(this)[1]); });
  getter(SVGLength, 'valueAsString', function () { return read(this).join(''); }, function (v) { store(this, String(v)); });
  method(SVGLength, 'newValueSpecifiedUnits', function (type, v) { store(this, +v + (UNITS[type] || '')); });
  method(SVGLength, 'convertToSpecifiedUnits', function (type) {
    var v = this.value, unit = UNITS[type] || '';
    store(this, v / (unitSize(this, unit) || 1) + unit);
  });
  ['UNKNOWN', 'NUMBER', 'PERCENTAGE', 'EMS', 'EXS', 'PX', 'CM', 'MM', 'IN', 'PT', 'PC'].forEach(function (n, i) {
    Object.defineProperty(SVGLength, 'SVG_LENGTHTYPE_' + n, { value: i, enumerable: true });
    Object.defineProperty(SVGLength.prototype, 'SVG_LENGTHTYPE_' + n, { value: i, enumerable: true });
  });

  // ---------------------------------------------------- the animated pair
  // (there is no SMIL here: animVal is what baseVal is)
  var animated = function (name) {
    var C = { SVGAnimatedTransformList: function SVGAnimatedTransformList(k, v) { illegal(k); hidden(this, '_b', v); },
              SVGAnimatedLength: function SVGAnimatedLength(k, v) { illegal(k); hidden(this, '_b', v); },
              SVGAnimatedRect: function SVGAnimatedRect(k, v) { illegal(k); hidden(this, '_b', v); } }[name];
    // (a list looks at its attribute first, for its indexes)
    getter(C, 'baseVal', function () { return this._b.length, this._b; });
    getter(C, 'animVal', function () { return this._b.length, this._b; });
    def(name, C);
    return C;
  };
  var AnimatedList = animated('SVGAnimatedTransformList'), AnimatedLength = animated('SVGAnimatedLength'), AnimatedRect = animated('SVGAnimatedRect');
  // The same object each time it is read, as long as its element lives
  var kept = new WeakMap();
  var once = function (element, name, make) {
    var all = kept.get(element);
    if (!all) kept.set(element, all = {});
    return all[name] || (all[name] = make());
  };
  getter(g.SVGGraphicsElement, 'transform', function () {
    var e = this;
    return once(e, 'transform', function () { return new AnimatedList(secret, new SVGTransformList(secret, e, 'transform')); });
  });
  var LENGTHS = {
    SVGCircleElement: { cx: 'x', cy: 'y', r: 'd' }, SVGEllipseElement: { cx: 'x', cy: 'y', rx: 'x', ry: 'y' },
    SVGRectElement: { x: 'x', y: 'y', width: 'x', height: 'y', rx: 'x', ry: 'y' }, SVGLineElement: { x1: 'x', y1: 'y', x2: 'x', y2: 'y' },
    SVGSVGElement: { x: 'x', y: 'y', width: 'x', height: 'y' }, SVGUseElement: { x: 'x', y: 'y', width: 'x', height: 'y' },
    SVGImageElement: { x: 'x', y: 'y', width: 'x', height: 'y' }, SVGForeignObjectElement: { x: 'x', y: 'y', width: 'x', height: 'y' }
  };
  Object.keys(LENGTHS).forEach(function (name) {
    var C = g[name];
    if (typeof C !== 'function') return;
    Object.keys(LENGTHS[name]).forEach(function (key) {
      var initial = name === 'SVGSVGElement' && (key === 'width' || key === 'height') ? '100%' : '0';
      getter(C, key, function () {
        var e = this;
        return once(e, key, function () { return new AnimatedLength(secret, new SVGLength(secret, e, key, LENGTHS[name][key], initial)); });
      });
    });
  });
  // viewBox: a rectangle whose numbers are the attribute's
  var viewBox = function () {
    var e = this;
    return once(e, 'viewBox', function () {
      var rect = Object.create(DOMRect.prototype);
      ['x', 'y', 'width', 'height'].forEach(function (key, i) {
        Object.defineProperty(rect, key, { enumerable: true, configurable: true,
          get: function () { return numbers(e.getAttribute('viewBox') || '')[i] || 0; },
          set: function (v) { var n = numbers(e.getAttribute('viewBox') || ''); while (n.length < 4) n.push(0); n[i] = +v; e.setAttribute('viewBox', n.join(' ')); } });
      });
      return new AnimatedRect(secret, rect);
    });
  };
  ['SVGSVGElement', 'SVGSymbolElement', 'SVGPatternElement', 'SVGMarkerElement'].forEach(function (n) { if (typeof g[n] === 'function') getter(g[n], 'viewBox', viewBox); });
  ['SVGPolylineElement', 'SVGPolygonElement'].forEach(function (n) {
    getter(g[n], 'points', function () { var e = this; var l = once(e, 'points', function () { return new SVGPointList(secret, e, 'points'); }); l.length; return l; });
    getter(g[n], 'animatedPoints', function () { return this.points; });
  });

  // ------------------------------------------------------- <svg> factories
  var S = g.SVGSVGElement;
  method(S, 'createSVGPoint', function () { return new DOMPoint(); });
  method(S, 'createSVGMatrix', function () { return new DOMMatrix(); });
  method(S, 'createSVGRect', function () { return new DOMRect(); });
  method(S, 'createSVGLength', function () { return new SVGLength(secret, null, '', 'x', '0'); });
  method(S, 'createSVGNumber', function () { return { value: 0 }; });
  method(S, 'createSVGTransform', function () { return new SVGTransform(secret, 1, [1, 0, 0, 1, 0, 0]); });
  method(S, 'createSVGTransformFromMatrix', function (m) { return new SVGTransform(secret, 1, six(m)); });
  method(S, 'getElementById', function (id) {
    var all = this.querySelectorAll('[id]');
    for (var i = 0; i < all.length; i++) if (all[i].id === String(id)) return all[i];
    return null;
  });
  def('SVGTransform', SVGTransform);
  def('SVGLength', SVGLength);
  if (typeof g.SVGPoint === 'undefined') def('SVGPoint', g.DOMPoint);
  if (typeof g.SVGRect === 'undefined') def('SVGRect', g.DOMRect);
})(typeof globalThis !== 'undefined' ? globalThis : this);
)JS";
}

} // namespace Zepra::WebCore
