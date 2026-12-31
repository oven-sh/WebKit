//@ skip unless $jitTests and $isFTLPlatform and supportsJSThreads?
//@ run("default", "--useJSThreads=1", "--useJSThreadsJIT=1", "--useFTLJIT=1", "--useDollarVM=1", "--thresholdForFTLOptimizeAfterWarmUp=2000")
load("./resources/harness.js", "caller relative");

// The code for the entry into a running loop is ready, but not installed, when something that it refers to dies. A collection throws it away.
// The loop has to ask for other code. It is global, since the FTL never compiles that from its start, which would also help the loop.
const isCompiling = () => {
    const { JIT } = $vm.helperThreadPoolStatistics();
    return JIT.running || JIT.demand;
};
globalThis.makeMortal = () => Object.assign(Object.create({}), { a: 4 });
globalThis.waitForCompilers = () => {
    for (let looks = 0; looks < 3; looks = isCompiling() ? 0 : looks + 1)
        sleepSeconds(0.001);
};
globalThis.letDie = objects => {
    objects[3] = makeMortal();
    waitForCompilers();
    fullGC();
};
for (const name of ["makeMortal", "waitForCompilers", "letDie"])
    noInline(globalThis[name]);

// The loop asks for its entry after about 4600 turns in the DFG.
for (let turn = 5000; turn < 6500; turn += 50) {
    loadString(`
        {
            const { dfgTrue, ftlTrue } = $vm;
            // A shape for each of several cases. The last one lives only as long as its object.
            const objects = [{ a: 1 }, { b: 1, a: 2 }, { b: 1, c: 1, a: 3 }, makeMortal()];
            let sum = 0, turnsInDFG = 0;
            globalThis.isInFTL = false;
            for (let i = 0; i < 3e6; i++) {
                if (ftlTrue()) {
                    globalThis.isInFTL = true;
                    break;
                }
                sum = (sum + objects[i & 3].a) | 0;
                if (dfgTrue()) {
                    if (++turnsInDFG === ${turn})
                        letDie(objects);
                    // The loop has asked long before. A busy machine may take longer to compile than the loop to end.
                    else if (turnsInDFG === 900000)
                        waitForCompilers();
                }
            }
        }`);
    assert(isInFTL, `the loop whose code died at turn ${turn} stays in the DFG`);
}
