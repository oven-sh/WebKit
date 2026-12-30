//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--contendedWritesToStripeMap=1", "--pauseFactorAfterSettlingMap=0")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// A compiler locks a constant whose structure it cannot watch. It must not settle a table, since that allocates in the heap of a running VM.
Object.freeze(new Map);
const map = new Map([[0, 0]]);

inParallel(3, thread => {
    for (let round = 0; round < (requiredTier >= 2 ? testLoopCount / 100 : 1); ++round) {
        const step = new Function("i", `map.delete(-1); map.set(1 + (i & 255), new Array(i & 3 ? 1 : 1100)); return currentTier(); // ${thread} ${round}`);
        for (let i = 0; i < 2000 && step(i) < 2; ++i) { }
    }
});
for (const [key, value] of map)
    assert(!key || value.length === ((key - 1) & 3 ? 1 : 1100));
