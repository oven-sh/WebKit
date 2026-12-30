//@ requireOptions("--useDecimal=1", "--useGC=0", "--useConcurrentJIT=0", "--quickDFGTierUpThresholdFactor=0.2", "--quickFTLTierUpThresholdFactor=1", "--maximumExecutionCountsBetweenCheckpointsForUpperTiers=100", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=100", "--thresholdForOptimizeSoon=100", "--thresholdForFTLOptimizeSoon=10", "--ftlOSREntryFailureCountForReoptimization=1000")
//@ runDefault
// Only in this mode: others compile again on purpose.
// The entry that DFG code leads back to moves for a frame that does not get to it, whatever other frames do.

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

// Not for one that does, time after time.
{
    const run = warmUp(compile("gets out", nest("call(rare & !j);"), []));
    run(150, 200, 1);
    run(2, 200, 1, ({ inDFG, rounds }) => inDFG && !rounds);
}

// For calls that return from the DFG code.
{
    const run = warmUp(compile("returns", nest("call(rare & !j);"), []));
    for (let i = 0; i < 60; ++i)
        run(1, 200, 1);
    run(1, 200, 1, ({ inDFG, isInFTL, rounds }) => !inDFG && isInFTL && !rounds);
}

// Not if each is another frame.
{
    const run = warmUp(compile("returns from elsewhere", nest("call(rare & !j);"), []));
    const deeper = depth => depth ? deeper(depth - 1) + 1 : run(1, 200, 1) | 0;
    noDFG(deeper);
    for (let i = 60; i; --i)
        deeper(i);
    run(1, 200, 1, ({ inDFG }) => inDFG);
}

// Their returns do not cut the wait short, nor does a loop that is inlined begin it again.
{
    const count = n => {
        let i = 0;
        while (i < n)
            ++i;
        return i;
    };
    noDFG(count);
    const run = warmUp(compile("returns early", `${nest("call(rare & !j);")} result.value = list[0](rare >> 1);`, [count]));
    for (let i = 0; i < 25; ++i)
        run(1, 40, 1);
    run(1, 40, 1, ({ inDFG }) => inDFG);
    for (let i = 0; i < 30; ++i)
        run(1, 200, 201);
    run(1, 200, 1, ({ inDFG, rounds }) => !inDFG && !rounds);
}

// Younger frames come back as well, and return or get in.
for (const outer of [1, 2]) {
    let count = 0;
    const deeper = depth => depth ? deeper(depth - 1) + 1 : run(outer, 60, 1) | 0;
    const recur = j => {
        if (j % 300 == 299)
            deeper(++count % 7);
    };
    noInline(recur);
    noDFG(recur);
    noDFG(deeper);
    const run = warmUp(compile(`younger frames ${outer}`, nest("call(rare & !i & j == 3); list[0](j);"), [recur]));
    run(1, turns, 1, ({ isInFTL, rounds }) => isInFTL && !rounds);
}

// A younger frame has made the entry.
{
    const recur = j => {
        if (j == 2000)
            run(turns / 10, 10);
    };
    noInline(recur);
    noDFG(recur);
    const run = compile("older frame", nest("call(j);"), [], recur);
    run(2, 9);
    run(1, turns, 0, ({ exits, isInFTL, rounds }) => !exits && isInFTL && !rounds);
}

// A replacement that has come since stays.
{
    let recurs = false;
    const recur = j => {
        if (j == 600 && recurs) {
            recurs = false;
            for (let i = 0; i < 200; ++i)
                run(1, 1, 2);
            warmUp(run);
            run(1, 1, 4);
        }
    };
    noInline(recur);
    noDFG(recur);
    const run = warmUp(compile("later replacement", nest("result.value = list[rare & j == 5] % 2; if (rare == 2) result.text = 'a'; if (rare == 4) result.text = 'b'; call(j);"), [2, -2], recur));
    recurs = true;
    run(1, turns * 2, 1, ({ isInFTL, rounds }) => isInFTL && rounds == 1);
    run(1, 1, 0, ({ isInFTL }) => isInFTL);
}

// A request that the outer loop got long ago is none, also behind a miss.
{
    const run = compile("old request", `${loop("h", "rare >> 1", turn("call(!h);"))} ${nest("call(rare & !i & j == inner - 9);")}`, []);
    run(2, 9, 8);
    run(1, turns);
    run(0, 0, 400);
    run(2, 200, 1);
    run(1, 200, 1);
    run(2, 200, 1, ({ inDFG, rounds }) => inDFG < 2 && !rounds);
}

// The entry refuses an argument that the DFG code does not use. It is compiled again at once, but only once.
{
    function run(x, n, first, second) {
        let total = x;
        const result = { value: 0, other: 0, inDFG: 0 };
        for (let i = 0; i < n; ++i) {
            if (result.inDFG == 100 & !result.value) {
                result.value = result.inDFG + first;
                result.other = result.inDFG + second;
            }
            total = total.add(x);
            result.inDFG += $vm.dfgTrue() - $vm.ftlTrue();
        }
        return [result.inDFG, roundsOf(run), total];
    }
    noInline(run);
    const x = new Decimal(1);
    run(x, turns, 1, 1);
    const [inDFG, rounds] = run(x, turns / 5, 0.5, 1), [inDFGThen] = run(x, turns / 5, 1, 0.5);
    if ($vm.useFTLJIT() && (inDFG > 9 || rounds || inDFGThen < 500))
        throw new Error(`arguments: ${inDFG} and ${inDFGThen} turns, optimized again ${rounds} times`);
}
