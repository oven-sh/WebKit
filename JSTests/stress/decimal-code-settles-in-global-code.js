//@ requireOptions("--useDecimal=1", "--useConcurrentJIT=0", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--osrExitCountForReoptimization=10")
//@ runDefault
// Only in this mode: others compile again on purpose.
// Global code gets no replacement, so what is entered in its loop is entered again until it has exited too often. It has learned by then.

{
    const list = [{ a: 1, b: 1, c: 1 }, { }], x = new Decimal(1);
    let total = x, count = 0, exits = 0;
    for (let i = 0; i < testLoopCount * 110; ++i) {
        const isRare = (i & 8191) == 8000, y = list[+isRare];
        exits += isRare & !$vm.ftlTrue();
        total = total.add(x);
        if (y !== list[1])
            count += y.a + y.b + y.c;
    }
    if ($vm.useFTLJIT() && exits > 30)
        throw new Error(`${exits} exits`);
}
