//@ requireOptions("--useJSThreads=1", "--jsThreadCarriers=1", "--jsThreadSpareCarriers=0", "--watchdog=200")
load("./resources/harness.js", "caller relative");

// Together they take three times the limit, and each takes a tenth of it.
const never = { value: 0 };
inParallel(30, () => {
    for (let turn = 0; turn < 20; ++turn) {
        for (const end = preciseTime() + 0.001; preciseTime() < end;);
        Atomics.wait(never, "value", 0, 0.1);
    }
});
