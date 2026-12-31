//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useJSThreadsJIT=1", "--useFTLJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--thresholdForJITAfterWarmUp=20", "--thresholdForOptimizeAfterWarmUp=60", "--thresholdForOptimizeAfterLongWarmUp=60", "--thresholdForFTLOptimizeAfterWarmUp=200")
load("./resources/harness.js", "caller relative");

// Every tier stores into a variable of a script without a lock. Once it is read-only, no such store may arrive, not even one that had begun.
// The first such variable of a realm ends those stores for all of them, so each round has a realm.
const numberOfWriters = 3;
const ways = {
    "a value and writable": realm => realm.Object.defineProperty(realm, "variable", { value: -1, writable: false }),
    "writable": realm => Object.defineProperty(realm, "variable", { writable: false }),
    "freeze()": realm => realm.Object.freeze(realm),
    "immutable": realm => assert($vm.makePropertiesImmutable(realm)),
    // Stores without a lock have ended already.
    "the second one": realm => {
        Object.defineProperty(realm, "first", { writable: false });
        Object.defineProperty(realm, "variable", { value: -1, writable: false });
    },
};

let optimized = 0;
for (const [way, makeReadOnly] of Object.entries(ways)) {
    for (let round = 0; round < 20; round++) {
        const realm = createGlobalObject();
        realm.loadString("var variable = 0, first = 0;");
        const store = realm.loadString(`(function (value) { "use strict"; for (let i = 0; i < 50; i++) variable = value + i; })`);
        noInline(store);
        const progress = { warm: 0 };
        const writers = Array.from({ length: numberOfWriters }, () => new Thread(() => {
            let isWarm = false;
            for (let i = 0; ; i++) {
                try {
                    store(i);
                } catch (error) {
                    assert(error instanceof realm.TypeError);
                    return numberOfDFGCompiles(store) > 0;
                }
                if (!isWarm && (i > 1e4 || numberOfDFGCompiles(store))) {
                    isWarm = true;
                    Atomics.add(progress, "warm", 1);
                }
            }
        }));
        while (Atomics.load(progress, "warm") < numberOfWriters)
            Atomics.wait(progress, "warm", 0, 0.1);
        makeReadOnly(realm);
        const value = realm.variable;
        if (way === "a value and writable" || way === "the second one")
            shouldBe(value, -1);
        for (let i = 0; i < 2000; i++)
            shouldBe(realm.variable, value);
        optimized += writers.filter(writer => writer.join()).length;
        shouldBe(realm.variable, value);
        shouldBe(Object.getOwnPropertyDescriptor(realm, "variable").writable, false);
    }
}
assert(optimized, "no thread ran optimized code");

// A definition that is refused changes nothing.
{
    const realm = createGlobalObject();
    realm.loadString("var variable = 0;");
    shouldBe(Reflect.defineProperty(realm, "variable", { get() { } }), false);
    shouldBe(Reflect.defineProperty(realm, "variable", { writable: false, enumerable: false }), false);
    realm.variable = 5;
    shouldBe(realm.variable, 5);
}
// The variable is declared while another thread is about to make it read-only.
for (let round = 0; round < 400; round++) {
    const realm = createGlobalObject();
    const names = Array.from({ length: 100 }, (_, i) => `p${i}`).join();
    const progress = { started: 0 };
    const thread = new Thread(() => {
        Atomics.store(progress, "started", 1);
        try {
            realm.loadString(`"use strict"; var ${names}, x; try { for (let i = 0; i < 2e4; i++) x = i; } catch { }`);
        } catch (error) {
            assert(error.name === "TypeError", error);
        }
    });
    while (!Atomics.load(progress, "started")) { }
    for (let spins = round * 8; spins--;)
        Atomics.load(progress, "started");
    Object.defineProperty(realm, "x", { value: -1, writable: false });
    thread.join();
    shouldBe(realm.x, -1);
}

// The value and the attributes change in one step.
for (let round = 0; round < 40; round++) {
    const realm = createGlobalObject();
    const names = Array.from({ length: 400 }, (_, i) => `v${i}`);
    realm.loadString(`var ${names.join(" = 0, ")} = 0;`);
    const progress = { index: 0, started: 0 };
    const readers = Array.from({ length: 3 }, () => new Thread(() => {
        Atomics.add(progress, "started", 1);
        for (let i; (i = Atomics.load(progress, "index")) < names.length;) {
            const { value, writable } = Object.getOwnPropertyDescriptor(realm, names[i]);
            shouldBe(writable, value === 0);
        }
    }));
    while (Atomics.load(progress, "started") < readers.length) { }
    for (let i = 0; i < names.length; i++) {
        Atomics.store(progress, "index", i);
        for (let spins = i & 31; spins--;)
            Atomics.load(progress, "index");
        Object.defineProperty(realm, names[i], { value: -1, writable: false });
    }
    Atomics.store(progress, "index", names.length);
    for (const reader of readers)
        reader.join();
}
