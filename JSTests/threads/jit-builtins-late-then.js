//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--forceGCSlowPaths=1")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// An object gets a `then` between the test of its structure and Promise.resolve(). If the getter runs, the caller sees what it did.
const long = "a".repeat(1 << 22);
for (let round = 0; round < 5; ++round) {
    const calls = new Int32Array(1), shared = { hasBegun: false };
    const resolve = new Function("object", "text", "calls", "result", `
        const index = object.a + text.lastIndexOf("aab");
        const before = calls[0];
        const promise = Promise.resolve(object);
        result.seen = calls[0] + before + index;
        result.promise = promise;
        return currentTier(); // ${round}`);
    noInline(resolve);
    const make = () => ({ a: 1 }), result = { seen: 0, promise: null };
    const addThen = object => Object.defineProperty(object, "then", { get() { ++calls[0]; } });
    addThen(make());
    shouldReachTier("Promise.resolve()", () => resolve(make(), "aaaa", calls, result));

    const object = make();
    const changer = new Thread(() => {
        Atomics.store(shared, "hasBegun", true);
        sleepSeconds(0.001);
        addThen(object);
    });
    while (!Atomics.load(shared, "hasBegun")) { }
    resolve(object, long, calls, result);
    changer.join();
    shouldBe(result.seen, calls[0]);
}
