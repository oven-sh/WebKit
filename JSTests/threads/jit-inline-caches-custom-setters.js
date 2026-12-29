//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--useDollarVM=1", "--useConcurrentJIT=0", "--thresholdForJITAfterWarmUp=10", "--thresholdForJITSoon=10")
load("./resources/harness.js", "caller relative");
load("./resources/inline-caches.js", "caller relative");

new Thread(() => {
    // This setter stores its receiver in the value.
    const viaProperty = place => `(k = { result: null, name: k }, ${place} = k, k.result === o)`;
    const makeHolder = $vm.createCustomTestGetterSetter, key = "customAccessor";
    for (const expression of [viaProperty("o.customAccessor"), viaProperty("o[k.name]")]) {
        const own = makeHolder();
        check(expression, { base: () => own, key, before: true, change: o => define(o, key, { value: 1 }), after: false });

        for (const [change, after, crowd] of [
            [(o, holder) => define(holder, key, { set() { } }), false],
            [(o, holder) => delete holder[key], false, crowdOf(o => o)],
            [o => define(Object.getPrototypeOf(o), key, { value: 1 }), false],
            [o => Thread.restrict(o), "ConcurrentAccessError"],
        ]) {
            const holder = makeHolder(), middle = inherit(holder);
            check(expression, { base: () => inherit(middle), key, crowd, before: true, change: o => change(o, holder), after });
        }
    }

    // This one is only in a static table, and changes the structure of its receiver.
    const withTable = $vm.createStaticCustomAccessor();
    check("(o.testStaticAccessor = 5, o.testField)", { base: () => inherit(withTable), before: 5, change: () => define(withTable, "testStaticAccessor", { value: 1 }), after: undefined });

    // A dictionary keeps its structure when a property hides that of the table.
    const dictionary = $vm.toCacheableDictionary($vm.createStaticCustomAccessor());
    check("(o.testField = 0, o.testStaticAccessor = 5, o.testField)", { base: () => dictionary, isCached: false, before: 5, change: o => define(o, "testStaticAccessor", { value: 1 }), after: 0 });

    const heir = inherit(makeHolder()), value = { result: null };
    check("(o.customAccessor = k, 1)", { base: () => heir, key: value, before: 1, change: () => define(value, "result", { set() { throw new RangeError; } }), after: "RangeError" });

    const otherError = createGlobalObject().Error;
    check("(o.stackTraceLimit = 5, o.stackTraceLimit)", { base: () => otherError, before: 5, change: o => define(o, "stackTraceLimit", { value: 7, writable: false }), after: 7 });

    // Any other custom value stays with the operation, which locks.
    const withValue = makeHolder(), store = o => o.customValue = 1;
    for (let i = 0; i < testLoopCount; ++i)
        store(withValue);
    const count = misses();
    store(withValue);
    assert(!hasJIT || misses() > count, "a custom value was cached");
}).join();
