//@ requireOptions("--useDecimal=1", "--useConcurrentJIT=0", "--thresholdForOptimizeAfterWarmUp=200", "--thresholdForOptimizeAfterLongWarmUp=200", "--thresholdForOptimizeSoon=200", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForFTLOptimizeSoon=100", "--quickFTLTierUpThresholdFactor=1", "--ftlOSREntryRetryThreshold=2", "--maximumFunctionForCallInlineCandidateBytecodeCostForDFG=200")
//@ runDefault
//@ runDefault("--usePollingTraps=1")
//@ runDefault("--useBytecodeOptimizer=1")
//@ runDefault("--useOSREntryToDFG=0")
//@ runDefault("--useOSREntryToFTL=0")
// Only in these modes: in others the code may not have reached its tier.
// To leave it does not pay where Baseline code cannot get back into optimized code.

load("./resources/decimal-rounds.js", "caller relative");
load("./resources/decimal-long-loops.js", "caller relative");

if (!jscOptions().useOSREntryToDFG || !jscOptions().useOSREntryToFTL) {
    test(8, "a.add(b)", "for (let i = 0; i < 5; ++i) x = fold(list, f, x); return x;", jscOptions().useOSREntryToFTL ? "12" : "1", "50001");
    quit();
}

test(0, "b", "return fold(list, f, 0);", "1", "1");
test(8, "a.add(b)", "return fold(list, f, x);", "1", "10001", noFTL);
// FTL code without operations on Decimals keeps no way back into the loops.
test(8, "a.add(b)", "for (let i = 0; i < 5; ++i) x = fold(list, f, one); return x;", "12", "10001", (fold, f) => noInline(f));
// Another call has made the entry into the FTL. If it has left it twice at a checkpoint, Baseline code is to stay and learn.
for (const isOdd of [false, true]) {
    let tiers = "", inside = null;
    const note = tier => { if (!tiers.endsWith(tier)) tiers += tier; if (inside) { const call = inside; inside = null; call(); tiers = ""; } }, add = Function("a", "b", `return a.add(b); // ${++texts}`);
    const self = function () { return this; }, next = function () { return this.result; }, [usual, odd] = [{ value: x, done: false }, { done: false, value: x }].map(result => ({ [Symbol.iterator]: self, next, return: self, result }));
    const fold = Function("note", `return (list, f, x) => { for (let i = 0; i < list.length; ++i) { note($vm.dfgTrue() + $vm.ftlTrue()); x = f(x, list[i]); } return x; } // ${++texts}`)(note);
    const run = Function("fold", "add", `return (lists, x, iterables) => { for (let i = 0; i < lists.length; ++i) { const [y] = iterables[i]; x = fold(lists[i], add, x).add(y); } return x; } // ${++texts}`)(fold, add);
    for (const f of [fold, note])
        noDFG(f);
    for (const f of [note, next, run])
        noInline(f);
    for (let i = 0; i < testLoopCount && tiers !== "1"; ++i) {
        tiers = "";
        run([short, short], x, [usual, usual]);
    }
    inside = () => run(new Array(6000).fill(short), x, Array.from({ length: 6000 }, (_, i) => isOdd && (i === 3999 || i === 5999) ? odd : usual));
    run([long, long], x, [usual, usual]);
    if (tiers !== (isOdd ? "12" : "102"))
        throw new Error(`behind another call, ${isOdd}: tiers ${tiers}`);
}
// The sort would start again.
test(8, "a.add(b)", "calls = 0; given = list; [list.length, 1].sort(compare); return calls;", "1", "1", undefined, "let calls = 1, given = []; const compare = (a, b) => { ++calls; fold(given, f, one); return a - b; }; noDFG(compare);");

// The function has FTL code. If that has no way back into the loop, all who call it lose it. A collection takes the way back.
for (const [isShared, collects, expected] of [[true, [false], "stays 0"], [false, [false, true, true, false, true], "leaves 0,leaves 1,leaves 2,leaves 2,stays 2"]]) {
    let least = 0;
    const note = tier => { least = Math.min(least, tier); }, add = Function("a", "b", `return a.add(b); // ${++texts}`), others = isShared ? Array.from({ length: 12 }, (_, i) => Function(`return ${i}`)) : [add];
    const fold = Function("note", `return (list, f, x) => { for (let i = 0; i < list.length; ++i) { note($vm.ftlTrue() ? 2 : +$vm.dfgTrue()); x = f(x, list[i]); } return x; } // ${++texts}`)(note);
    const share = i => fold(short, others[i % others.length], x), warmUp = (f, isDone) => { for (let i = 0; i < testLoopCount * 10 && !isDone(); ++i) f(i); };
    noDFG(warmUp);
    noDFG(share);
    noInline(note);
    share(0);
    const seen = collects.map(collects => {
        const run = Function("fold", "add", "x", `return list => fold(list, add, x); // ${++texts}`)(fold, add, x);
        noInline(run);
        fullGC(); // The next one is far away.
        warmUp(share, () => /FTLFunction/.test($vm.codeBlockFor(fold)));
        warmUp(() => run(short), () => numberOfDFGCompiles(run));
        if (collects)
            fullGC();
        least = 1;
        run(long);
        return `${least ? "stays" : "leaves"} ${roundsOf(fold)}`;
    });
    if (String(seen) !== expected)
        throw new Error(`${isShared}, ${collects}: ${seen}`);
}
