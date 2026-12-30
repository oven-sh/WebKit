//@ requireOptions("--useDecimal=1")
//@ defaultRun
//@ runDefault("--useConcurrentJIT=0", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--forceGCSlowPaths=1", "--slowPathAllocsBetweenGCs=13", "--scribbleFreeCells=1", "--useDecimalReuse=0")
// The object is made behind the frame of the closure that computes the value, where another call has left its words.

function test() {
    const one = new Decimal(1), kept = [];
    function readsStack() { }
    noInline(readsStack);
    function overwrite(a, b, c, d, e, f, g, h) { readsStack(); }
    const pass = (f, ...rest) => f(...rest);
    for (const call of ["add(total, one)", "pass(add, total, one)", "(() => add(total, one))()", "add.apply(null, [total, one])", "wrap(total, one).value"]) {
        const run = Function("pass", "overwrite", "kept", `return function (total, one, mask) {
            const add = (a, b) => a.add(b), wrap = (a, b) => ({ value: a.add(b) });
            for (let i = 0; i < 8; ++i) {
                const next = ${call};
                overwrite(1.5, 2.5, 3.5, 4.5, 5.5, 6.5, 7.5, 8.5);
                if (mask >> i & 1)
                    kept.push(next);
                total = next;
            }
            overwrite(1, 2, 3, 4, 5, 6, 7, 8);
            return total;
        }`)(pass, overwrite, kept);
        noInline(run);
        for (let i = 0; i < testLoopCount / 5; ++i) {
            const mask = i * i % 7 < 2 ? 0 : 0x91, total = run(one, one, mask);
            if (String(total) !== "9" || String(kept.map(String)) !== (mask ? "2,6,9" : "") || (mask && kept[2] !== total))
                throw new Error(`${call}: ${String(total)}, ${kept.map(String)}`);
            kept.length = 0;
        }
    }
}

// Once a debugger has been there, a collection walks the stack. With assertions on it checks what it finds.
$vm.enableDebuggerModeWhenIdle();
setTimeout(() => {
    $vm.disableDebuggerModeWhenIdle();
    setTimeout(test, 0);
}, 0);
