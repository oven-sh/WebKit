//@ requireOptions("--useDecimal=1", "--watchdog=1000000", "--useConcurrentJIT=0", "--thresholdForFTLOptimizeAfterWarmUp=1000")
//@ runDefault
//@ runDefault("--usePollingTraps=1")
// Not with validateDFGClobberize: the callback enters the VM where nothing else does.

const holder = { total: new Decimal(0) }, amounts = [new Decimal("0.5"), new Decimal("0.25")];

// The trap is handled at the head of the loop, or in the operation.
for (const rest of ["", "text = text.replace('a', 'a');"]) {
    const run = Function("holder", "amounts", "text", "n", `for (let i = 0; i < n; ++i) { holder.total = holder.total.add(amounts[i & 1]); ${rest} } return text;`);
    noInline(run);
    for (let i = 0; i < testLoopCount / 4; ++i)
        run(holder, amounts, "banana", 10);

    for (let i = 0; i < 3; ++i) {
        let kept, expected;
        $vm.callWithWatchdog(() => {
            while (!kept)
                run(holder, amounts, "banana", testLoopCount / 2);
        }, 2, () => {
            kept = holder.total;
            expected = kept.toString();
        });
        if (kept.toString() !== expected)
            throw new Error(`${rest}: expected ${expected} but got ${kept.toString()}`);
    }
}
