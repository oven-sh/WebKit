//@ requireOptions("--useDecimal=1", "--useDecimalLiterals=1", "--useConcurrentJIT=0", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForFTLOptimizeSoon=100")
//@ runDefault
//@ runDefault("--useDecimalReuse=0")
// Only in these modes: in others the code may not have reached the FTL. No result tells whether the compiler knew the function that is
// called, but the number of objects does: one in each turn takes 32 bytes. The heap counts in blocks, of up to 64 KB.

function test(what, body) {
    const run = Function("x", "one", "n", body);
    noInline(run);
    const [x, one] = [new Decimal("19.99"), new Decimal(1)];
    for (let i = 0; i < testLoopCount / 5; ++i)
        run(x, one, 50);
    const turns = 20000;
    const before = $vm.heapTotalBytesAllocated();
    run(x, one, turns);
    const bytes = $vm.heapTotalBytesAllocated() - before;
    if ($vm.useFTLJIT() && bytes >= 8 * turns)
        throw new Error(`${what}: ${bytes} bytes in ${turns} turns`);
}

for (const call of ["abs()", "negate()", "add(x)", "subtract(x)", "multiply(one)", "divide(one)", "remainder(x)", "round(2)", "scale10(0)", "mantissa()"])
    test(call, `let total = x; for (let i = 0; i < n; ++i) total = total.${call}; return total.isNaN();`);

for (const call of ["add", "subtract", "multiply", "divide"])
    test(`an argument of ${call}()`, `let total = x; for (let i = 0; i < n; ++i) total = one.${call}(total); return total.isNaN();`);

for (const literal of ["0.01m", "-0.01m"])
    test(literal, `let total = x; for (let i = 0; i < n; ++i) total = total.add(${literal}); return total.isNaN();`);

for (const call of ["isNaN()", "isFinite()", "exponent()", "compare(x)", "equals(x)", "notEquals(x)", "lessThan(x)", "lessThanOrEqual(x)", "greaterThan(x)",
    "greaterThanOrEqual(x)", "toString()", "toExponential()", "toFixed({ digits: 1 })"])
    test(call, `let value = x, count = 0; for (let i = 0; i < n; ++i) { value = value.negate(); if (value.${call}) ++count; } return count;`);

// It leaves the frame of a closure, or of a call with spread arguments.
for (const call of ["add(total, one)", "pass(add, total, one)"])
    test(call, `const add = (a, b) => a.add(b), pass = globalThis.pass ??= (f, ...rest) => f(...rest); let total = x; for (let i = 0; i < n; ++i) total = ${call}; return total;`);

// An access that has never run ends its branch late, and what only the branch changes becomes a constant at the head of the loop.
for (const variables of ["count = 0, total = x", "total = x, count = 0"])
    test(variables, `let ${variables}; for (let i = 0; i < n; ++i) { total = total.add(one); if (n < 0) { if (one[0]) ++count; } } return total;`);

// A loop that is entered while it runs keeps a branch that was not taken for longer than other code.
for (const [branch, expected] of [["total = total.subtract(x)", turns => turns], ["total = x.multiply(one)", () => 2], ["if (i & 1) total = one; else total = total.negate()", () => 1]]) {
    const run = Function("x", "one", "n", `let total = x; for (let i = 0; i < n; ++i) { total = total.add(one); if (i === n - 1) { ${branch}; } } return total;`);
    const turns = testLoopCount * 200;
    const before = $vm.heapTotalBytesAllocated();
    const total = run(new Decimal(2), new Decimal(1), turns);
    const bytes = $vm.heapTotalBytesAllocated() - before;
    if (total.toString() !== String(expected(turns)))
        throw new Error(`${branch}: ${total.toString()}`);
    if ($vm.useFTLJIT() && bytes >= 8 * turns)
        throw new Error(`${branch}: ${bytes} bytes in ${turns} turns`);
}
