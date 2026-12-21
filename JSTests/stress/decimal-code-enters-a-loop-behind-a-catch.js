//@ requireOptions("--useDecimal=1")
//@ runDefault("--useGC=0", "--useConcurrentJIT=0", "--validateGraph=1", "--quickDFGTierUpThresholdFactor=0.2", "--quickFTLTierUpThresholdFactor=1", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=100", "--thresholdForOptimizeSoon=100", "--thresholdForFTLOptimizeSoon=10", "--maximumFunctionForCallInlineCandidateBytecodeCostForDFG=80", "--maximumFunctionForCallInlineCandidateBytecodeCostForFTL=170")
//@ defaultRun
// Only a catch leads to the loop. The first mode also tells which code runs.

load("./resources/decimal-rounds.js", "caller relative");

const checksTiers = jscOptions().thresholdForFTLOptimizeSoon == 10 && $vm.useFTLJIT(), x = new Decimal(1), turns = testLoopCount * 3;
function fail(shouldThrow) {
    if (shouldThrow)
        throw "error";
}
noInline(fail);
const swallow = shouldThrow => { // It is inlined. Exits for exceptions do not count.
    try {
        fail(shouldThrow);
    } catch { }
};
const panic = Function("o", `${"o.value = o.value + 1; ".repeat(5)} throw 'error';`); // Only the FTL inlines these.
const step = (total, x) => total.add(x).subtract(x).add(x).subtract(x).add(x);

const loop = (add = "total.add(x)") => `for (let i = 0; i < n; ++i) { swallow(i == rare); total = ${add}; count += error.length + half; result.isInFTL = $vm.ftlTrue(); }`;
for (const [body, value] of [
    [`try { fail(true); } catch (error) { ${loop()} }`, 0],
    [`const error = "error"; try { fail(true); return null; } catch { } ${loop()}`, 0],
    [`const error = "error"; try { panic(result); } catch { } ${loop()}`, 5],
    [`try { fail(true); } catch { try { fail(true); } catch (error) { ${loop()} } }`, 0],
    [`const error = "error"; try { try { fail(true); return null; } finally { ${loop()} } } catch { result.value = 7; }`, 7],
    [`try { fail(true); } catch (error) { const read = () => error; ${loop()} result.value = read().length; }`, 5],
    [`try { fail(true); } catch (error) { for (let j = 0; j < 1; ++j) { ${loop()} } }`, 0],
    [`try { fail(true); } catch (error) { ${loop("step(total, x)")} }`, 0],
    [`try { fail(true); } catch (error) { ${loop().replace("swallow", "try { fail(i == 3); } catch { result.value = 9; } swallow")} }`, 9],
]) {
    const run = Function("x", "n", "rare", "half", `
        let total = x, count = 0;
        const result = { value: 0, isInFTL: false };
        ${body}
        return [total, count, result];`);
    noInline(run);
    const check = (n, rare, isRight = () => true) => {
        const [total, count, result] = run(x, n, rare, 0.5);
        if (total.toString() != n + 1 || count != n * 5.5 || result.value != value)
            throw new Error(`${body}: ${total}, ${count}, ${result.value}`);
        if (checksTiers && !isRight(result))
            throw new Error(`${body}: ${result.isInFTL}, optimized again ${roundsOf(run)} times`);
    };

    // From the DFG code that was kept.
    for (let i = 0; i < 300; ++i)
        check(9, -1);
    const rounds = roundsOf(run);
    check(9, -1, ({ isInFTL }) => isInFTL);
    check(turns, 5, ({ isInFTL }) => isInFTL && roundsOf(run) == rounds);
    check(99, 5, ({ isInFTL }) => isInFTL);
}

// Where the head leads as well, a catch leaves no trace.
{
    const read = key => key ? "text" : 1;
    noInline(read);
    function run(x, n, value, list) {
        try {
            value = read(value);
            fail(value !== 1);
        } catch {
            return null;
        }
        let total = x;
        const result = { sum: 0, isInFTL: false };
        for (let i = 0; i < n; ++i) {
            total = total.add(x);
            result.sum += value;
            value = list[+(i == n - 1)];
            result.isInFTL = $vm.ftlTrue();
        }
        return result.isInFTL && !total.isNaN();
    }
    noInline(run);
    for (let i = 0; i < 60; ++i)
        run(x, 9, i & 1, [1, 2, { }]);
    if (run(x, turns, 0, [1, "text", { }]) && checksTiers)
        throw new Error("the argument can be anything");
}

// Elsewhere it tells what an argument can be.
{
    function run(x, n, rare, given, value) {
        let total = x;
        const result = { sum: 0, isInFTL: false };
        try {
            value = given;
            fail(true);
        } catch {
            for (let i = 0; i < n; ++i) {
                swallow(i == rare);
                total = total.add(x);
                result.sum += value ? 1 : 2;
                result.isInFTL = $vm.ftlTrue();
            }
        }
        return result.isInFTL && !total.isNaN();
    }
    noInline(run);
    for (let i = 0; i < 300; ++i)
        run(x, 9, -1, i & 15 ? "text" : 1);
    run(x, turns, 5, 1);
    if (!run(x, 40, 5, "text") && checksTiers)
        throw new Error("the argument is what it was in one call");
}

// From the DFG code that is all there is.
const [total, isInFTL] = loadString(`{
    const result = { isInFTL: false }, rare = -1, half = 0;
    let total = x, count = 0;
    for (let pass = 0; pass < 22; ++pass) {
        const n = pass == 20 ? turns : 50;
        try {
            fail(true);
        } catch (error) {
            ${loop()}
        }
    }
    [total, result.isInFTL];
}`);
if (total.toString() != turns + 21 * 50 + 1 || checksTiers && !isInFTL)
    throw new Error(`global code: ${total}, ${isInFTL}`);
