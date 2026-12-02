//@ requireOptions("--useDecimal=1", "--useDecimalOperators=1", "--useConcurrentJIT=0", "--thresholdForFTLOptimizeAfterWarmUp=1000")
//@ runDefault
// FTL code that is entered in a loop does not take its numbers for Decimals, which the kind of an array tells.

// The compiler leaves the operators alone in a realm that has not made its Decimal yet.
new Decimal(1);

for (const [source, expected] of [["++x", "Int32"], ["--x", "Int32"], ["z = y++, --y, x = z", "Int32"], ["x = x + y", "Int32"], ["x -= y", "Int32"], ["x = x * y", "Int32"],
    ["x = y % z", "Int32"], ["x = -y", "Int32"], ["x = y / z", "Double"]]) {
    // Nothing else in the loop has an operator that a Decimal takes.
    const run = Function("x", "y", "z", "turns", `for (const turn of turns) { ${source}; const array = [x]; if ($vm.ftlTrue()) return $vm.indexingMode(array); }`);
    const kind = run(1, 1, 4, new Uint8Array(testLoopCount * 100));
    if ($vm.useFTLJIT() && kind !== `ArrayWith${expected}`)
        throw new Error(`${source}: ${kind}`);
}
