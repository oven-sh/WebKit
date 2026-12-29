//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// matchAll() leaves the Thread no lastIndex of its own, which Atomics in optimized code would have to exit for.
const words = new Int32Array(new SharedArrayBuffer(4)), regExp = /o/g;
function loadWord() {
    return Atomics.load(words, 0) + currentTier();
}
noInline(loadWord);

new Thread(() => {
    shouldReachTier("the load", loadWord);
    const retries = reoptimizationRetryCount(loadWord);
    for (let i = 0; i < 1000; ++i) {
        for (const match of "abc".matchAll(regExp)) { }
        loadWord();
    }
    shouldBe(reoptimizationRetryCount(loadWord), retries);
}).join();
