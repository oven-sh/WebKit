//@ requireOptions("--useRegExpSampleTimer=0", "--regExpSampleInterval=0.05", "--regExpLinearEngineTimeShare=1")
//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0")
//@ run("image", "--useRegExpImageMode=1")
//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0")

// Backtracking never gets past the first alternative, so each of these matches is ended with the answer of the non-backtracking engine.

load("./resources/regexp-differential.js", "caller relative");

function compareBehind(slow, firstSeed) {
    const before = $vm.regExpLinearEngineCounts().answeredByLinearEngine;
    const totals = compareRegExpWithSpecification(firstSeed, 60, undefined, { prefix: slow + "\\b\\B|" });
    const answered = $vm.regExpLinearEngineCounts().answeredByLinearEngine - before;
    if (totals.matched < 200 || totals.compared - totals.matched < 200 || answered < 2 * totals.compared)
        throw new Error(JSON.stringify({ ...totals, answered }));
}

// A flat program soon gives the first of these up, and is raced in the second.
compareBehind("(?:\\b|\\B|x|){40}", 1);
compareBehind("(?:x|(?=".repeat(6) + "\\b|\\B" + ")){30}".repeat(6), 1000);
