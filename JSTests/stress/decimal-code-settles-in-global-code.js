//@ requireOptions("--useDecimal=1", "--useGC=0", "--useConcurrentJIT=0", "--quickDFGTierUpThresholdFactor=0.2", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=1000", "--thresholdForOptimizeSoon=1000")
//@ runDefault
//@ runDefault("--osrExitCountForReoptimization=10", "--osrExitCountForReoptimizationFromLoop=1000")
// Only in these modes: others compile again on purpose.
// Global code gets no replacement. What is entered in its loop goes with the DFG code, or alone. It has learned by then.

function change(options, isRare) {
    if (isRare)
        options.roundingMode = "floor";
}
noInline(change);
noDFG(change);
change({ digits: 1 }, true);

for (const body of [
    "const y = list[+isRare]; if (y !== list[1]) count += y.a + y.b + y.c;",
    "const options = { digits: 1 }; change(options, isRare); count = x.toFixed(options);",
]) {
    loadString(`{
        const list = [{ a: 1, b: 1, c: 1 }, { }], x = new Decimal(1);
        let total = x, count = 0, exits = 0;
        for (let i = 0; i < testLoopCount * 110; ++i) {
            const isRare = (i & 8191) == 8000;
            total = total.add(x);
            ${body}
            exits += isRare & !$vm.ftlTrue();
        }
        if ($vm.useFTLJIT() && exits > 30)
            throw new Error(\`${body}: \${exits} exits\`);
    }`);
}
