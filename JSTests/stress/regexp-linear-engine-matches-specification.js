//@ runDefault("--forceRegExpLinearEngine=1")
//@ run("no-cache", "--forceRegExpLinearEngine=1", "--regExpLinearCacheSize=0")
//@ run("table", "--forceRegExpLinearEngine=1", "--useRegExpLinearAutomata=0", "--regExpLinearCacheSize=0")
//@ run("small-memory", "--forceRegExpLinearEngine=1", "--useRegExpLinearAutomata=0", "--regExpLinearMemoryLimit=1000")
//@ run("single-steps", "--forceRegExpLinearEngine=1", "--regExpStepsPerSliceForTesting=1", "--regExpLinearCacheSize=0")
//@ run("table-single-steps", "--forceRegExpLinearEngine=1", "--regExpStepsPerSliceForTesting=1", "--useRegExpLinearAutomata=0")
//@ run("counters", "--forceRegExpLinearEngine=1", "--regExpLinearUnrollingLimit=0")
//@ run("counters-no-memory", "--forceRegExpLinearEngine=1", "--regExpLinearUnrollingLimit=0", "--regExpLinearMemoryLimit=0", "--regExpLinearCacheSize=0")
//@ run("little-unrolling", "--forceRegExpLinearEngine=1", "--regExpLinearUnrollingLimit=8", "--regExpStepsPerSliceForTesting=1")
//@ run("sampled", "--useRegExpSampleTimer=0", "--regExpSampleInterval=0.05", "--regExpLinearEngineTimeShare=1")
//@ run("no-regexp-jit", "--useRegExpSampleTimer=0", "--regExpSampleInterval=0.05", "--regExpLinearEngineTimeShare=1", "--useRegExpJIT=0", "--useRegExpFlatProgram=0")
//@ run("image", "--useRegExpSampleTimer=0", "--regExpSampleInterval=0.05", "--regExpLinearEngineTimeShare=1", "--useRegExpImageMode=1")
//@ run("flat-program", "--useRegExpSampleTimer=0", "--regExpSampleInterval=0.05", "--regExpLinearEngineTimeShare=1", "--useRegExpImageMode=1", "--useRegExpJIT=0")

load("./resources/regexp-differential.js", "caller relative");

for (const [patternCount, hasLargeCounts] of [[5000, false], [2000, true]]) {
    const totals = compareRegExpWithSpecification(1, patternCount, undefined, { hasLargeCounts });
    if (totals.matched < 1000 || totals.compared - totals.matched < 1000)
        throw new Error(JSON.stringify(totals));
}
