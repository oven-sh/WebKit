//@ requireOptions("--useRegExpLinearEngineClock=0")
//@ runDefault("--forceRegExpLinearEngine=1")
//@ run("no-cache", "--forceRegExpLinearEngine=1", "--regExpLinearCacheSize=0")
//@ run("table", "--forceRegExpLinearEngine=1", "--useRegExpLinearAutomata=0", "--regExpLinearCacheSize=0")
//@ run("small-memory", "--forceRegExpLinearEngine=1", "--useRegExpLinearAutomata=0", "--regExpLinearMemoryLimit=1000")
//@ run("single-steps", "--forceRegExpLinearEngine=1", "--regExpStepsPerSliceForTesting=1", "--regExpLinearCacheSize=0")
//@ run("table-single-steps", "--forceRegExpLinearEngine=1", "--regExpStepsPerSliceForTesting=1", "--useRegExpLinearAutomata=0")
//@ run("short-turns", "--regExpStepsPerSliceForTesting=1", "--regExpLinearEngineTimeShare=1")
//@ run("early-fallback", "--regExpStepsPerSliceForTesting=1", "--regExpLinearEngineTimeShare=1000")
//@ run("no-regexp-jit", "--regExpStepsPerSliceForTesting=1", "--regExpLinearEngineTimeShare=1", "--useRegExpJIT=0")
//@ run("image", "--regExpStepsPerSliceForTesting=1", "--regExpLinearEngineTimeShare=1", "--useRegExpImageMode=1")
//@ run("flat-program", "--regExpStepsPerSliceForTesting=1", "--regExpLinearEngineTimeShare=1", "--useRegExpImageMode=1", "--useRegExpJIT=0")

load("./resources/regexp-differential.js", "caller relative");

const totals = compareRegExpWithSpecification(1, 5000);
if (totals.matched < 1000 || totals.compared - totals.matched < 1000)
    throw new Error(JSON.stringify(totals));
