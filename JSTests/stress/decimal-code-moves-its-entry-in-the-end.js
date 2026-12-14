//@ requireOptions("--useDecimal=1", "--useGC=0", "--useConcurrentJIT=0", "--quickDFGTierUpThresholdFactor=0.2", "--quickFTLTierUpThresholdFactor=1", "--maximumExecutionCountsBetweenCheckpointsForUpperTiers=100", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=100", "--thresholdForOptimizeSoon=100", "--thresholdForFTLOptimizeSoon=10", "--ftlOSREntryFailureCountForReoptimization=4")
//@ runDefault
// Only in this mode: others compile again on purpose.
// What the misses of an entry add up to, and what a move leaves behind.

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

// Each frame gets in, but late.
{
    const run = warmUp(compile("late", nest("call(rare & !j);"), []));
    run(turns / 200, 400, 1);
    run(2, 400, 1, ({ inDFG, isInFTL, rounds }) => !inDFG && isInFTL && !rounds);
}

// Two loops take turns. It takes ever more misses, and these are no rounds.
{
    const one = (variable, bit) => loop(variable, `(rare == ${bit}) * inner`, turn(`call(!${variable});`));
    const run = compile("in turns", `${one("j", 1)} ${one("k", 2)}`, []);
    for (let i = 0; i < 20; ++i)
        run(0, 9, 1 + (i & 1));
    run(0, turns, 1);
    let moves = 0, wasInDFG = false;
    for (let i = 0; i < 300; ++i) {
        run(0, 400, 1, ({ inDFG }) => (moves += wasInDFG != inDFG > 1, wasInDFG = inDFG > 1, true));
        run(0, 400, 2);
    }
    run(0, 0, 0, ({ rounds }) => moves && moves < 5 && !rounds);
}

// An entry that was made on request came without a replacement.
{
    const run = compile("no replacement", `${loop("h", "rare", turn(""))} ${nest("")}`, []);
    let isInFTL = false;
    const note = seen => (isInFTL = seen.isInFTL, true);
    for (let i = 0; i < 30; ++i)
        run(2, 9, 9);
    for (let i = 0; i < 300 && !isInFTL; ++i)
        run(2, 300, 0, note);
    for (let i = 0; i < 30; ++i)
        run(1, 1, 200);
    run(1, 1, 200, ({ inDFG, rounds }) => !inDFG && !rounds);
}

// The entry that was left does not count when a watchpoint takes it.
{
    const prototype = { value: 1 };
    const run = warmUp(compile("watchpoint", nest("call(rare & !j); result.value = list[0].value;"), [Object.create(prototype)]));
    run(1, turns, 1, ({ isInFTL, rounds }) => isInFTL && !rounds);
    prototype.value = 2;
    run(0, 0, 0, ({ rounds }) => rounds == 2);
}

// Global code has no replacement. The entry moves to and fro, each time later.
function inGlobalCode(name, plan, first, second, isRight) {
    globalThis.given = { plan: plan.map(([m, n, rare]) => ({ m, n, rare })), seen: plan.map(() => ({ exits: 0, inDFG: 0 })) };
    loadString(`{
        // ${name}
        const x = new Decimal(1), list = [2, -2], call = swallow;
        const result = { value: 0, text: "", isOptimized: 0, isInBaseline: 0, wasInBaseline: 0, isInFTL: false, exits: 0, inDFG: 0 };
        let total = x;
        for (let i = 0; i < given.plan.length; ++i) {
            const { m, n, rare } = given.plan[i];
            result.exits = result.inDFG = 0;
            ${loop("j", "m", turn(first))}
            ${loop("k", "n", turn(second))}
            given.seen[i].exits = result.exits;
            given.seen[i].inDFG = result.inDFG;
        }
    }`);
    if ($vm.useFTLJIT() && !isRight(given.seen.slice(-3)))
        throw new Error(`${name}: ${JSON.stringify(given.seen)}`);
}
const start = [[9, 9, 0], [9, 9, 0], [9, 9, 0], [turns, 9, 0]];
inGlobalCode("later", [...start, [0, turns * 2, 1], [turns * 3, 0, 1], [0, 0, 0]], "call(rare & !j);", "call(rare & !k);", ([there, back]) => back.inDFG > there.inDFG * 1.2 && back.inDFG < turns * 3 - 99);

// It has learned what the DFG code has met since the last entry, and not what it met before.
inGlobalCode("learns", [...start, [0, turns * 2, 1], [0, 900, 2], [0, 0, 0]], "", "call(rare == 1 & !k); result.value = list[+(rare && k == 500)] % 2;", ([there, again]) => there.exits == 2 && !again.exits);
inGlobalCode("forgets", [[9, 9, 0], [9, 9, 0], [900, 9, 0], [600, 0, 2], [turns, 9, 0], [0, turns * 2, 1], [0, 0, 0], [900, 0, 2], [0, 0, 0]], "result.value = list[+(rare == 2 & j == 500)] % 2;", "call(rare == 1 & !k); result.value = list[+(rare == 1 & k == 500)] % 2;", ([, again]) => again.exits == 1);
