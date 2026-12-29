//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--useDollarVM=1", "--useConcurrentJIT=0", "--useAccessInlining=0", "--ignoreDFGRefusalsForThreads=1", "--thresholdForJITAfterWarmUp=10", "--thresholdForJITSoon=10")
load("./resources/harness.js", "caller relative");

// Each kind of case is cached, and is not used any more once another thread has changed what it rests on.

const misses = $vm.missesOfInlineCaches, hasJIT = $vm.useJIT(), tier = globalThis.requiredTier ?? 1;
const inherit = (prototype, depth = 1) => depth ? inherit(Object.create(prototype), depth - 1) : prototype;
const define = (object, key, descriptor) => Object.defineProperty(object, key, { configurable: true, ...descriptor });
const fill = (object, count) => {
    for (let i = 0; i < count; ++i)
        object["filler" + i] = i;
    return object;
};
const symbol = Symbol();
let serial = 0;

// `base` gives the o of the expression for each call. It is `before` until `change` has run, and `after` from then on.
function check(expression, { base, key, before, change, after, crowd, isCached = true }) {
    const site = new Function("o", "k", "misses", "currentTier", "report", `
        const count = misses(); // ${++serial}
        const result = ${expression};
        report[0] = misses() - count;
        report[1] = currentTier();
        return result;`);
    noInline(site);
    if (tier < 3)
        (tier < 2 ? noDFG : noFTL)(site);
    const report = new Int32Array(2);
    const access = (o, k) => site(o, k, misses, $vm.currentTier, report);
    const isInTier = () => !hasJIT || report[1] >= tier;
    const expect = (object, expected, when) => {
        let result;
        try {
            result = access(object, key);
        } catch (error) {
            result = error.name;
        }
        assert(Object.is(result, expected), `${expression} with ${base}${crowd ? " in a crowd" : ""}: ${String(result)} ${when}, not ${String(expected)}`);
    };

    // Each tier has caches of its own.
    for (let i = 0, inTier = 0; crowd && i < 20000 && inTier < 600; ++i, inTier += isInTier())
        access(crowd[i % crowd.length](), key);
    // They keep their structures alive.
    const used = [];
    let hits = 0;
    for (let i = 0; i < 20000 && hits < 20; ++i) {
        used.push(base());
        expect(used[i], before, "at first");
        hits = isInTier() && (!report[0] || (i > 100 && !isCached)) ? hits + 1 : 0;
    }
    assert(hits === 20, `${expression} with ${base}${crowd ? " in a crowd" : ""} ${isInTier() ? "was not cached" : "stayed in tier " + report[1]}`);
    if (!change)
        return;
    const next = base();
    new Thread(change, next).join();
    expect(next, after, "after the change");
}

function crowdOf(prepare) {
    const kept = [];
    return Array.from({ length: 20 }, (_, i) => () => kept[i] = prepare({ ["own" + i]: i }));
}

function testNames(place, key, isCrowded) {
    const withValue = (object, value = 1) => define(object, key, { value, writable: true, enumerable: true });
    const query = place === "o.x" ? "'x' in o" : "k in o";
    const isName = typeof key === "string" || typeof key === "symbol";
    const crowd = isCrowded && crowdOf(withValue);
    const store = `(${place} = 5, ${place})`;

    for (const fillers of [0, 12]) {
        const base = () => withValue(fill({ }, fillers));
        check(place, { base, key, crowd, before: 1, change: o => { delete o[key]; o.other = 2; }, after: undefined });
        check(place, { base, key, crowd, before: 1, change: o => Thread.restrict(o), after: "ConcurrentAccessError" });
        check(store, { base, key, crowd, before: 5, change: Object.freeze, after: 1 });
        if (isName && !isCrowded)
            check(`(delete ${place}, ${query})`, { base, key, before: false, change: Object.seal, after: true, isCached: false });
    }

    for (const depth of [1, 3]) {
        for (let changed = 1; changed <= depth; ++changed) {
            const onChain = (expression, top, { change, ...rest }) => {
                const middle = inherit(top, depth - changed), prototype = inherit(middle, changed - 1);
                check(expression, { base: () => Object.create(prototype), key, crowd, change: () => change(middle), ...rest });
            };
            onChain(place, withValue({ }), { before: 1, change: p => withValue(p, 2), after: 2 });
            onChain(place, withValue(fill({ }, 12)), { before: 1, change: p => define(p, key, { get: () => 2 }), after: 2 });
            onChain(place, { }, { before: undefined, change: withValue, after: 1 });
            onChain(place, { }, { before: undefined, change: p => Object.setPrototypeOf(p, withValue({ })), after: 1 });
            onChain(store, { }, { before: 5, change: p => define(p, key, { value: 2 }), after: 2 });
            onChain(store, { }, { before: 5, change: p => define(p, key, { set() { }, get: () => 2 }), after: 2 });
            if (!isName)
                continue;
            onChain(query, { }, { before: false, change: withValue, after: true });
            onChain(query, withValue({ }), { before: true, change: p => { delete p[key]; Object.setPrototypeOf(p, null); }, after: false });
            const withGetter = (object, value = 1) => define(object, key, { get: () => value });
            onChain(place, withGetter({ }), { before: 1, change: p => withGetter(p, 2), after: 2, crowd: isCrowded && place === "o.x" && crowdOf(withGetter) });
            const withSetter = (object, added) => define(object, key, { set(value) { this.stored = value + added; } });
            onChain(`(${place} = 5, o.stored)`, withSetter({ }, 1), { before: 6, change: p => withSetter(p, 2), after: 7, crowd: null });
        }
    }

    // Some of these need new storage.
    for (const fillers of [5, 6, 10, 14, 22, 38])
        check(`(${place} = 5, ${place} + o.filler${fillers - 1})`, { base: () => fill({ }, fillers), key, crowd, before: 4 + fillers, change: Object.preventExtensions, after: NaN, isCached: !crowd || tier < 3 });
}

