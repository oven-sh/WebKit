//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useJSThreadInlineJoin=0")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// One thread enters the FTL in a loop while another compiles the whole function. Its later calls have to start in that code too.
for (let round = 0; round < 8; ++round) {
    const sum = new Function("list", "end", `// ${round}
        const tier = currentTier();
        let total = 0.5;
        for (let i = 0; i < end; ++i)
            total += list[i & 7];
        list[8] = total;
        return tier;`);
    noInline(sum);
    const threads = 3, arrived = new Int32Array(1);
    inParallel(threads, () => {
        const list = new Float64Array(9).fill(0.25);
        Atomics.add(arrived, 0, 1);
        while (Atomics.load(arrived, 0) < threads) { }
        sum(list, 2);
        sum(list, requiredTier === 3 ? 3e6 : 100);
        shouldReachTier("sum", () => sum(list, 20));
    });
}
