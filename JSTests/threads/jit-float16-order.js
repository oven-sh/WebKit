//@ skip unless $jitTests and $isFTLPlatform and supportsJSThreads?
//@ run("default", "--useJSThreads=1", "--useJSThreadsJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--useDollarVM=1", "--useFTLJIT=1", "--useConcurrentJIT=0", "--validateDoesGC=0", *WARM_OPTIONS, "-e", "globalThis.requiredTier=3")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// A load of a Float16 is a patchpoint in B3, and must not be hoisted over another of the same element.
const data = new class extends Float16Array { }(new ArrayBuffer(1024));
function read(turns, mask)
{
    let last = 0.5, turn = 0, wentBack = 0;
    do {
        wentBack |= data[0] < last;
        last = data[turn & mask];
    } while (++turn < turns);
    return +currentTier() | wentBack << 2;
}
noInline(read);
data[0] = 0.5;
shouldReachTier("read()", () => read(5, 0));

const state = { isRising: 0, isOver: 0 };
const writer = new Thread(() => {
    while (!Atomics.load(state, "isOver")) {
        if (!Atomics.load(state, "isRising"))
            continue;
        for (let value = 1.5; value < 500; ++value)
            data[0] = value;
        Atomics.store(state, "isRising", 0);
    }
});
let results = 0;
for (const end = preciseTime() + 0.15; preciseTime() < end;) {
    data[0] = 0.5;
    Atomics.store(state, "isRising", 1);
    while (Atomics.load(state, "isRising"))
        results |= read(1000, 0);
}
Atomics.store(state, "isOver", 1);
writer.join();
assert(!(results >> 2), "an older value after a newer one");
