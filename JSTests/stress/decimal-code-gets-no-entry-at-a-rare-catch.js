//@ requireOptions("--useDecimal=1", "--useConcurrentJIT=0", "--quickDFGTierUpThresholdFactor=0.2", "--quickFTLTierUpThresholdFactor=1", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=100", "--thresholdForOptimizeSoon=100", "--thresholdForFTLOptimizeSoon=10", "--osrExitCountForReoptimization=4")
//@ runDefault
// Only in this mode: others compile again on purpose.
// An entry at a catch slows down the loop around it, and takes a round of compilations.

load("./resources/decimal-rounds.js", "caller relative");

if (!$vm.useFTLJIT())
    quit();

const x = new Decimal(1), turns = testLoopCount * 5, never = 1e9;
function fail(shouldThrow) {
    if (shouldThrow)
        throw new Error;
}
noInline(fail);
const swallow = shouldThrow => { // It is inlined, so there can be no entry.
    try {
        fail(shouldThrow);
    } catch { }
};

const loop = (n, every, body) => `
    let total = x;
    const result = { value: 0, hasEntry: 0, isInFTL: false, inBaseline: 0 };
    for (let i = 1; i <= ${n}; ++i) {
        const throws = !(i % ${every});
        try {
            fail(throws);
        } catch { }
        result.hasEntry = throws & $vm.dfgTrue() | !throws & result.hasEntry;
        ${body}
        total = total.add(x);
        result.inBaseline += !$vm.dfgTrue();
        result.isInFTL = $vm.ftlTrue();
    }`;

function compile(name, body = "", warmUp = [[9, never], [turns, never]], argument = swallow) {
    const run = Function("x", "list", "n", "every", "rare", "call", `// ${name} ${loop("n", "every", body)} return [result, total];`);
    noInline(run);
    const call = (n, every, rare = 0, isRight = () => true) => {
        const seen = { ...run(x, [2, -2], n, every, rare, argument)[0], rounds: roundsOf(run) };
        if (!isRight(seen))
            throw new Error(`${name}: ${JSON.stringify(seen)}`);
    };
    for (const [n, every] of warmUp)
        call(n, every);
    return call;
}

// Baseline code stays for 800 turns to see, after twice as many errors for 1600, and so on up to 6400.
for (const [every, errors] of [[700, 4], [1500, 4 + 8], [6000, 4 + 8 + 16 + 32]]) {
    const run = compile(`every ${every}`);
    run(every * errors - 1, never, 0);
    run(every * errors + 9, every, 0, ({ hasEntry, rounds }) => !hasEntry && !rounds);
    compile(`every ${every} `)(every * (errors + 2) + 9, every, 0, ({ hasEntry, rounds }) => hasEntry && rounds == 1);
}
compile("rarely")(7000 * 99 + 99, 7000, 0, ({ hasEntry, isInFTL, inBaseline, rounds }) => !hasEntry && isInFTL && !rounds && inBaseline > 17000 && inBaseline < 23000);

// Only behind a catch that could have an entry.
compile("inlined", "call(rare & !(i & 255));")(256 * 30, never, 1, ({ inBaseline }) => inBaseline < 30 * 40);

// Nor does it come with the next compilation.
{
    const run = compile("next", "result.value = list[rare & !(i & 511)] % 2;");
    run(3000, 1000);
    run(turns * 2, never, 1, ({ rounds }) => rounds == 1);
    run(1000, 999, 0, ({ hasEntry }) => !hasEntry);
}

// It does if there is no way back into the loop.
{
    const clearStack = depth => depth ? clearStack(depth - 1) + 1 : 0;
    const run = compile("no way back");
    clearStack(100);
    fullGC();
    run(8000 * 3, 8000, 0, ({ hasEntry, rounds }) => hasEntry && rounds == 1);
}

// Or if DFG code has met some errors.
for (const errors of [3, 4]) {
    const run = compile(`${errors} errors`, "", [[9, never], [900, never]]);
    run(100 * errors, 100);
    run(turns, never);
    run(9, 5, 0, ({ hasEntry, rounds }) => hasEntry == (errors == 4) && !rounds);
}

// Or if an exit that counts has led to the error, since a long wait follows.
for (const warmUp of [[[9, never], [900, never]], undefined]) {
    const body = "const isRare = rare & i == 50; try { total = total.add(call[isRare]); } catch { } result.value = isRare & $vm.dfgTrue() | !isRare & result.value;";
    const run = compile(`exit ${!warmUp}`, body, warmUp, [x, null]);
    run(99, never, 1, ({ value }) => !value);
    for (let i = 0; i < 9; ++i)
        run(turns / 5, never, +!warmUp);
    run(99, never, 1, ({ value }) => value);
}

// Without a loop there is little to gain.
{
    function run(x, shouldThrow) {
        try {
            fail(shouldThrow);
        } catch { }
        return x.add(x).isNaN() || $vm.ftlTrue();
    }
    noInline(run);
    for (let i = 0; i < turns && !run(x, false); ++i) { }
    for (let i = 0; i < 50; ++i)
        run(x, true);
    if (!run(x, false) || roundsOf(run))
        throw new Error("no loop");
}

// Global code has no replacement.
for (const [every, isOften] of [[700, true], [7000, false]]) {
    globalThis.given = { every: 1 };
    given.every = never;
    globalThis.begin = shouldBegin => {
        if (shouldBegin)
            given.every = every;
    };
    noInline(begin);
    noDFG(begin);
    const { hasEntry } = loadString(`{ ${loop(turns + every * 9, "given.every", `begin(i == ${turns});`)} result; }`);
    if (hasEntry != isOften)
        throw new Error(`global code: ${every}`);
}
