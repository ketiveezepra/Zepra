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
 * Not done: DOMQuad, and DOMRect.fromRect (DOMRect itself is native).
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
  // Geometry Interfaces §6.3 rotateAxisAngle: about the axis (x, y, z)
  var axisRotation = function (x, y, z, degrees) {
    var len = Math.sqrt(x * x + y * y + z * z);
    if (!len) return identity();
    x /= len; y /= len; z /= len;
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

} // namespace Zepra::WebCore
