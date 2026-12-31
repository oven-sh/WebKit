//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useJSThreadsJIT=1", "--jitPolicyScale=0.02")
load("./resources/harness.js", "caller relative");

// The first few arrays come from malloc(). The frame that has entered the script can have an older word for one of those addresses.
globalThis.firstArrays = Array.from({ length: 32 }, () => []);

// Code that is compiled for a running loop is made for the values of its variables. Once it is ready, it keeps them alive no longer, even if its thread does not run to install it.
const rounds = 12;
for (let round = 0; round < rounds; round++) {
    // If the function died, its compilation would be cancelled.
    globalThis.work = loadString(`(function () {
            const list = Array.from({ length: 1000 + ${round} }, () => ({ n: 0 }));
            for (let i = 0; i < ${60 * (round + 1)}; i++)
                list[i].n++;
            return new WeakRef(list);
        })`);
    // In an entry frame of its own, so that no stale word for the array stays on the stack.
    const reference = loadString("work()");
    let isAlive = true;
    // The compiler may take its time.
    for (const deadline = preciseTime() + 30; isAlive && preciseTime() < deadline;) {
        releaseWeakRefs();
        sleepSeconds(0.002);
        fullGC();
        isAlive = !!reference.deref();
    }
    releaseWeakRefs();
    assert(!isAlive, `the array of round ${round} stays`);
}
