//@ requireOptions("--useDecimal=1", "--useDecimalOperators=1", "--useConcurrentJIT=0", "--useDecimalReuse=0", "--thresholdForFTLOptimizeAfterWarmUp=1000")
//@ runDefault
// Only in this mode: in others the code may not have reached the FTL. An object in each turn takes 32 bytes, and the heap counts in blocks, of up to 64 KB.
// Operators that have met Decimals count as their methods do, also before the function is optimized by itself.

load("./resources/decimal-shared-helpers.js", "caller relative");

for (const [body, expected] of [["return list.reduce(f, x)", "5000.25"], ["return helpers.fold(list, f, x)", "5000.25"], ["return helpers.handsOnLate(list, f, x)", "5000.25"]]) {
    const f = Function("a", "b", `return a + b; // ${++texts}`), run = Function("helpers", "f", `return (list, x) => { ${body} }`)(helpers, f), short = listOf(10), long = listOf(20000);
    noDFG(f);
    noInline(run);
    for (let i = 0; i < testLoopCount / 5; ++i)
        run(short, x);
    const before = $vm.heapTotalBytesAllocated(), result = run(long, x), bytes = $vm.heapTotalBytesAllocated() - before;
    if (String(result) !== expected || bytes >= 8 * long.length)
        throw new Error(`${body}: ${String(result)}, ${bytes} bytes`);
}

// Those that have met other objects do not.
{
    const f = (a, b) => [a + b, $vm.ftlTrue()][1], run = list => [$vm.ftlTrue(), helpers.handsOn(list, f, list)], list = [[1], [2]];
    noDFG(f);
    noInline(run);
    for (let i = 0; i < testLoopCount; ++i)
        run(list);
    if (String(run(list)) !== "true,false")
        throw new Error(`without Decimals: ${run(list)}`);
}
