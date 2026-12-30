//@ skip unless $isFTLPlatform and $jitTests and supportsJSThreads?
//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--useDollarVM=1", "--useFTLJIT=1", "--useConcurrentJIT=0")
//@ run("default")
//@ run("shared", "--forceSharedOptimizedCode=1")
load("./resources/harness.js", "caller relative");

// An inner loop asks for an entry at the outer one, which only the next call gets to. That call compiles the entry alone.
// Later calls all take it, and still have to get FTL code for the whole function.
const DFG = 2, FTL = 3, tiers = new Int32Array(2), currentTier = $vm.currentTier;
let lateEntries = 0;

// The inner loop has to get to the threshold once, but not twice.
for (let length = 1e4; length < 1e6; length += length >> 2) {
    const nested = new Function("end", `// ${length}
        tiers[0] = currentTier();
        for (let row = 0; row < 2; ++row) {
            for (let i = 0; i < row * end; ++i) { }
        }
        tiers[1] = currentTier();`);
    noInline(nested);
    nested(1);
    nested(length);
    if (tiers[1] === FTL)
        break;
    nested(1);
    lateEntries += tiers[0] === DFG && tiers[1] === FTL;
    for (let calls = 0; tiers[0] !== FTL; ++calls) {
        assert(calls < 1e5, "calls keep starting in the DFG");
        nested(1);
    }
}
assert(lateEntries, "no length has left the entry to the next call");
