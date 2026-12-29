//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useJSThreadsJIT=1", "--jitPolicyScale=0.02")
load("./resources/harness.js", "caller relative");

// Code that is compiled for a running loop is made for the values of its variables. Once it is ready, it keeps them alive no longer, even if its thread does not run to install it.
const rounds = 12;
let kept = 0;
for (let round = 0; round < rounds; round++) {
    const work = loadString(`(function () {
            const list = Array.from({ length: 1000 + ${round} }, () => ({ n: 0 }));
            for (let i = 0; i < ${60 * (round + 1)}; i++)
                list[i].n++;
            return new WeakRef(list);
        })`);
    const reference = work();
    let isAlive = true;
    // The compiler may take its time. Nothing here installs code.
    for (const deadline = preciseTime() + 0.2; isAlive && preciseTime() < deadline;) {
        releaseWeakRefs();
        sleepSeconds(0.002);
        fullGC();
        isAlive = !!reference.deref();
    }
    releaseWeakRefs();
    kept += isAlive;
}
// A stale word of a stack can keep some.
assert(kept <= rounds / 4, `${kept} of ${rounds} arrays were kept`);
