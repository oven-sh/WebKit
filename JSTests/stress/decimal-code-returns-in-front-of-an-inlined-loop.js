//@ requireOptions("--useDecimal=1", "--useGC=0", "--useConcurrentJIT=0", "--quickDFGTierUpThresholdFactor=0.2", "--quickFTLTierUpThresholdFactor=1", "--maximumExecutionCountsBetweenCheckpointsForUpperTiers=1000", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=100", "--thresholdForOptimizeSoon=100", "--thresholdForFTLOptimizeSoon=10")
//@ runDefault
// Only in this mode: others compile again on purpose.
// A loop that is inlined has no entry, and is slower in DFG code than in a function that Baseline code calls.

load("./resources/decimal-rounds.js", "caller relative");

if (!$vm.useFTLJIT())
    quit();

const x = new Decimal(1), turns = testLoopCount * 5;
function fail(shouldThrow) {
    if (shouldThrow)
        throw new Error;
}
noInline(fail);
const swallow = shouldThrow => { // It is inlined. Exits for exceptions do not count.
    try {
        fail(shouldThrow);
    } catch { }
};
const count = n => {
    let i = 0;
    while (i < n)
        ++i;
    return i;
};
noDFG(count);

const note = "result.isInDFG = $vm.dfgTrue() - $vm.ftlTrue(); result.isInFTL = $vm.ftlTrue();";
const loop = (variable, n, body = "") => `for (let ${variable} = 0; ${variable} < ${n}; ++${variable}) { swallow(rare & ${variable} == 1); total = total.add(x); ${body} }`;

function compile(name, constructor, loops) {
    const run = constructor("x", "first", "second", "inlined", "rare", "result", `
        // ${name}
        let total = x;
        ${loops}
        return total;`);
    noInline(run);
    const call = (first, second, inlined, rare, isRight = () => true) => {
        const result = { value: 0, isInDFG: 0, isInFTL: false, rounds: 0 };
        const value = run(x, first, second, inlined, rare, result);
        while (value.next && !value.next().done) { }
        result.rounds = roundsOf(run);
        if (!isRight(result))
            throw new Error(`${name}: ${JSON.stringify(result)}`);
        return result;
    };
    return call;
}

function warmUp(run, longLoop) {
    for (let i = 0; i < 9; ++i)
        run(9, 9, 9, 0);
    run(longLoop, 9, 9, 0);
    for (let i = 0; i < 1000 && !run(9, 9, 9, 0).isInFTL; ++i) { }
    run(9, 9, 9, 0, ({ isInFTL }) => isInFTL);
    return run;
}

const inlined = `result.value = count(inlined); ${note}`;
for (const longLoop of [9, turns]) {
    // Behind the loop that frames come back in.
    let run = warmUp(compile(`behind ${longLoop}`, Function, `${loop("i", "first")} ${loop("j", "second")} ${inlined}`), longLoop);
    run(0, 60, 5000, 1, ({ isInDFG }) => isInDFG);
    run(0, 60, 5000, 1, ({ isInFTL }) => isInFTL);

    // In it.
    run = warmUp(compile(`inside ${longLoop}`, Function, `${loop("i", "first")} ${loop("j", "second", inlined)}`), longLoop);
    run(0, 60, 50, 1, ({ isInFTL }) => isInFTL);

    // In it, and it has a yield.
    run = warmUp(compile(`yield ${longLoop}`, function* () { }.constructor, `${loop("i", "first")} ${loop("j", "second", `${inlined} if (j == 5 & !rare) yield;`)}`), longLoop);
    run(0, 60, 500, 1, ({ isInFTL }) => isInFTL);

    // There is a copy in a later loop.
    const copy = "for (let k = 0; k < 2; ++k) result.value = count(2);";
    run = warmUp(compile(`copy, behind ${longLoop}`, Function, `${loop("i", "first")} ${loop("j", "second")} ${inlined} ${copy}`), longLoop);
    for (let i = 0; i < 3; ++i)
        run(0, 60, 2000, 1);
    run(0, 60, 2000, 1, ({ isInFTL, rounds }) => isInFTL && !rounds);
    run = warmUp(compile(`copy, inside ${longLoop}`, Function, `${loop("i", "first")} ${loop("j", "second", inlined)} ${copy}`), longLoop);
    run(0, 60, 500, 1, ({ isInFTL }) => isInFTL);
}
