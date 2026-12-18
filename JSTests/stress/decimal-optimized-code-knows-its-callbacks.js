//@ requireOptions("--useDecimal=1", "--useConcurrentJIT=0", "--useDecimalReuse=0", "--thresholdForFTLOptimizeAfterWarmUp=1000")
//@ runDefault
//@ runDefault("--useGlobalInliningPlanner=0")
// Only in these modes: in others the code may not have reached the FTL. An object in each turn takes 32 bytes, and the heap counts in blocks, of up to 64 KB.
// A function that many others call with a function of theirs does not know what it calls. The code that it is a part of does.

load("./resources/decimal-shared-helpers.js", "caller relative");

for (const [body, expected] of [
    ["return list.reduce(@, x)", "5000.25"],
    ["return list.reduce(add, x)", "5000.25"],
    ["let count = 0; list.forEach(y => { count += y.add(y).isNaN(); }); return count", "0"],
    ["return helpers.foldWithCall(list, @, x)", "5000.25"],
    ["return helpers.handsOn(list, @, x)", "5000.25"],
    ["return helpers.handsOnWithMore(list, @, x)", "5000.25"],
    ["return helpers.handsOnLate(list, @, x)", "5000.25"],
    ["return helpers.handsOnLate(list, add, x)", "5000.25"],
    ["return helpers.fold(list, add, x)", "5000.25"],
    ["return helpers.fold(list, list.other, x)", "-4999.75"],
    ["return helpers.fold(list, list.length ? add : subtract, x)", "5000.25"],
    ["return helpers.foldWithMore(list, list.length & 16 ? @ : (a, b) => b.add(a), x)", "5000.25"],
    ["return list.reduceRight(add, x)", "5000.25"],
    ["const f = @; if (list.none) return; return list.reduce(f, x)", "5000.25"],
    ["return list.reduce(list.other, new Decimal(0))", "-5000"],
    ["return list.reduce(@, list.none ?? x)", "5000.25"],
    ["return helpers.fold(list, larger, x)", "5000.25"],
    ["return list.reduce((a, b) => add(a, b), x)", "5000.25"],
]) {
    const run = make(body), short = listOf(10), long = listOf(20000);
    for (let i = 0; i < testLoopCount / 5; ++i)
        run(i & 1 ? short : listOf(16), x);
    const before = $vm.heapTotalBytesAllocated(), result = run(long, x), bytes = $vm.heapTotalBytesAllocated() - before;
    if (String(result) !== expected || bytes >= 8 * long.length)
        throw new Error(`${body}: ${String(result)}, ${bytes} bytes`);
}
