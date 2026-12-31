//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--useDollarVM=1", "--useConcurrentJIT=0", "--useAccessInlining=0", "--thresholdForJITAfterWarmUp=10", "--thresholdForJITSoon=10")
load("./resources/harness.js", "caller relative");
load("./resources/inline-caches.js", "caller relative");

new Thread(() => {
    for (const name of ["wide", "12"]) {
        const prototype = { }, key = $vm.make16BitStringIfPossible(name), isCached = name === "wide";
        check("o[k]", { base: () => ({ [name]: 1 }), key, isCached, before: 1, change: o => delete o[name], after: undefined });
        check("k in o", { base: () => inherit(prototype), key, isCached, before: false, change: () => prototype[name] = 1, after: true });
        if (isCached)
            check("(o[k] = 5, o.wide)", { base: () => inherit(prototype), key, before: 5, change: () => Object.freeze(prototype), after: 1 });
    }
    {
        const key = $vm.make16BitStringIfPossible("wide"), proxy = new Proxy({ }, { get: (_, name) => name, has: (_, name) => name === "wide" });
        check("o[k]", { base: () => proxy, key, before: "wide" });
        check("k in o", { base: () => proxy, key, before: true });
        check("({ [k]: 5 }).wide", { base: () => ({ }), key, before: 5 });
    }

    check("o[k]", { base: () => true, key: "ofBoolean", isCached: false, before: undefined, change: () => define(Boolean.prototype, "ofBoolean", { get() { "use strict"; return this; } }), after: true });
    delete Boolean.prototype.ofBoolean;

    // A megamorphic site still learns what has no entries.
    {
        const crowd = crowdOf(o => o), proxy = new Proxy({ }, { get: () => 1 });
        globalThis.onGlobal = 1;
        check("o.onGlobal", { base: () => globalThis, crowd, before: 1, change: o => delete o.onGlobal, after: undefined });
        check("o[k]", { base: () => proxy, key: "x", crowd, before: 1 });
        check("o[typeof o === 'string' ? 'length' : k]", { base: () => "abc", key: "x", crowd, before: 3 });
        check("o[o instanceof Int8Array ? 1 : k]", { base: () => Int8Array.of(1, 2), key: "x", crowd, before: 2 });
        check("(o[k] = 5, o.x)", { base: () => Object.assign([0, 1].slice(), { x: 1 }), key: "x", crowd, before: 5, change: Object.freeze, after: 1 });
        // A function makes its name when that is first read.
        check("o.name", { base: () => ({ name: 1 }), crowd, before: 1 });
        check("o.name", { base: () => function named() { }, crowd, before: "named", isCached: false });
    }

    // The cache of the DFG is one by name here, and the FTL has to compile the access with what that reports.
    check("((o, k) => o[k])(o, 'x')", { base: () => ({ x: 1 }), crowd: crowdOf(o => o), before: 1, isCached: false });

    for (const crowd of [null, crowdOf(o => o)])
        check("o.__proto__ === k", { base: () => () => { }, key: Function.prototype, crowd, before: true, change: o => Object.setPrototypeOf(o, { }), after: false });

    // Values and getters at one site.
    {
        const get = () => 2, crowd = crowdOf(o => define(o, "x", Object.values(o)[0] % 2 ? { get } : { value: 1 }));
        check("o.x", { base: () => ({ x: 1 }), crowd, before: 1, change: o => define(o, "x", { get }), after: 2 });
        check("o.x", { base: () => define({ }, "x", { get }), crowd, before: 2, change: o => delete o.x, after: undefined });
    }

    // What a definition has cached does not hold for a store, or the other way round.
    class Same { constructor(o) { return o; } }
    for (const Definer of [class extends Same { x = 5; }, class extends Same { [String("x")] = 5; }]) {
        const crowd = crowdOf(o => o), prototype = { get x() { return 1; }, set x(_) { } };
        const hidden = () => define({ }, "x", { value: 1, writable: true });
        check("new k(o).x", { base: () => inherit(prototype), key: Definer, crowd, before: 5, change: Object.preventExtensions, after: "TypeError" });
        check("(o[k] = 5, o.x)", { base: () => inherit(prototype), key: "x", crowd, before: 1 });
        check("(o[k] = 5, o.x)", { base: hidden, key: "x", crowd, before: 5 });
        check("new k(o).x", { base: () => ({ x: 1 }), key: Definer, crowd, before: 5 });
        check("new k(o).x", { base: () => new Map, key: Definer, crowd, before: 5 });
        assert(new Definer(hidden()).propertyIsEnumerable("x"), "a definition kept the attributes");
    }

    // Neither cases that are out of date nor accesses that give none stop a site from learning.
    {
        const prototype = { set x(_) { } }, plain = crowdOf(o => o), withSetter = crowdOf(o => Object.setPrototypeOf(o, prototype));
        check("o.x = 5", { base: () => inherit(define(prototype, "added", { })), crowd: [...plain, ...withSetter], before: 5 });
        const negative = { };
        check("o[o instanceof Int8Array ? 1 : o === k ? -1 : 'x']", { base: () => Int8Array.of(1, 2), key: negative, crowd: [...plain, ...Array(20).fill(() => negative)], before: 2 });
    }
}).join();
