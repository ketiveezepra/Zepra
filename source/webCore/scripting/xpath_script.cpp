// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file xpath_script.cpp
 * @brief XPath 1.0 over the DOM: XPathEvaluator, XPathExpression, XPathResult
 *        and document.evaluate() (DOM Level 3 XPath)
 *
 * An expression is parsed once into nested closures; each takes a context
 * { node, position, size } and gives a string, number, boolean or array of
 * nodes. Node arrays are kept in document order. Attribute nodes are the
 * element's Attr objects. In an HTML document element names match in any
 * letter case. Not done: the namespace axis, variables, id() over DTDs.
 */

#include "scripting/window_interfaces_script.hpp"

namespace Zepra::WebCore {

const char* xpathScript() {
    return R"JS(
(function () {
  'use strict';
  if (typeof XPathEvaluator !== 'undefined') return;
  var def = __zepraDefineGlobal;
  // The browser's own from here on: Prototype.js and MooTools replace
  // Array.from with one that cannot read a Set
  var listOf = Array.from.bind(Array);

  var syntaxError = function (text) {
    throw new DOMException("Failed to execute 'evaluate' on 'Document': The string '" + text + "' is not a valid XPath expression.", 'SyntaxError');
  };

  // ---- Tokens ----
  var tokenRe = /\s*(?:(\d+(?:\.\d*)?|\.\d+)|"([^"]*)"|'([^']*)'|(::|\/\/|\.\.|<=|>=|!=|[\/()\[\].@,|+\-=<>*$])|([A-Za-z_\u0080-\uffff][\w.\-\u0080-\uffff]*(?::(?!:)(?:\*|[A-Za-z_\u0080-\uffff][\w.\-\u0080-\uffff]*))?))/y;
  var tokenize = function (text) {
    var out = [], at = 0, end = text.replace(/\s+$/, '').length;
    while (at < end) {
      tokenRe.lastIndex = at;
      var m = tokenRe.exec(text);
      if (!m) syntaxError(text);
      at = tokenRe.lastIndex;
      if (m[1] !== undefined) out.push({ t: 'number', v: Number(m[1]) });
      else if (m[2] !== undefined || m[3] !== undefined) out.push({ t: 'string', v: m[2] !== undefined ? m[2] : m[3] });
      else if (m[4] !== undefined) out.push({ t: m[4], v: m[4] });
      else out.push({ t: 'name', v: m[5] });
      // After an operand, * and the names and/or/div/mod are operators (§3.7)
      var token = out[out.length - 1], before = out[out.length - 2];
      var operand = before && !before.operator && ['@', '::', '(', '[', ',', '/', '//', '|', '+', '-', '=', '!=', '<', '<=', '>', '>='].indexOf(before.t) < 0;
      if (operand && (token.t === '*' || (token.t === 'name' && /^(and|or|div|mod)$/.test(token.v)))) {
        token.operator = true;
        token.t = token.v;
      }
    }
    return out;
  };

  // ---- Values ----
  var stringValue = function (node) { return node.nodeType === 2 ? String(node.value) : (node.textContent !== null ? node.textContent : (node.documentElement ? node.documentElement.textContent : '')); };
  var str = function (v) {
    if (Array.isArray(v)) return v.length ? stringValue(v[0]) : '';
    if (typeof v === 'number') return Object.is(v, -0) ? '0' : String(v);
    return String(v);
  };
  var num = function (v) {
    if (typeof v === 'number') return v;
    if (typeof v === 'boolean') return v ? 1 : 0;
    var s = str(v).trim();
    return /^-?(\d+(\.\d*)?|\.\d+)$/.test(s) ? Number(s) : NaN;
  };
  var bool = function (v) { return Array.isArray(v) ? v.length > 0 : typeof v === 'number' ? v !== 0 && v === v : !!v; };
  var parentOf = function (n) { return n.nodeType === 2 ? n.ownerElement : n.parentNode; };
  var attributesOf = function (n) { return n.nodeType === 1 ? Array.prototype.slice.call(n.attributes) : []; };
  var childrenOf = function (n) { return n.nodeType === 2 ? [] : Array.prototype.slice.call(n.childNodes || []); };
  // Many nodes: met in one walk over their tree, null when they are not all in it
  var orderedByWalk = function (nodes) {
    var wanted = new Set(), attributes = new Map(), out = [], root = nodes[0];
    nodes.forEach(function (n) {
      if (n.nodeType !== 2) wanted.add(n);
      else if (attributes.has(n.ownerElement)) attributes.get(n.ownerElement).push(n);
      else attributes.set(n.ownerElement, [n]);
    });
    for (var p = root; p; p = parentOf(p)) root = p;
    for (var n = root; n;) {
      if (wanted.has(n)) out.push(n);
      if (attributes.size && attributes.has(n)) attributes.get(n).forEach(function (a) { out.push(a); });
      var next = n.firstChild;
      while (!next && n !== root) { next = n.nextSibling; if (!next) n = n.parentNode; }
      n = next;
    }
    return out.length === nodes.length ? out : null;
  };
  var ordered = function (nodes) {
    var unique = listOf(new Set(nodes));
    if (unique.length < 2) return unique;
    var walked = unique.length > 64 ? orderedByWalk(unique) : null;
    if (walked) return walked;
    return unique.sort(function (a, b) {
      var x = a.nodeType === 2 ? a.ownerElement : a, y = b.nodeType === 2 ? b.ownerElement : b;
      if (x === y) {
        if (a === x) return -1;
        if (b === y) return 1;
        var all = attributesOf(x);
        return all.indexOf(a) - all.indexOf(b);
      }
      return x.compareDocumentPosition(y) & 4 ? -1 : 1;
    });
  };

  // ---- Axes, nearest node first ----
  var descendants = function (n, out) {
    childrenOf(n).forEach(function (c) { out.push(c); descendants(c, out); });
    return out;
  };
  var siblings = function (n, step) {
    var parent = n.nodeType === 2 ? null : n.parentNode;
    if (!parent) return [];
    var all = childrenOf(parent), at = all.indexOf(n);
    return step > 0 ? all.slice(at + 1) : all.slice(0, at).reverse();
  };
  var ancestors = function (n) {
    var out = [];
    for (var p = parentOf(n); p; p = parentOf(p)) out.push(p);
    return out;
  };
  var beside = function (n, step) {
    var out = [];
    (n.nodeType === 2 && step > 0 ? [n.ownerElement] : [n]).concat(ancestors(n)).forEach(function (from) {
      siblings(from, step).forEach(function (s) {
        var tree = descendants(s, [s]);
        out = out.concat(step > 0 ? tree : tree.reverse());
      });
    });
    return out;
  };
  var axes = {
    'child': childrenOf,
    'descendant': function (n) { return descendants(n, []); },
    'descendant-or-self': function (n) { return descendants(n, [n]); },
    'parent': function (n) { var p = parentOf(n); return p ? [p] : []; },
    'ancestor': ancestors,
    'ancestor-or-self': function (n) { return [n].concat(ancestors(n)); },
    'self': function (n) { return [n]; },
    'attribute': attributesOf,
    'following-sibling': function (n) { return siblings(n, 1); },
    'preceding-sibling': function (n) { return siblings(n, -1); },
    'following': function (n) { return beside(n, 1); },
    'preceding': function (n) { return beside(n, -1); },
    'namespace': function () { return []; }
  };
  var nodeName = function (n) { return n.nodeType === 1 ? (n.namespaceURI === 'http://www.w3.org/1999/xhtml' ? n.localName : n.nodeName) : n.nodeType === 2 ? n.name : ''; };

  // ---- Functions (§4) ----
  var ofNode = function (args, c) { return args.length ? args[0][0] : c.node; };
  var functions = {
    'last': function (a, c) { return c.size; },
    'position': function (a, c) { return c.position; },
    'count': function (a) { return a[0].length; },
    'id': function (a, c) {
      var doc = c.node.nodeType === 9 ? c.node : (c.node.ownerElement || c.node).ownerDocument;
      var ids = (Array.isArray(a[0]) ? a[0].map(stringValue).join(' ') : str(a[0])).split(/\s+/);
      return ordered(ids.map(function (id) { return id && doc.getElementById(id); }).filter(Boolean));
    },
    'local-name': function (a, c) { var n = ofNode(a, c); return n ? (n.localName || '') : ''; },
    'name': function (a, c) { var n = ofNode(a, c); return n ? nodeName(n) : ''; },
    'namespace-uri': function (a, c) { var n = ofNode(a, c); return (n && n.namespaceURI) || ''; },
    'string': function (a, c) { return a.length ? str(a[0]) : stringValue(c.node); },
    'concat': function (a) { return a.map(str).join(''); },
    'starts-with': function (a) { return str(a[0]).startsWith(str(a[1])); },
    'contains': function (a) { return str(a[0]).indexOf(str(a[1])) >= 0; },
    'substring-before': function (a) { var s = str(a[0]), i = s.indexOf(str(a[1])); return i < 0 ? '' : s.slice(0, i); },
    'substring-after': function (a) { var s = str(a[0]), t = str(a[1]), i = s.indexOf(t); return i < 0 ? '' : s.slice(i + t.length); },
    'substring': function (a) {
      var from = Math.round(num(a[1])), to = a.length > 2 ? from + Math.round(num(a[2])) : Infinity;
      return listOf(str(a[0])).filter(function (ch, i) { return i + 1 >= from && i + 1 < to; }).join('');
    },
    'string-length': function (a, c) { return listOf(a.length ? str(a[0]) : stringValue(c.node)).length; },
    'normalize-space': function (a, c) { return (a.length ? str(a[0]) : stringValue(c.node)).replace(/[ \t\r\n]+/g, ' ').replace(/^ | $/g, ''); },
    'translate': function (a) {
      var from = listOf(str(a[1])), to = listOf(str(a[2]));
      return listOf(str(a[0])).map(function (ch) { var i = from.indexOf(ch); return i < 0 ? ch : (to[i] || ''); }).join('');
    },
    'boolean': function (a) { return bool(a[0]); },
    'not': function (a) { return !bool(a[0]); },
    'true': function () { return true; },
    'false': function () { return false; },
    'lang': function (a, c) {
      var want = str(a[0]).toLowerCase();
      for (var n = c.node; n; n = parentOf(n)) {
        var lang = n.nodeType === 1 && (n.getAttribute('xml:lang') || n.getAttribute('lang'));
        if (lang) { lang = lang.toLowerCase(); return lang === want || lang.startsWith(want + '-'); }
      }
      return false;
    },
    'number': function (a, c) { return num(a.length ? a[0] : stringValue(c.node)); },
    'sum': function (a) { return a[0].reduce(function (t, n) { return t + num(stringValue(n)); }, 0); },
    'floor': function (a) { return Math.floor(num(a[0])); },
    'ceiling': function (a) { return Math.ceil(num(a[0])); },
    'round': function (a) { return Math.round(num(a[0])); }
  };
  // [fewest, most] arguments, and whether the first is a node-set
  var arity = { 'last': [0, 0], 'position': [0, 0], 'count': [1, 1, 1], 'id': [1, 1], 'local-name': [0, 1, 1], 'name': [0, 1, 1],
                'namespace-uri': [0, 1, 1], 'string': [0, 1], 'concat': [2, Infinity], 'starts-with': [2, 2], 'contains': [2, 2],
                'substring-before': [2, 2], 'substring-after': [2, 2], 'substring': [2, 3], 'string-length': [0, 1],
                'normalize-space': [0, 1], 'translate': [3, 3], 'boolean': [1, 1], 'not': [1, 1], 'true': [0, 0], 'false': [0, 0],
                'lang': [1, 1], 'number': [0, 1], 'sum': [1, 1, 1], 'floor': [1, 1], 'ceiling': [1, 1], 'round': [1, 1] };
  var typeError = function () {
    throw new DOMException("Failed to execute 'evaluate' on 'Document': The expression cannot be converted to return the specified type.", 'TypeMismatchError');
  };

  // ---- Comparison (§3.4) ----
  var compare = function (op, a, b) {
    var test = function (x, y) {
      switch (op) {
        case '=': return x === y;
        case '!=': return x !== y;
        case '<': return x < y;
        case '<=': return x <= y;
        case '>': return x > y;
        default: return x >= y;
      }
    };
    var equality = op === '=' || op === '!=';
    var pair = function (x, y) {
      if (!equality) return test(num(x), num(y));
      if (typeof x === 'boolean' || typeof y === 'boolean') return test(bool(x), bool(y));
      if (typeof x === 'number' || typeof y === 'number') return test(num(x), num(y));
      return test(str(x), str(y));
    };
    if (Array.isArray(a) && typeof b === 'boolean') return pair(bool(a), b);
    if (Array.isArray(b) && typeof a === 'boolean') return pair(a, bool(b));
    var left = Array.isArray(a) ? a.map(stringValue) : [a], right = Array.isArray(b) ? b.map(stringValue) : [b];
    return left.some(function (x) { return right.some(function (y) { return pair(x, y); }); });
  };

  // ---- Parser: an expression as a function of the context ----
  var parse = function (text, resolver) {
    var tokens = tokenize(text), at = 0;
    var fail = function () { syntaxError(text); };
    var peek = function (ahead) { return tokens[at + (ahead || 0)] || { t: '' }; };
    var take = function (t) { return peek().t === t ? tokens[at++] : null; };
    var need = function (t) { return take(t) || fail(); };

    var binary = function (next, operators, apply) {
      return function () {
        var left = next();
        while (operators.indexOf(peek().t) >= 0) {
          left = (function (a, op, b) { return function (c) { return apply(op, a(c), function () { return b(c); }); }; })(left, tokens[at++].t, next());
        }
        return left;
      };
    };
    var expression = function () { return orExpression(); };

    var nodeTest = function (axis) {
      var token = take('*');
      var kind = axis === 'attribute' ? 2 : 1;
      if (token) return function (n) { return n.nodeType === kind; };
      token = need('name');
      if (peek().t === '(' && /^(node|text|comment|processing-instruction)$/.test(token.v)) {
        at++;
        var target = token.v === 'processing-instruction' ? take('string') : null;
        need(')');
        if (token.v === 'node') return function () { return true; };
        if (token.v === 'text') return function (n) { return n.nodeType === 3 || n.nodeType === 4; };
        if (token.v === 'comment') return function (n) { return n.nodeType === 8; };
        return function (n) { return n.nodeType === 7 && (!target || n.nodeName === target.v); };
      }
      var colon = token.v.indexOf(':');
      if (colon >= 0) {
        var prefix = token.v.slice(0, colon), local = token.v.slice(colon + 1);
        var uri = resolver && (typeof resolver === 'function' ? resolver(prefix) : resolver.lookupNamespaceURI && resolver.lookupNamespaceURI(prefix));
        if (!uri) throw new DOMException("Failed to execute 'evaluate' on 'Document': The string '" + text + "' contains unresolvable namespaces.", 'NamespaceError');
        return function (n) { return n.nodeType === kind && n.namespaceURI === uri && (local === '*' || n.localName === local); };
      }
      var name = token.v, lowered = name.toLowerCase();
      return function (n) {
        if (n.nodeType !== kind) return false;
        if (kind === 2) return n.name === name || (n.ownerElement && n.ownerElement.namespaceURI === 'http://www.w3.org/1999/xhtml' && n.name === lowered);
        return n.namespaceURI === 'http://www.w3.org/1999/xhtml' ? n.localName === lowered : n.localName === name;
      };
    };
    var predicates = function () {
      var out = [];
      while (take('[')) { out.push(expression()); need(']'); }
      return out;
    };
    var filter = function (nodes, tests) {
      tests.forEach(function (test) {
        nodes = nodes.filter(function (node, i, all) {
          var v = test({ node: node, position: i + 1, size: all.length });
          return typeof v === 'number' ? v === i + 1 : bool(v);
        });
      });
      return nodes;
    };
    var step = function () {
      if (take('.')) return axes.self;
      if (take('..')) return axes.parent;
      var axis = 'child';
      if (take('@')) axis = 'attribute';
      else if (peek().t === 'name' && peek(1).t === '::') {
        axis = tokens[at].v;
        at += 2;
        if (!Object.prototype.hasOwnProperty.call(axes, axis)) fail();
      }
      var test = nodeTest(axis), tests = predicates();
      return function (n) { return filter(axes[axis](n).filter(test), tests); };
    };
    var startsStep = function () { return ['.', '..', '@', '*', 'name'].indexOf(peek().t) >= 0; };
    // Steps from here to the end of the path; each gives a node's nodes
    var relative = function (steps) {
      for (;;) {
        steps.push(step());
        if (take('//')) steps.push(axes['descendant-or-self']);
        else if (!take('/')) return steps;
      }
    };
    var walk = function (nodes, steps) {
      steps.forEach(function (s) {
        // (one node's subtree is in document order already)
        if (nodes.length === 1 && s === axes['descendant-or-self']) { nodes = s(nodes[0]); return; }
        var out = [];
        nodes.forEach(function (n) { var found = s(n); for (var i = 0; i < found.length; i++) out.push(found[i]); });
        nodes = ordered(out);
      });
      return nodes;
    };
    var primary = function () {
      var token;
      if ((token = take('number')) || (token = take('string'))) { var constant = token.v; return function () { return constant; }; }
      if (take('(')) { var inner = expression(); need(')'); return inner; }
      if (take('$')) fail();
      token = need('name');
      need('(');
      var args = [];
      if (!take(')')) {
        do args.push(expression()); while (take(','));
        need(')');
      }
      var limits = Object.prototype.hasOwnProperty.call(arity, token.v) ? arity[token.v] : fail();
      if (args.length < limits[0] || args.length > limits[1]) fail();
      var fn = functions[token.v];
      return function (c) {
        var values = args.map(function (a) { return a(c); });
        if (limits[2] && values.length && !Array.isArray(values[0])) typeError();
        return fn(values, c);
      };
    };
    var path = function () {
      var t = peek().t;
      if (t === '/' || t === '//') {
        at++;
        var steps = t === '//' ? relative([axes['descendant-or-self']]) : startsStep() ? relative([]) : [];
        return function (c) {
          var root = c.node;
          for (var p = root; p; p = parentOf(p)) root = p;
          return walk([root], steps);
        };
      }
      var isCall = t === 'name' && peek(1).t === '(' && !/^(node|text|comment|processing-instruction)$/.test(peek().v);
      if (t === 'number' || t === 'string' || t === '(' || t === '$' || isCall) {
        var base = primary(), tests = predicates(), rest = [];
        if (take('//')) rest = relative([axes['descendant-or-self']]);
        else if (take('/')) rest = relative([]);
        if (!tests.length && !rest.length) return base;
        return function (c) {
          var nodes = base(c);
          if (!Array.isArray(nodes)) typeError();
          return walk(filter(nodes, tests), rest);
        };
      }
      if (!startsStep()) fail();
      var own = relative([]);
      return function (c) { return walk([c.node], own); };
    };
    var union = binary(path, ['|'], function (op, a, b) {
      var other = b();
      if (!Array.isArray(a) || !Array.isArray(other)) typeError();
      return ordered(a.concat(other));
    });
    var unary = function () {
      if (!take('-')) return union();
      var inner = unary();
      return function (c) { return -num(inner(c)); };
    };
    var multiplicative = binary(unary, ['*', 'div', 'mod'], function (op, a, b) {
      return op === '*' ? num(a) * num(b()) : op === 'div' ? num(a) / num(b()) : num(a) % num(b());
    });
    var additive = binary(multiplicative, ['+', '-'], function (op, a, b) { return op === '+' ? num(a) + num(b()) : num(a) - num(b()); });
    var relational = binary(additive, ['<', '<=', '>', '>='], function (op, a, b) { return compare(op, a, b()); });
    var equality = binary(relational, ['=', '!='], function (op, a, b) { return compare(op, a, b()); });
    var andExpression = binary(equality, ['and'], function (op, a, b) { return bool(a) && bool(b()); });
    var orExpression = binary(andExpression, ['or'], function (op, a, b) { return bool(a) || bool(b()); });

    var parsed = expression();
    if (at !== tokens.length) fail();
    return parsed;
  };

  // ---- The interfaces ----
  var hidden = new WeakMap();
  var XPathResult = function XPathResult() { throw new TypeError('Illegal constructor'); };
  var types = ['ANY_TYPE', 'NUMBER_TYPE', 'STRING_TYPE', 'BOOLEAN_TYPE', 'UNORDERED_NODE_ITERATOR_TYPE', 'ORDERED_NODE_ITERATOR_TYPE',
               'UNORDERED_NODE_SNAPSHOT_TYPE', 'ORDERED_NODE_SNAPSHOT_TYPE', 'ANY_UNORDERED_NODE_TYPE', 'FIRST_ORDERED_NODE_TYPE'];
  types.forEach(function (name, i) {
    Object.defineProperty(XPathResult, name, { value: i, enumerable: true });
    Object.defineProperty(XPathResult.prototype, name, { value: i, enumerable: true });
  });
  var stateOf = function (result, wanted, member) {
    var state = hidden.get(result);
    if (!state) throw new TypeError('Illegal invocation');
    if (wanted.indexOf(state.type) < 0) throw new TypeError("Failed to read the '" + member + "' property from 'XPathResult': The result type is not " + types[wanted[0]].toLowerCase() + '.');
    return state;
  };
  var member = function (name, get) { Object.defineProperty(XPathResult.prototype, name, { get: get, enumerable: true, configurable: true }); };
  member('resultType', function () { return hidden.get(this).type; });
  member('numberValue', function () { return stateOf(this, [1], 'numberValue').value; });
  member('stringValue', function () { return stateOf(this, [2], 'stringValue').value; });
  member('booleanValue', function () { return stateOf(this, [3], 'booleanValue').value; });
  member('singleNodeValue', function () { return stateOf(this, [8, 9], 'singleNodeValue').value[0] || null; });
  member('snapshotLength', function () { return stateOf(this, [6, 7], 'snapshotLength').value.length; });
  member('invalidIteratorState', function () { return false; });
  XPathResult.prototype.iterateNext = function iterateNext() {
    var state = stateOf(this, [4, 5], 'iterateNext');
    return state.at < state.value.length ? state.value[state.at++] : null;
  };
  XPathResult.prototype.snapshotItem = function snapshotItem(i) { return stateOf(this, [6, 7], 'snapshotItem').value[i >>> 0] || null; };

  var XPathExpression = function XPathExpression() { throw new TypeError('Illegal constructor'); };
  XPathExpression.prototype.evaluate = function evaluate(contextNode, type) {
    var run = hidden.get(this);
    if (!run) throw new TypeError('Illegal invocation');
    if (!contextNode || typeof contextNode !== 'object' || typeof contextNode.nodeType !== 'number') {
      throw new TypeError("Failed to execute 'evaluate' on 'XPathExpression': parameter 1 is not of type 'Node'.");
    }
    var value = run({ node: contextNode, position: 1, size: 1 });
    type = type ? type >>> 0 : 0;
    if (type === 0) type = Array.isArray(value) ? 4 : typeof value === 'number' ? 1 : typeof value === 'string' ? 2 : 3;
    if (type === 1) value = num(value);
    else if (type === 2) value = str(value);
    else if (type === 3) value = bool(value);
    else if (!Array.isArray(value) || type > 9) typeError();
    var result = Object.create(XPathResult.prototype);
    hidden.set(result, { type: type, value: value, at: 0 });
    return result;
  };
  var createExpression = function createExpression(expression, resolver) {
    if (!arguments.length) throw new TypeError("Failed to execute 'createExpression': 1 argument required, but only 0 present.");
    var made = Object.create(XPathExpression.prototype);
    hidden.set(made, parse(String(expression), resolver));
    return made;
  };
  var evaluate = function evaluate(expression, contextNode, resolver, type) {
    return createExpression(expression, resolver).evaluate(contextNode, type);
  };
  var createNSResolver = function createNSResolver(node) { return node; };
  var XPathEvaluator = function XPathEvaluator() {
    if (!(this instanceof XPathEvaluator)) throw new TypeError("Failed to construct 'XPathEvaluator': Please use the 'new' operator, this DOM object constructor cannot be called as a function.");
  };
  [XPathEvaluator.prototype, typeof Document !== 'undefined' ? Document.prototype : null].forEach(function (P) {
    if (!P) return;
    [createExpression, createNSResolver, evaluate].forEach(function (fn) {
      if (!(fn.name in P)) Object.defineProperty(P, fn.name, { value: fn, writable: true, configurable: true, enumerable: true });
    });
  });
  def('XPathEvaluator', XPathEvaluator);
  def('XPathExpression', XPathExpression);
  def('XPathResult', XPathResult);
})();
)JS";
}

} // namespace Zepra::WebCore
