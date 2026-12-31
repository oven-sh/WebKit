//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/rounds.js", "caller relative");

// Each read finds the lock of the write that it lies in. One recompilation deals with them all.
loadString(filled(16, 0).map((_, i) => `const read${i} = a => a[${i}];`).join(""));
for (const read of [i => `a[${i}]`, i => `read${i}(a)`]) {
    const arrays = Array.from({ length: requiredTier < 2 ? 100 : 50000 }, () => filled(16, 0.5)), ones = filled(16, 1.5);
    const add = new Function("sum", "a", "b", ones.map((_, i) => `sum[${i}] = ${read(i)} + b[${i}];`).join("") + "return currentTier();");
    noInline(add);
    new Thread(() => {
        for (const array of arrays)
            add(array, array, ones);
        shouldReachTier("the sum", () => add(filled(16, 0.5), ones, ones));
        assert(reoptimizationRetryCount(add) <= 3, `${reoptimizationRetryCount(add)} recompilations`);
    }).join();
    assert(arrays.every(array => array.every(value => value === 2)));
}
