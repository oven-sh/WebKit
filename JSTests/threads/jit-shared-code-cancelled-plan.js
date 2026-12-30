//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useEagerCodeBlockJettisonTiming=0", "--thresholdForFTLOptimizeAfterWarmUp=20000", "--thresholdForFTLOptimizeSoon=20000")
//@ requireOptions("--thresholdForOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=1000", "--thresholdForOptimizeSoon=1000")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// A collection cancels an FTL plan whose DFG code has died. Its claim must not keep the function from being compiled again.
const tier = new Int32Array(1);
function call(f, count) {
    while (count--)
        f(count, tier);
    return tier[0];
}
noInline(call);
noDFG(call);

function waitUntil(isDone, message) {
    for (let looks = 0; !isDone(); ++looks) {
        assert(looks < 500, message);
        sleepSeconds(looks / 2000);
    }
}

function cancelPlanAndAskAgain(_, round) {
    // Each call runs one case, and the compiler is busy with all.
    const cases = Array.from({ length: 32 }, (_, i) => `case ${i}: return ((x & 255) * ${i + round + 1} + folded) % 7 ^ x >> 2;`).join("");
    const [f, invalidate] = new Function(`let folded = 1; return [(x, tier) => { tier[0] = currentTier(); switch (x & 31) { ${cases} } }, () => ++folded];`)();
    noInline(f);
    new Thread(call, f, 1).join();
    const askForFTL = calls => {
        waitUntil(() => call(f, 256) >= 2, "it has not got to the DFG");
        call(f, calls);
    };

    askForFTL(15000);
    invalidate();
    call(f, 1);
    fullGC();
    askForFTL(60000);
    return f;
}

if (requiredTier === 3) {
    const functions = Array.from({ length: 12 }, cancelPlanAndAskAgain);
    // These calls are too few to ask again. A plan that has outlived the collection would need that, so not all have to arrive.
    waitUntil(() => functions.filter(f => call(f, 1) === 3).length >= functions.length / 2, "most have stayed in the DFG");
}
