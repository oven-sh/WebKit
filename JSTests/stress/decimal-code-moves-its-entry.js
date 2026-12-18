//@ requireOptions("--useDecimal=1", "--useGC=0", "--useConcurrentJIT=0", "--quickDFGTierUpThresholdFactor=0.2", "--quickFTLTierUpThresholdFactor=1", "--maximumExecutionCountsBetweenCheckpointsForUpperTiers=100", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=100", "--thresholdForOptimizeSoon=100", "--thresholdForFTLOptimizeSoon=10", "--ftlOSREntryFailureCountForReoptimization=1000")
//@ runDefault
// Only in this mode: others compile again on purpose.
// DFG code leads back to one entry. That moves to the loop that does not end, and has learned.

load("./resources/decimal-rounds.js", "caller relative");

const turns = testLoopCount * 5;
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

// What tells the tiers apart is no variable: the DFG code would take it for a constant, and refuse to be entered.
const turn = body => `{
    ${body}
    total = total.add(x);
    result.isInBaseline = result.isOptimized & !$vm.dfgTrue();
    result.exits += result.isInBaseline & !result.wasInBaseline;
    result.wasInBaseline = result.isInBaseline;
    result.isOptimized |= $vm.dfgTrue();
    result.inDFG += $vm.dfgTrue() - $vm.ftlTrue();
    result.isInFTL = $vm.ftlTrue();
}`;
const loop = (variable, n, body) => `for (let ${variable} = 0; ${variable} < ${n}; ++${variable}) ${body}`;
const nest = body => loop("i", "outer", loop("j", "inner", turn(body)));

function compile(name, loops, list, call = swallow) {
    const run = Function("x", "list", "outer", "inner", "rare", "call", `
        // ${name}
        let total = x;
        const result = { value: 0, text: "", isOptimized: 0, isInBaseline: 0, wasInBaseline: 0, isInFTL: false, exits: 0, inDFG: 0 };
        ${loops}
        return [result, total];`);
    noInline(run);
    const x = new Decimal(1);
    return (outer, inner, rare = 0, isRight = () => true) => {
        const [{ exits, inDFG, isInFTL }] = run(x, list, outer, inner, rare, call), seen = { exits, inDFG, isInFTL, rounds: roundsOf(run) };
        if ($vm.useFTLJIT() && !isRight(seen))
            throw new Error(`${name}: ${JSON.stringify(seen)}`);
    };
}

// The entry is in the outer loop.
function warmUp(run, shortCalls = 1) {
    for (let i = 0; i < shortCalls; ++i)
        run(2, 9);
    run(turns / 10, 10);
    return run;
}

const early = "(i == 1 & j == 5)", later = "(i == 1 & j == 500)", late = "(i == 1 & j == inner - 9)";

// Of the exits of the replacement, which stays.
for (const shortCalls of [1, 50]) {
    const run = warmUp(compile(`after ${shortCalls} calls`, nest(`result.value = list[rare & (${early} | ${late})] % 2;`), [2, -2]), shortCalls);
    run(2, turns, 1, ({ exits, isInFTL, rounds }) => exits == 1 && isInFTL && !rounds);
    run(2, 900, 1, ({ inDFG, isInFTL, rounds }) => !inDFG && isInFTL && !rounds);
}

// Of a shape, which does not make the access generic.
warmUp(compile("shapes", nest(`result.value = list[rare & (${early} + 2 * ${late})].value;`), [{ value: 1 }, { second: 1, value: 1 }, { third: 1, value: 1 }]))(2, turns, 3, ({ exits }) => exits == 2);

// Of what only the DFG code has met.
warmUp(compile("exits of the DFG code", nest(`result.value = list[rare & ${early}] % 2; result.text = list[rare & (${later} | ${late})] % 2;`), [2, -2]))(2, turns, 1, ({ exits, rounds }) => exits == 2 && !rounds);

// The waits end in a loop that is inlined.
{
    const count = n => {
        let i = 0;
        while (i < n)
            ++i;
        return i;
    };
    warmUp(compile("inlined loop", nest(`result.value = list[rare & ${early}] % 2 + call(9);`), [2, -2], count))(2, turns / 5, 1, ({ isInFTL, rounds }) => isInFTL && !rounds);
}

// They do not begin again whenever the DFG code is entered.
warmUp(compile("exceptions", nest("call(rare & (j & 511) == 500);"), []))(1, turns, 1, ({ inDFG, rounds }) => inDFG < turns / 2 && !rounds);

// To the outermost loop that comes round.
{
    const three = (middle, innermost) => loop("i", "outer", loop("j", middle, loop("k", innermost, turn("call(rare & !k & j == (rare >> 1));"))));
    const run = warmUp(compile("long middle loop", three("inner / 3", 60), []));
    run(1, turns / 20, 1, ({ isInFTL }) => isInFTL);
    run(1, 9, 1, ({ inDFG, isInFTL, rounds }) => inDFG && isInFTL && !rounds);
    warmUp(compile("long innermost loop", three(2, "inner"), []))(1, turns, 1, ({ inDFG, rounds }) => inDFG < turns && !rounds);
}

// And back, if the inner loop does not come again.
{
    const run = warmUp(compile("back", loop("i", "outer", `{ ${turn("call(rare == 2 & i == 5);")} if (rare < 2) ${loop("j", "inner", turn("call(rare & j == 5);"))} }`), []));
    run(1, 1, 2);
    run(1, turns, 1, ({ isInFTL, rounds }) => isInFTL && !rounds);
    run(turns * 2, 0, 2, ({ isInFTL }) => isInFTL);
}

// To a loop that follows. The second time a replacement goes that has something to learn.
for (const [event, isReplaced] of [["result.value = list[when] % 2;", true], ["call(when);", false]]) {
    const one = (variable, bit) => loop(variable, "inner", turn(`const when = rare == ${bit} & ${variable} == 5; ${event}`));
    const run = compile(`two loops, ${event}`, `${one("j", 1)} ${one("k", 2)}`, [2, -2]);
    for (let i = 0; i < 20; ++i)
        run(0, 9);
    run(0, turns);
    run(0, turns, 2, ({ isInFTL, rounds }) => isInFTL && !rounds);
    run(0, turns, 1, ({ exits, isInFTL, rounds }) => exits == 1 && isInFTL && rounds == isReplaced);
    run(0, 1, 0, ({ isInFTL }) => isInFTL != isReplaced);
}

// From a loop to one beside it, by way of the loop around them.
{
    const run = compile("side by side", loop("i", "outer", `{ ${loop("j", "inner", turn(""))} ${loop("k", 300, turn("call(rare & !i & k == 5);"))} }`), []);
    run(2, 9);
    run(1, turns);
    run(2, 300, 1, ({ inDFG, isInFTL, rounds }) => inDFG < 300 && isInFTL && !rounds);
}
