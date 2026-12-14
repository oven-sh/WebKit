//@ requireOptions("--useDecimal=1", "--useConcurrentJIT=0", "--maximumInliningDepth=1", "--thresholdForOptimizeAfterWarmUp=200", "--thresholdForOptimizeAfterLongWarmUp=200", "--thresholdForOptimizeSoon=200", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForFTLOptimizeSoon=200")
//@ runDefault
//@ runDefault("--useDecimalReuse=0")
// Only in these modes: in others the code may not have reached the FTL. One object in each turn takes 32 bytes. The heap counts in blocks, of up to 64 KB.

function test(what, body) {
    const run = Function("x", "one", "n", body);
    noInline(run);
    const [x, one] = [new Decimal("19.99"), new Decimal(1)];
    for (let i = 0; i < testLoopCount / 5; ++i)
        run(x, one, 50);
    const turns = 40000;
    const before = $vm.heapTotalBytesAllocated();
    run(x, one, turns);
    const bytes = $vm.heapTotalBytesAllocated() - before;
    if ($vm.useDFGJIT() && $vm.useFTLJIT() && bytes >= 8 * turns)
        throw new Error(`${what}: ${bytes} bytes in ${turns} turns`);
}

// Something sees the value in one turn.
globalThis.keep = value => { globalThis.kept = value; };
noInline(keep);
for (const body of ["total = total.add(one); if (i === 7) keep(total);", "if (i === 7) keep(total); total = total.add(one);", "total = total.add(one); if (i === 7) other = total;",
    "total = total.add(one); if (i === 7) keep(total); if (i === 9) keep(total);", "total = total.add(one); if (i === 7) { for (let j = 0; j < i; ++j) keep(total); }",
    "const twice = x.add(x); if (i === 7) keep(twice); total = total.add(twice);", "total = total.add(one); keep(i === 7 ? total : 0);",
    "total = total.add(one); if (i & 1) { if (i === 7) keep(total); keep(i); }", "const twice = x.add(x); if (i === 7) keep(twice); if (i === 9) keep(twice);",
    "for (let j = 0; j < 2; ++j) { total = total.add(one); if (i === 7) keep(total); }",
    "if (i === 7) { if (n & 1) keep(total); else { keep(0); keep(total); } } if (i === 9) keep(total); total = total.add(one);"])
    test(body, `let total = x, other = x; for (let i = 0; i < n; ++i) { ${body} } return [total, other];`);

// The value comes out of the frame of a generator, or with what resumes it.
const lists = new Map([50, 40000].map(n => [n, new Array(n).fill(0)]));
globalThis.turns = n => lists.get(n);
const start = new Decimal(1), rounds = 1e6, size = 50, two = 2;
for (const body of ["let total = x; for (let i = 0; i < n; ++i) { total = total.add(one); if (i === 7) yield total; } return total;",
    "let total = x; for (let k = 0; k < 2; ++k) { yield; for (let i = 0; i < n; i += 2) total = total.add(one); if (n < 0) yield; } return total;",
    "let total = yield; for (let i = 0; i < n; ++i) total = total.add(one); return total;",
    "const rows = yield; let total = yield; for (let i = 0; i < n; ++i) total = total.add(one); return total;",
    "let total = yield; for (let i = 0; i < n; ++i) { total = total.add(one); if (i === 7) yield; } return total;",
    "let total = x; for (let k = 0; k < 2; ++k) { yield; for (let i = 0; i < n; ++i) { if (i & 1) total = total.add(one); } if (n < 0) yield; } return total;",
    "let total = start; for (let k = 0; k < rounds; ++k) { for (let i = 0; i < size; ++i) { total = total.add(one); if (!k && i === 7) yield total; } if (k * size >= n) break; } keep(total);",
    "let total = yield; for (let k = 0; k < rounds; ++k) { for (let i = 0; i < two; ++i) total = total.add(one); if (k >= n) break; } return total;",
    "let total = yield; for (const turn of turns(n)) total = total.add(one); return total;",
    "let total = yield; for (let k = 0; k < 2; ++k) { for (let i = 0; i < n; i += 2) total = total.add(one); } return total;"]) {
    globalThis.steps = (function* () { }).constructor("x", "one", "n", body);
    test(body, `for (let all = steps(x, one, n), step = 0; !all.next(step === 1 && ${body.includes("rows")} ? [] : x).done; ++step) { }`);
}

// The variable has been something else, and the loop is entered while it runs.
for (const start of ["total ??= one;", "let other = total; other ??= one; { let total = other; other = null;"]) {
    const run = Function("total", "one", "n", `${start} for (let i = 0; i < n; ++i) total = total.add(one); return total; ${start.includes("{") ? "}" : ""}`);
    const one = new Decimal(1), turns = testLoopCount * 50;
    for (let i = 0; i < 40; ++i)
        run(i & 1 ? one : null, one, 2);
    const before = $vm.heapTotalBytesAllocated();
    run(null, one, turns);
    const bytes = $vm.heapTotalBytesAllocated() - before;
    if ($vm.useDFGJIT() && $vm.useFTLJIT() && bytes >= 8 * turns)
        throw new Error(`${start}: ${bytes} bytes in ${turns} turns`);
}
