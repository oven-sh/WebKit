//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--useFTLJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--thresholdForJITAfterWarmUp=20", "--thresholdForOptimizeAfterWarmUp=60", "--thresholdForOptimizeAfterLongWarmUp=60", "--thresholdForFTLOptimizeAfterWarmUp=200")
load("./resources/harness.js", "caller relative");

// Every tier stores into a variable of a script without a lock. Once it is read-only, no such store may arrive, not even one that had begun.
const numberOfWriters = 3;
const ways = [
    name => Object.defineProperty(globalThis, name, { value: -1, writable: false }),
    name => Object.defineProperty(globalThis, name, { writable: false }),
];

let optimized = 0;
for (let round = 0; round < 60; round++) {
    const name = `variable${round}`;
    loadString(`var ${name} = 0;`);
    const store = loadString(`(function (value) { "use strict"; for (let i = 0; i < 50; i++) ${name} = value + i; })`);
    noInline(store);
    const progress = { warm: 0 };
    const writers = Array.from({ length: numberOfWriters }, () => new Thread(() => {
        let isWarm = false;
        for (let i = 0; ; i++) {
            try {
                store(i);
            } catch (error) {
                assert(error instanceof TypeError);
                return numberOfDFGCompiles(store) > 0;
            }
            if (!isWarm && (i > 1e5 || numberOfDFGCompiles(store))) {
                isWarm = true;
                Atomics.add(progress, "warm", 1);
            }
        }
    }));
    while (Atomics.load(progress, "warm") < numberOfWriters)
        Atomics.wait(progress, "warm", 0, 0.1);
    ways[round % ways.length](name);
    const value = globalThis[name];
    if (round % ways.length === 0)
        shouldBe(value, -1);
    for (let i = 0; i < 2000; i++)
        shouldBe(globalThis[name], value);
    optimized += writers.filter(writer => writer.join()).length;
    shouldBe(globalThis[name], value);
    shouldBe(Object.getOwnPropertyDescriptor(globalThis, name).writable, false);
}
assert(optimized, "no thread ran optimized code");
