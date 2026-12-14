//@ requireOptions("--useDecimal=1", "--useGC=0", "--quickFTLTierUpThresholdFactor=1", "--maximumExecutionCountsBetweenCheckpointsForUpperTiers=100", "--useConcurrentJIT=0", "--quickDFGTierUpThresholdFactor=0.2", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=100", "--thresholdForOptimizeSoon=100", "--ftlOSREntryRetryThreshold=1")
//@ runDefault
// Only in this mode: others compile again on purpose.
// An exit in a loop leads back to the code that there is, until there have been several.

load("./resources/decimal-rounds.js", "caller relative");

class A { m() { return 1; } }
class B { m() { return 2; } }
const usual = { a: 1, b: 1, c: 1 }, marker = { };
const sum = (a, b) => a + b;
function fail(shouldThrow) {
    if (shouldThrow)
        throw new Error;
}
noInline(fail);
const turns = testLoopCount * 5;
const nothing = () => { };
noInline(nothing);

// What tells the tiers apart is no variable: the DFG code would take it for a constant, and refuse to be entered.
function loop(body) {
    const run = Function("x", "list", "n", "call", `
        let total = x;
        const result = { value: 0, isBack: true, hasLeft: 0, turnsOutside: 0 }, pair = [1, 2];
        for (let i = 0; i < n; ++i) {
            result.isBack = $vm.ftlTrue();
            result.hasLeft |= i == n / 2 + 1 & !result.isBack;
            result.turnsOutside += i > n / 2 & !result.isBack;
            ${body}
            total = total.add(x);
        }
        return [total, result];`);
    noInline(run);
    return (list, limit, call = nothing, n = turns * 2) => {
        const [total, result] = run(new Decimal(1), list, n, call);
        if (total.toString() != n + 1)
            throw new Error(`${body}: ${total}`);
        if ($vm.useFTLJIT() && limit !== undefined && (!result.isBack || roundsOf(run) > limit))
            throw new Error(`${body}: ${result.isBack}, optimized again ${roundsOf(run)} times`);
        return result;
    };
}

const cases = [
    ["result.value = y.m();", new A, new B],
    ["if (y !== marker) result.value = y.a + y.b + y.c;", usual, marker],
    ["result.value = y % 2;", 2, -2],
    ["result.value = pair[y];", 2, -1],
    ["result.value = sum(...y);", [1, 2], Array(20).fill(1)],
    ["try { fail(y); } catch { }", 0, 1],
    ["try { result.value = +new Decimal(y).isNaN(); } catch { }", "1", ""],
];

for (const [body, ...list] of cases) {
    const once = loop(`const y = list[+(i == turns)]; ${body}`);
    if (!once(list, 0).hasLeft)
        throw new Error(`${body}: no exit`);
    once(list, 0); // In the replacement.
}

// One place, a few times.
loop("result.value = list[+(i >= turns & i < turns + 1500 & !(i % 500))] % 2;")([2, -2], 0);

// In an inner loop.
loop("for (let j = 0; j < (i ? 900 : 1); ++j) result.value = list[+(i == 20 & !j)] % 2;")([2, -2], 0, nothing, 30);

// Three places, in turn.
for (const [body, ...list] of cases.slice(1, 4))
    loop([0, 1, 2].map(k => `{ const y = list[+(i > turns / 2 & i % 3072 == ${k * 1024})]; ${body} }`).join(" "))(list, 1);

// Many places, once each.
loop([1, 2, 3, 4, 5, 6, 7].map(k => `if (i == turns + ${k * 1000}) result.value = ${k};`).join(" "))([], 0);

// A loop that is left in its first turn has no entry.
for (const count of [1, 2, 3]) {
    const run = loop(`${"for (;;) break; ".repeat(count)} result.value = list[+(i == turns)] % 2;`);
    for (let i = 0; i < 5; ++i)
        run([2, -2], undefined, nothing, 1);
    run([2, -2], 0);
}

// The catch is in a function that is inlined. Such exits do not count, and the wait is short.
{
    const swallow = shouldThrow => {
        try {
            fail(shouldThrow);
        } catch { }
    };
    const { turnsOutside } = loop("call(!(i & 1023));")([], 0, swallow);
    if ($vm.useFTLJIT() && turnsOutside > 60 * turns / 1024)
        throw new Error(`${turnsOutside} turns are outside`);

    // What is refused first and gets in then does not add up.
    const run = loop("for (;;) break; call(!(i & 255));");
    for (let i = 0; i < 5; ++i)
        run([], undefined, swallow, 2);
    run([], 0, swallow);

    // The DFG code has the time to get out of the inner loop, whenever it is entered.
    loop("for (let j = 0; j < 200; ++j) call(!j & i > n / 4 & !(i & 7));")([], 0, swallow, 1003);
}

// What the DFG code did before does not count.
{
    const run = loop("if (i == list[0]) call(); result.value = list[1 + (i == turns)] % 2;"), list = Array.of(-1, 2, -2);
    run(list, undefined, nothing, 1000);
    list[0] = 5;
    for (let i = 0; i < 6; ++i)
        run(list, undefined, nothing, 10);
    list[0] = -1;
    run(list, 0);
}