function testOthers() {
    for (const crowd of [null, crowdOf(object => object)]) {
        class A { }
        class B extends A { }
        class C extends B { }
        check("o instanceof k", { base: () => new C, key: A, crowd, before: true, change: () => Object.setPrototypeOf(B.prototype, { }), after: false });
        check("o instanceof k", { base: () => new C, key: A, crowd, before: false, change: () => Object.setPrototypeOf(B.prototype, A.prototype), after: true });
        check("o instanceof k", { base: () => new C, key: A, crowd, before: true, change: o => Thread.restrict(o), after: "ConcurrentAccessError" });
    }

    for (const crowd of [null, crowdOf(object => object)]) {
        const regExp = /a/;
        check("(o.lastIndex = 5, o.lastIndex)", { base: () => inherit(regExp), crowd, before: 5, change: () => Object.defineProperty(regExp, "lastIndex", { writable: false }), after: 0, isCached: false });
    }

    class Private {
        #field = 1;
        #method() { return 2; }
        static use = o => #field in o && #method in o ? ++o.#field + o.#method() : 0;
    }
    check("k.use(new k) + k.use(o)", { base: () => ({ }), key: Private, before: 4 });

    const makePolyProto = () => {
        class PolyProto { }
        PolyProto.prototype.x = 1;
        return PolyProto;
    };
    for (let i = 0; i < 200; ++i)
        new (makePolyProto())().own = 1;
    const PolyProto = makePolyProto();
    check("o.x", { base: () => new PolyProto, before: 1, change: o => Object.setPrototypeOf(o, { x: 2 }), after: 2 });
    check("(o.y = 5, o.y)", { base: () => new PolyProto, before: 5, change: () => define(PolyProto.prototype, "y", { value: 2 }), after: 2 });
    const regExp = /a/;
    Object.setPrototypeOf(PolyProto.prototype, regExp);
    check("(o.lastIndex = 5, o.lastIndex)", { base: () => new PolyProto, before: 5, change: () => Object.defineProperty(regExp, "lastIndex", { writable: false }), after: 0, isCached: false });

    const withoutElements = { }, added = "added" + ++serial;
    check("o[3] + ' ' + (3 in o)", { base: () => inherit(withoutElements), before: "undefined false", change: () => withoutElements[3] = 1, after: "1 true" });
    check(`o.${added}`, { base: () => "text", before: undefined, change: () => String.prototype[added] = 1, after: 1 });
    check(`o.${added} + o.length + o[1]`, { base: () => "text", before: "5e", change: () => delete String.prototype[added], after: "NaNe" });
    for (const place of [`o.${added}`, "o[k]"]) {
        const inCrowd = { base: () => "text", key: added, crowd: crowdOf(object => object) };
        check(place, { ...inCrowd, before: undefined, change: () => String.prototype[added] = 1, after: 1 });
        check(place, { ...inCrowd, before: 1, change: () => delete String.prototype[added], after: undefined });
    }
    check("o[k]", { base: () => "text", key: "length", crowd: [...crowdOf(object => object), () => String.prototype], before: 4, isCached: false });
    globalThis[added] = 1;
    check(`o.${added}`, { base: () => globalThis, before: 1, change: o => o[added] = 2, after: 2 });
    check("o.description", { base: () => Symbol.iterator, before: "Symbol.iterator" });
    check("(o[1] = 2) + o[1] + o.length", { base: () => new Int16Array(3), before: 7, change: o => o.buffer.transfer(), after: NaN });
    check("o.length + o[0]", { base: () => (function () { return arguments; })(5), before: 6, change: o => delete o[0], after: NaN });
    check("delete o.x + ' ' + delete o.y", { base: () => define({ }, "x", { configurable: false }), before: "false true" });
    check("o.x", { base: () => new Proxy({ x: 1 }, { }), before: 1, isCached: false });
}

