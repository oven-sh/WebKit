//@ runDefault("--forceRegExpLinearEngine=1")
//@ run("no-cache", "--forceRegExpLinearEngine=1", "--regExpLinearCacheSize=0")
//@ run("table", "--forceRegExpLinearEngine=1", "--useRegExpLinearAutomata=0", "--regExpLinearCacheSize=0")
//@ run("small-memory", "--forceRegExpLinearEngine=1", "--useRegExpLinearAutomata=0", "--regExpLinearMemoryLimit=1000")
//@ run("short-turns", "--regExpBacktrackingAllowance=0", "--regExpBacktrackingStepsPerCharacterLog2=0")
//@ run("early-fallback", "--regExpBacktrackingAllowance=-2000000000", "--regExpBacktrackingStepsPerCharacterLog2=16")
//@ run("image", "--useRegExpImageMode=1", "--regExpBacktrackingAllowance=-2000000000", "--regExpBacktrackingStepsPerCharacterLog2=16")
//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0", "--regExpBacktrackingAllowance=-2000000000", "--regExpBacktrackingStepsPerCharacterLog2=16")

load("./resources/regexp-differential.js", "caller relative");

const totals = compareRegExpWithSpecification(1, 5000);
if (totals.matched < 1000 || totals.compared - totals.matched < 1000)
    throw new Error(JSON.stringify(totals));
