//@ requireOptions("--useRegExpSampleTimer=0", "--regExpSampleInterval=0.05", "--regExpLinearEngineTimeShare=1")
//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0", "--useRegExpFlatProgram=0")
//@ run("image", "--useRegExpImageMode=1")
//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0")
//@ run("last-turn", "--useRegExpJIT=0", "--maxRegExpStackSize=16384", "--regExpHeadStart=0")

// Backtracking never gets past the first alternative, so each of these matches is ended with the answer of the non-backtracking engine.

load("./resources/regexp-differential.js", "caller relative");

function compareBehind(slow, firstSeed, canGetPast = false) {
    const before = $vm.regExpLinearEngineCounts().answeredByLinearEngine;
    const totals = compareRegExpWithSpecification(firstSeed, 60, undefined, { prefix: slow + "\\b\\B|" });
    const answered = $vm.regExpLinearEngineCounts().answeredByLinearEngine - before;
    if (totals.matched < 200 || totals.compared - totals.matched < 200 || (answered < 2 * totals.compared && !canGetPast))
        throw new Error(JSON.stringify({ ...totals, answered }));
}

// With little memory the first of these is soon given up. The second is always raced.
compareBehind("(?:(?:\\b|\\B|x|){40}){40}", 1);
compareBehind("(?:x|(?=".repeat(6) + "\\b|\\B" + ")){30}".repeat(6), 1000);

// A flat program does get past this one, with its table of failed searches. Either engine can be first.
compareBehind("(?:\\b|\\B|x|){40}", 1, jscOptions().useRegExpFlatProgram);