function testElements(value) {
    const base = () => {
        const array = Array.of(value, value, value);
        array.pop();
        return array;
    };
    for (const [expression, before] of [["o[1]", value], ["o.length", 2], ["1 in o", true], ["o[1] = 2", 2], ["o.length = 1", 1], ["[].push.call(o, 2)", 3]])
        check(expression, { base, before, change: o => Thread.restrict(o), after: "ConcurrentAccessError" });
    check("o[k]", { base, key: "length", before: 2, change: o => o.pop(), after: 1 });
    check("o[1]", { base, before: value, change: o => o[1] = symbol, after: symbol });
    check("o[1] + ' ' + (1 in o)", { base, before: value + " true", change: o => delete o[1], after: "undefined false" });
    check("(o[1] = 2, o[1])", { base, before: 2, change: Object.freeze, after: value });
    check("(o[2] = k, o.length + o[2])", { base, key: value, before: 3 + value, change: Object.preventExtensions, after: NaN });
    for (const change of [Object.preventExtensions, Object.freeze, o => Object.defineProperty(o, "length", { writable: false })]) {
        check("o.push(k)", { base, key: value, before: 3, change, after: "TypeError" });
        check("(o.length = 1, o.length)", { base, before: 1, change, after: change === Object.preventExtensions ? 1 : 2 });
    }
    check("(o.length = 0, o[2] = k, o.join())", { base, key: value, before: ",," + value, isCached: false });
    for (const [length, after] of [[-1, "RangeError"], [0.5, "RangeError"], ["0", 0], [2, 2], [1000, 1000]]) {
        const key = { length: 1 };
        check("(o.length = k.length, o.length)", { base, key, before: 1, change: () => key.length = length, after });
    }
    for (const letMove of [ensureArrayStorage, array => array.push(array.shift())]) {
        const moving = () => {
            const array = Array.from({ length: 300 }, () => value);
            letMove(array);
            return () => array;
        };
        check("o.length", { base: moving(), before: 300, change: o => o.length = 2 ** 31, after: 2 ** 31 });
        for (const [expression, before, after] of [["o[299]", value, undefined], ["o.length", 300, 299], ["299 in o", true, false]]) {
            check(expression, { base: moving(), before, change: o => o.shift(), after });
            check(expression, { base: moving(), before, change: o => Thread.restrict(o), after: "ConcurrentAccessError" });
        }
    }
    for (const misfit of [NaN, 0.5, null, symbol]) {
        const key = { value };
        check("(o[1] = k.value, o[1])", { base, key, before: value, change: () => key.value = misfit, after: misfit });
        key.value = value;
        check("o[o.push(k.value) - 1]", { base, key, before: value, change: () => key.value = misfit, after: misfit });
    }
    for (const index of [-1, 2, 1000]) {
        const key = { index: 1 };
        check("(o[k.index] = 2, o[k.index] + o.length)", { base, key, before: 4, change: () => key.index = index, after: 2 + Math.max(2, index + 1) });
    }
}

new Thread(() => {
    for (const isCrowded of [false, true]) {
        testNames("o.x", "x", isCrowded);
        testNames("o[k]", "x", isCrowded);
        testNames("o[k]", symbol, isCrowded);
    }
    testNames("o[k]", undefined, false);
    testNames("o[k]", true, false);
    testOthers();
    for (const value of [1, 1.5, "text"])
        testElements(value);
}).join();

// This VM runs the handlers that the other has compiled, with its own allocators and its own table.
testNames("o.x", "x", false);
testNames("o.x", "x", true);

// The table runs out of room for prototypes.
{
    const objects = Array.from({ length: 200 }, (_, x) => inherit({ x }, 8));
    const load = o => o.x;
    for (let round = 0; round < 5; ++round)
        objects.forEach((object, x) => assert(load(object) === x, "read from another prototype"));
}
