//@ requireOptions("--useDecimal=1", "--useGC=0", "--useConcurrentJIT=0", "--quickDFGTierUpThresholdFactor=0.2", "--quickFTLTierUpThresholdFactor=1", "--maximumExecutionCountsBetweenCheckpointsForUpperTiers=1000", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=100", "--thresholdForOptimizeSoon=100", "--thresholdForFTLOptimizeSoon=10")
//@ runDefault
//@ runDefault("--usePollingTraps=1")
// Only in these modes: others compile again on purpose.
// A loop that is inlined has no entry, and is slower in DFG code than in a function that Baseline code calls.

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
const loop = (variable, n, body = "", add = "total.add(x)") => `for (let ${variable} = 0; ${variable} < ${n}; ++${variable}) { swallow(rare & ${variable} == 1); total = ${add}; ${body} }`;

function compile(name, loops) {
    const run = Function("x", "first", "second", "inlined", "rare", "result", `
        // ${name}
        let total = x;
        ${loops}
        return total;`);
    noInline(run);
    const call = (first, second, inlined, rare, isRight = () => true) => {
        const result = { value: 0, wasBack: false, isInDFG: 0, isInFTL: false, rounds: 0 };
        run(x, first, second, inlined, rare, result);
        result.rounds = reoptimizationRetryCount(run);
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
// Frames come back in one loop and in another. In the end they stay in Baseline code, also when all is compiled again.
for (const [name, loops] of [
    ["behind", `${loop("i", "first")} ${loop("j", "second")} ${inlined}`],
    ["inside", `${loop("i", "first", inlined)} ${loop("j", "second", inlined)}`],
]) {
    const run = warmUp(compile(`in turns, ${name}`, loops), name == "behind" ? turns : turns / 10), n = name == "behind" ? 3000 : 100;
    const inTurns = calls => {
        let inDFG = 0;
        for (let i = 0; i < calls; ++i)
            inDFG += run(i & 1 ? 60 : 0, i & 1 ? 0 : 60, n, 1).isInDFG;
        return inDFG;
    };
    let inDFG = inTurns(24);
    while (!run(500, 0, 1, 1).rounds && inDFG++ < 20) { }
    for (let i = 0; i < 99 && !run(9, 9, 1, 0).isInDFG; ++i) { }
    run(500, 0, 1, 1);
    run(60, 0, 1, 1, ({ isInDFG }) => !isInDFG); // The wait is as long as without Decimals.
    warmUp(run, 9);
    const inDFGThen = inTurns(6);
    if (inDFG > 9 || inDFGThen)
        throw new Error(`in turns, ${name}: ${inDFG} calls in DFG code, then ${inDFGThen}`);
}

// Not while none has come back.
{
    const run = compile("first call", `${loop("i", "first")} ${loop("j", "second", inlined)}`);
    run(9, 9, 9, 0);
    run(9, 1000, 100, 0);
    run(0, 900, 1, 1, ({ isInFTL, rounds }) => isInFTL && !rounds);
}
{
    const run = compile("first long call", `${loop("i", "first")} ${inlined}`);
    for (let i = 0; i < 99 && !run(9, 0, 9, 0).isInDFG; ++i) { }
    run(9, 0, turns * 2, 0, ({ isInDFG }) => isInDFG);
    run(turns, 0, 9, 1, ({ isInFTL, rounds }) => isInFTL && !rounds);
}

// Nor if they spend more of their time in other loops. One that is left in its first turn has no entry either.
for (const [body, turnsInLoop] of [["", 3000], ["if (++result.rounds & 1) result.value = 2; result.value = 1; for (;;) break; ".repeat(3), 750]]) {
    for (const n of [2000, 6000]) {
        const run = warmUp(compile(`other loop ${n}`, `${loop("i", "first", body)} ${loop("j", "second", body)} ${inlined}`), turns);
        for (let i = 0; i < 40; ++i)
            run(i & 1 ? turnsInLoop : 0, i & 1 ? 0 : turnsInLoop, n, 1);
        run(0, 0, 1, 0, ({ rounds }) => !rounds == n < 3000);
    }
}

// The frame that stays gets out, also if only the FTL inlines what has the Decimals.
const step = (total, x) => total.add(x).subtract(x).add(x).subtract(x).add(x);
for (const add of [undefined, "step(total, x)"])
    warmUp(compile("one frame", `${loop("i", "first", "result.wasBack = $vm.dfgTrue();", add)} ${inlined}`), 9)(500, 0, turns * 2, 1, ({ wasBack, isInDFG, rounds }) => wasBack && !isInDFG && !rounds);
