//@ requireOptions("--useJSThreads=1", "--useConcurrentJIT=0", "--validateDoesGC=0", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForFTLOptimizeSoon=1000")
//@ requireOptions("--thresholdForOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=1000", "--thresholdForOptimizeSoon=1000") # The caches have to fill first.
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// Every other turn of these loops ends in code that can also be entered from outside. They still have to poll.
const words = new Int32Array(2), last = 0, end = 1;
const counter = {
    [Symbol.iterator]() { words[last] = 0; return this; },
    next()
    {
        const value = words[last] = words[last] + 1 & 0xffff;
        return { value, done: value >= words[end] };
    },
};

new Thread(() => { }).join();

var tier;
function* yields(source, wanted)
{
    tier = currentTier();
    for (const x of source) {
        if (x & 1)
            continue;
        if (x === wanted)
            yield x;
    }
}

function catches(source, wanted)
{
    tier = currentTier();
    for (const x of source) {
        if (x & 1)
            continue;
        try {
            if (x === wanted)
                throw x;
        } catch { }
    }
}
noInline(catches);

for (const run of [(source, wanted) => Array.from(yields(source, wanted)), catches]) {
    words[end] = 10;
    for (let i = 0; i < 3000; ++i)
        run(counter, 4);
    shouldReachTier(run.name, () => (run(counter, 4), tier));

    words[end] = 0x10000;
    const stopper = new Thread(() => {
        while (Atomics.load(words, last) < 100) { }
        new Uint8Array(8).buffer.transfer(); // This stops the other threads.
        Atomics.store(words, end, 0);
    });
    run(counter, -1);
    stopper.join();
}
