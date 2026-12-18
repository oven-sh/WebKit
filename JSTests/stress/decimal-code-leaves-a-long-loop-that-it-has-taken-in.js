//@ requireOptions("--useDecimal=1", "--useConcurrentJIT=0", "--thresholdForOptimizeAfterWarmUp=200", "--thresholdForOptimizeAfterLongWarmUp=200", "--thresholdForOptimizeSoon=200", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForFTLOptimizeSoon=100", "--quickFTLTierUpThresholdFactor=1", "--ftlOSREntryRetryThreshold=2", "--maximumFunctionForCallInlineCandidateBytecodeCostForDFG=200")
//@ runDefault
//@ runDefault("--usePollingTraps=1")
//@ runDefault("--useBytecodeOptimizer=1")
// Only in these modes: in others the code may not have reached its tier.
// Such a loop has no entry into the FTL. The code of the function that it belongs to has one.

load("./resources/decimal-rounds.js", "caller relative");
load("./resources/decimal-long-loops.js", "caller relative");

for (const padding of [0, 8]) {
    test(padding, "a.add(b)", "return fold(list, f, x);", "10", "10001");
    test(padding, "a.add(b)", "return fold(list, f, fold(list, f, x));", "10", "20001");
    test(padding, "a.add(b)", "return (() => fold(list, f, x))();", "10", "10001");
    test(padding, "a.add(b)", "for (let i = 0; i < 2; ++i) x = x.add(x); return same(number) && fold(list, f, x);", "10", "10004", undefined, "const number = 1, same = y => y;");
    // It comes back in the next turn of a loop of the caller.
    test(padding, "a.add(b)", "for (let i = 0; i < 5; ++i) x = fold(list, f, x); return x;", "102", "50001");
}
// The caller is entered in a loop and never called.
for (const [loops, later, expected] of [
    ["for (let i = 0, list; list = next(); ++i) fold(list, add, x);", long, "0102"],
    // The outermost loop does not come soon.
    ["for (let round = 0; round < 2; ++round) { for (let i = 0, list; list = next(); ++i) fold(list, add, x); }", long.slice(0, 999), "012012"],
    // A catch that has run is a second way into the loop.
    ["for (let i = 0, list; list = next(); ++i) { try { if (!i) throw 0; fold(list, add, x); } catch { } }", long, "0102"],
    ["for (let round = 0; round < 2; ++round) { for (let i = 0, list; list = next(); ++i) { try { if (!i) throw 0; fold(list, add, x); } catch { } } }", long.slice(0, 999), "012010102"],
]) {
    let tiers = "", turns = 0, calls = 0;
    const note = tier => { if (!tiers.endsWith(tier)) tiers += tier; };
    const next = () => !+tiers.at(-1) && ++calls < testLoopCount * 10 ? short : (turns += later.length) <= long.length * 4 ? later : turns = 0;
    const fold = Function("note", `return (list, f, x) => { for (let i = 0; i < list.length; ++i) { note($vm.dfgTrue() + $vm.ftlTrue()); x = f(x, list[i]); } return x; } // ${++texts}`)(note);
    noDFG(fold);
    noInline(note);
    noInline(next);
    Function("next", "fold", "add", `return x => { ${loops} }`)(next, fold, Function("a", "b", `return a.add(b); // ${++texts}`))(x);
    if (tiers !== expected)
        throw new Error(`${loops}; ${later.length}: tiers ${tiers}`);
}
