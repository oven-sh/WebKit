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

// Runs until another thread has stopped it three times, with thousands of turns in front of each.
function runUntilStopped(run)
{
    words[last] = 0;
    words[end] = 0x10000;
    const stopper = new Thread(() => {
        for (let stops = 0; stops < 3; ++stops) {
            while (Atomics.load(words, last) >= 0x8000) { }
            while (Atomics.load(words, last) < 0x8000) { }
            new Uint8Array(8).buffer.transfer();
        }
        Atomics.store(words, end, 0);
    });
    run();
    stopper.join();
}

// A throw is no edge of the graph, and the catch comes back through an entry.
function throwsOften(source)
{
    tier = currentTier();
    let sum = 0;
    for (const x of source) {
        try {
            if (!(x & 63))
                throw x;
        } catch {
            continue;
        }
        sum = sum + x | 0;
    }
    return sum;
}
noInline(throwsOften);
words[end] = 100;
for (let i = 0; i < 300; ++i)
    throwsOften(counter);
shouldReachTier("throwsOften", () => (throwsOften(counter), tier));
runUntilStopped(() => throwsOften(counter));

// The catch enters the DFG's code, and that enters the FTL's at the loop.
runUntilStopped(() => loadString(`
    for (let i = 0, sum = 0; words[end]; words[last] = i = i + 1 & 0xffff) {
        try {
            if (!(i & 63))
                throw i;
            sum = sum + i | 0;
        } catch { }
    }`));

// With an entry at the inner loop, the four turns are a loop of their own, which is unrolled.
runUntilStopped(() => {
    let i = 0, sum = 0, round = 0;
    for (;;) {
        sum = sum + i | 0;
        if (++i < 4)
            continue;
        if (!words[end])
            return sum;
        words[last] = round < 100 ? round : words[last] + 1 & 0xffff;
        if (round < 100 && ++round === 5) {
            for (let j = 0; j < 1e6; ++j)
                sum = sum * 31 + j | 0;
        }
        i = 0;
    }
});
