//@ requireOptions("--useDecimal=1", "--useDecimalLiterals=1", "--useDecimalOperators=1", "--useConcurrentJIT=0", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForFTLOptimizeSoon=100")
//@ runDefault
//@ runDefault("--useDecimalReuse=0")
// As decimal-optimized-code-makes-no-objects.js.

function test(body) {
    const run = Function("x", "n", "never", `let count = 0, total = x; for (let i = 0; i < n; ++i) { ${body}; } return total.isNaN() + count;`);
    noInline(run);
    const x = 19.99m;
    for (let i = 0; i < testLoopCount / 5; ++i)
        run(x, 50, false);
    const turns = 20000;
    const before = $vm.heapTotalBytesAllocated();
    run(x, turns, false);
    const bytes = $vm.heapTotalBytesAllocated() - before;
    if ($vm.useFTLJIT() && bytes >= 8 * turns)
        throw new Error(`${body}: ${bytes} bytes in ${turns} turns`);
}

for (const operand of ["x + x", "x * 2m", "-x"])
    test(`total = total.add(${operand})`);

for (const statement of ["total = total + x", "total -= x", "total *= 1m", "total /= 1m", "total %= x", "total++", "--total", "total = -total", "if (total > x) total -= x; else total += x"])
    test(statement);

// An operator that has not run is not taken for one on numbers.
for (const branch of ["total = total - x", "total = (total - x) * x", "total = n ? total - x : -x", "total = x * x", "total++", "total = -x", "count += total < x", "if (x == total) ++count", "if (n.never < total) ++count"])
    test(`total = total + x; if (never) { ${branch}; }`);

// The exit behind a call that had only thrown says nothing about the operator that follows.
{
    let hasThrown = 0;
    globalThis.throwsAtFirst = () => {
        if (++hasThrown < testLoopCount * 5)
            throw 0;
        return 1;
    };
    noInline(throwsAtFirst);
    test("if (!i || hasCaught) { try { count = count + throwsAtFirst(); hasCaught = false; } catch { var hasCaught = true; } } total = total + x");
}
