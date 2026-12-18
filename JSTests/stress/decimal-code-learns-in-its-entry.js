//@ requireOptions("--useDecimal=1", "--useGC=0", "--evalThresholdMultiplier=1", "--maximumFunctionForCallInlineCandidateBytecodeCostForDFG=20", "--useConcurrentJIT=0", "--quickDFGTierUpThresholdFactor=0.2", "--quickFTLTierUpThresholdFactor=1", "--maximumExecutionCountsBetweenCheckpointsForUpperTiers=1000", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=100", "--thresholdForOptimizeSoon=100", "--thresholdForFTLOptimizeSoon=10")
//@ runDefault
//@ runDefault("--usePollingTraps=1")
// Only in these modes: others compile again on purpose.
// Code that was entered in a loop can go without a jettison that would tally its exits.

if (!$vm.useFTLJIT())
    quit();

const x = new Decimal(1), list = [2, -2], turns = testLoopCount * 5, period = turns / 4;
const loop = (n, body) => `
    const result = { value: 0, exits: 0, turnsInFTL: 0, isInFTL: false };
    let total = x;
    for (let i = 0; i < ${n}; ++i) {
        result.value = list[+(result.turnsInFTL % period == period - 1)] % 2;
        ${body}
        total = total.add(x);
        result.exits += result.isInFTL & !$vm.ftlTrue();
        result.isInFTL = $vm.ftlTrue();
        result.turnsInFTL += result.isInFTL | result.turnsInFTL % period == period - 1;
    }
    if (total.toString() != 1 + ${n})
        throw new Error(total.toString());
    result;`;

// It ends with its eval.
{
    const [first, second] = [0, 1].map(() => (0, eval)(loop(turns, "")));
    if (first.exits != Math.floor(first.turnsInFTL / period) || !first.exits || second.exits || second.turnsInFTL < period)
        throw new Error(`eval: ${JSON.stringify(first)}, then ${JSON.stringify(second)}`);
}

// Only the FTL inlines the function, and watches the value.
{
    const prototype = { value: 1 };
    globalThis.object = Object.create(prototype);
    globalThis.watched = Function("i", `return object.value ${"+ (i & 3) ".repeat(4)};`);
    globalThis.change = shouldChange => {
        if (shouldChange)
            prototype.value = 2;
    };
    noInline(change);
    noDFG(change);
    const result = loadString(`{ ${loop(turns * 2, "change(result.turnsInFTL == period + 500); result.value = watched(i);")} }`);
    if (result.exits != 2 || result.turnsInFTL < period * 2 || result.value != 14)
        throw new Error(`watchpoint: ${JSON.stringify(result)}`);
}
