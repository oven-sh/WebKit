//@ skip unless $hostOS == "linux" or ($hostOS == "darwin" and $architecture == "arm64")
//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useJSThreadInlineJoin=0", "--usePatchedInvalidationPoints=1")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

assert($vm.patchesInvalidationPoints());

// Threads are running the code while it is patched. None that sees the flag still uses the folded value.
for (let round = 0; round < Math.min(testLoopCount, 10); ++round) {
    const { watch, change } = new Function(`
        let folded = 1; // ${round}
        return {
            watch(flag, turns) {
                let stale = 0;
                for (let i = 0; i < turns; ++i)
                    stale |= Atomics.load(flag, 0) & folded;
                return stale ? -1 : currentTier();
            },
            change() { folded = 0; },
        };`)();
    noInline(watch);
    const flag = new Int32Array(1);
    const state = { ready: 0 };
    const threads = Array.from({ length: 3 }, () => new Thread(() => {
        try {
            shouldReachTier("the loop", () => watch(flag, 2));
        } finally {
            Atomics.add(state, "ready", 1);
            Atomics.notify(state, "ready");
        }
        for (let isLast = false; !isLast;) {
            isLast = Atomics.load(flag, 0);
            assert(watch(flag, 1000) >= 0, "the old value was used behind the flag");
        }
    }));
    for (let ready; (ready = Atomics.load(state, "ready")) < threads.length;)
        Atomics.wait(state, "ready", ready);
    change();
    Atomics.store(flag, 0, 1);
    threads.forEach(thread => thread.join());
}
