// GC verify corpus (beta plan step 1.4b).
//
// Run under ZEPRA_GC_VERIFY=1 ZEPRA_GC_STRESS=1: every microtask boundary
// collects, so anything only C++ holds (a suspended async function, a
// promise reaction, a generator, a closure's upvalues) must be rooted.
// Prints "gc corpus: N passed, 0 failed" when every check holds.

var passed = 0, failed = 0;
function check(name, ok) {
    if (ok) passed++;
    else { failed++; console.log("FAIL " + name); }
}

// Garbage between steps, so a collection has something to sweep
function churn(n) {
    var keep = [];
    for (var i = 0; i < n; i++) keep.push({ i: i, s: "x" + i, a: [i, i + 1] });
    return keep.length;
}

// --- closures -----------------------------------------------------------
function counter() {
    var state = { n: 0, label: "counter-" + Math.random() };
    return { inc: function () { state.n++; return state.n; }, label: function () { return state.label; } };
}
var counters = [];
for (var c = 0; c < 50; c++) counters.push(counter());

// --- generators ---------------------------------------------------------
// In order, with an explicit stack: the suspended frame holds the stack
function* walk(tree) {
    var stack = [];
    var node = tree;
    while (node || stack.length) {
        while (node) { stack.push(node); node = node.left; }
        node = stack.pop();
        yield node.value;
        node = node.right;
    }
}
function build(lo, hi) {
    if (lo > hi) return null;
    var mid = (lo + hi) >> 1;
    return { value: "v" + mid, left: build(lo, mid - 1), right: build(mid + 1, hi) };
}
var suspended = walk(build(0, 200));
var firstHalf = [];
for (var g = 0; g < 100; g++) firstHalf.push(suspended.next().value);

// --- async/await and promises -------------------------------------------
function delay(value) {
    return new Promise(function (resolve) { Promise.resolve().then(function () { resolve(value); }); });
}

async function chain(depth, acc) {
    var local = { depth: depth, items: [] };
    for (var i = 0; i < 5; i++) {
        local.items.push(await delay({ step: i, depth: depth }));
        churn(20);
    }
    var sum = 0;
    for (var j = 0; j < local.items.length; j++) sum += local.items[j].step;
    if (depth === 0) return acc + sum;
    return chain(depth - 1, acc + sum);
}

async function generatorsAcrossAwaits() {
    var it = walk(build(0, 30));
    var seen = [];
    for (var k = 0; k < 31; k++) {
        seen.push(it.next().value);
        if (k % 5 === 0) await delay(k);
    }
    return seen.join(",") === Array.from({ length: 31 }, function (_, n) { return "v" + n; }).join(",");
}

async function closuresAcrossAwaits() {
    for (var r = 0; r < 20; r++) {
        await delay(r);
        churn(50);
        for (var c2 = 0; c2 < counters.length; c2++) counters[c2].inc();
    }
    var ok = true;
    for (var c3 = 0; c3 < counters.length; c3++) {
        ok = ok && counters[c3].inc() === 21 && counters[c3].label().indexOf("counter-") === 0;
    }
    return ok;
}

async function promiseCombinators() {
    var all = await Promise.all([delay({ a: 1 }), delay({ b: 2 }), 3]);
    var settled = await Promise.allSettled([delay(1), Promise.reject(new Error("no"))]);
    var raced = await Promise.race([delay("first"), new Promise(function () {})]);
    var any = await Promise.any([Promise.reject(1), delay("any")]);
    return all[0].a === 1 && all[1].b === 2 && all[2] === 3 &&
        settled[0].value === 1 && settled[1].reason.message === "no" &&
        raced === "first" && any === "any";
}

async function asyncIteration() {
    async function* source() {
        for (var i = 0; i < 10; i++) { await delay(i); yield { n: i, pad: "p" + i }; }
    }
    var total = 0;
    for await (var item of source()) { total += item.n; churn(10); }
    return total === 45;
}

async function thenables() {
    var thenable = { then: function (resolve) { Promise.resolve().then(function () { resolve({ fromThenable: true }); }); } };
    var v = await thenable;
    return v.fromThenable === true;
}

async function errorsAndFinally() {
    var log = [];
    try {
        await delay(1);
        throw new TypeError("boom " + churn(30));
    } catch (e) {
        log.push(e.message);
    } finally {
        await delay(2);
        log.push("finally");
    }
    return log[0] === "boom 30" && log[1] === "finally";
}

var mapKeys = [], weak = new WeakMap(), map = new Map();
for (var m = 0; m < 30; m++) {
    var key = { k: m };
    mapKeys.push(key);
    weak.set(key, { value: m });
    map.set("k" + m, { value: m * 2 });
}
async function collections() {
    await delay(0);
    churn(200);
    await delay(0);
    var ok = true;
    for (var q = 0; q < mapKeys.length; q++) {
        ok = ok && weak.get(mapKeys[q]).value === q && map.get("k" + q).value === q * 2;
    }
    return ok;
}

queueMicrotask(function () { churn(100); check("queueMicrotask callback runs", true); });

Promise.all([
    chain(20, 0).then(function (v) { check("async chain", v === 21 * 10); }),
    generatorsAcrossAwaits().then(function (ok) { check("generators across awaits", ok); }),
    closuresAcrossAwaits().then(function (ok) { check("closures across awaits", ok); }),
    promiseCombinators().then(function (ok) { check("promise combinators", ok); }),
    asyncIteration().then(function (ok) { check("async iteration", ok); }),
    thenables().then(function (ok) { check("thenables", ok); }),
    errorsAndFinally().then(function (ok) { check("errors and finally", ok); }),
    collections().then(function (ok) { check("collections", ok); }),
]).then(function () {
    var rest = [];
    var step;
    while (!(step = suspended.next()).done) rest.push(step.value);
    check("generator suspended across the run", firstHalf.length === 100 && rest.length === 101 && rest[100] === "v200");
    console.log("gc corpus: " + passed + " passed, " + failed + " failed");
}, function (e) {
    console.log("gc corpus: rejected: " + e);
});
