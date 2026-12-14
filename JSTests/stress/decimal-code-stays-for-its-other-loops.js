//@ requireOptions("--useDecimal=1", "--useGC=0", "--useConcurrentJIT=0", "--quickDFGTierUpThresholdFactor=0.2", "--quickFTLTierUpThresholdFactor=1", "--maximumExecutionCountsBetweenCheckpointsForUpperTiers=1000", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=100", "--thresholdForOptimizeSoon=100", "--thresholdForFTLOptimizeSoon=10")
//@ runDefault
//@ runDefault("--usePollingTraps=1")
// Only in these modes: others compile again on purpose.
// Frames that come back to DFG code lose in a loop that is inlined. What they spend in other loops is weighed against that.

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

function compile(name, body) {
    const loop = (variable, n) => `for (let ${variable} = 0; ${variable} < ${n}; ++${variable}) { swallow(rare & ${variable} == 1); total = total.add(x); ${body} }`;
    const run = Function("x", "first", "second", "inlined", "rare", "result", `
        // ${name}
        let total = x;
        ${loop("i", "first")} ${loop("j", "second")}
        result.value = count(inlined);
        result.isOptimized = $vm.dfgTrue();
        result.isInFTL = $vm.ftlTrue();
        return total;`);
    noInline(run);
    const call = (first, second, inlined, rare) => {
        const result = { value: 0, isOptimized: false, isInFTL: false, flips: 0 };
        const total = run(x, first, second, inlined, rare, result).toString();
        if (total != 1 + first + second || result.value != inlined)
            throw new Error(`${name}: ${total}, ${result.value}`);
        return result;
    };
    // The first frame that ends in Baseline code has given up.
    const inTurns = (calls, turnsInLoop, inlined, isRight) => {
        let stayed = 0;
        for (let i = 0; i < calls; ++i)
            stayed += call(i & 1 ? turnsInLoop : 0, i & 1 ? 0 : turnsInLoop, inlined, 1).isOptimized & stayed == i;
        if (!isRight(stayed, roundsOf(run)))
            throw new Error(`${name}: ${stayed} of ${calls} stayed, optimized again ${roundsOf(run)} times`);
    };

    for (let i = 0; i < 9; ++i)
        call(9, 9, 9, 0);
    call(turns, 9, 9, 0);
    for (let i = 0; !call(9, 9, 9, 0).isInFTL; ++i) {
        if (i == 1000)
            throw new Error(`${name}: not in the FTL`);
    }
    return inTurns;
}

const staysFor = (least, most) => (stayed, rounds) => stayed >= least && stayed <= most && rounds;
const stays = (stayed, rounds) => stayed == 40 && !rounds;

// There is a check in 1000 turns. A loop that is left in its first turn has no entry either.
const noEntry = "if (++result.flips & 2) result.value = 2; result.value = 1; for (;;) break; ".repeat(2);
for (const [name, body, turnsInLoop] of [["one loop", "", 3000], ["three loops", noEntry, 1000]]) {
    compile(`${name}, longer`, body)(40, turnsInLoop, 2000, stays);
    compile(`${name}, shorter`, body)(40, turnsInLoop, 6000, staysFor(9, 13));
}

// What they have spent there counts for a while.
{
    const inTurns = compile("credit", "");
    inTurns(40, 3000, 1, stays);
    inTurns(24, 300, 6000, staysFor(12, 16));
}
