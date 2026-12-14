//@ runDefault("--forceRegExpLinearEngine=1", "--useRegExpJIT=0")
//@ run("compiled", "--forceRegExpLinearEngine=1", "--thresholdForRegExpLinearJIT=60", "--verifyRegExpJITReads=1")
//@ run("no-cache", "--forceRegExpLinearEngine=1", "--regExpLinearCacheSize=0")
//@ run("no-cache-no-retracing", "--forceRegExpLinearEngine=1", "--regExpLinearCacheSize=0", "--maxRegExpStackSize=0")
//@ run("early-fallback", "--regExpBacktrackingAllowance=0", "--regExpBacktrackingStepsPerCharacterLog2=0")
//@ run("image", "--useRegExpImageMode=1", "--regExpBacktrackingAllowance=-100000")
//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0", "--regExpBacktrackingAllowance=-100000")

load("./resources/regexp-differential.js", "caller relative");

const totals = compareRegExpWithSpecification(1, 200);
if (totals.matched < 1000 || totals.compared - totals.matched < 1000)
    throw new Error(JSON.stringify(totals));
