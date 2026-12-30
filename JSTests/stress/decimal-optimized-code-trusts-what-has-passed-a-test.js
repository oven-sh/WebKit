//@ requireOptions("--useDecimal=1", "--useConcurrentJIT=0", "--useDecimalReuse=0", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForFTLOptimizeAfterWarmUp=1000")
//@ runDefault
// Only in this mode: in others the code may not have reached the FTL. An object in each turn takes 32 bytes, and the heap counts in blocks, of up to 64 KB.
// What has passed a test is no longer all that its profile says.

if (!$vm.useFTLJIT())
    quit();

const x = new Decimal("19.99"), one = new Decimal(1);
function test(body) {
    const run = Function("x", "one", "n", "none", "some", `${body} return total.isNaN();`), turns = 20000;
    noInline(run);
    for (let i = 0; i < testLoopCount / 5; ++i) {
        run(x, one, 11, undefined, i & 1 ? x : undefined);
        if (i < 2)
            edenGC(); // The profile of an argument has the last of them, until a collection takes note.
    }
    const before = $vm.heapTotalBytesAllocated();
    run(x, one, turns);
    const bytes = $vm.heapTotalBytesAllocated() - before;
    if (bytes >= 8 * turns)
        throw new Error(`${body}: ${bytes} bytes`);
}

for (const start of ["@ ?? x", "@ || x", "@ === undefined ? x : @", "undefined !== @ ? @ : x", "@ != null ? @ : x", "typeof @ === 'object' ? @ : x", "typeof @ === 'undefined' ? x : @", "@ ?? new Decimal(1)", "none ?? @ ?? x"]) {
    for (const value of ["none", "some"])
        test(`let total = ${start.replaceAll("@", value)}; for (let i = 0; i < n; ++i) { if (i >= n >> 20) total = total.add(one); }`);
}
test("let total = x; if (some) { if (n > 5) total = some; } for (let i = 0; i < n; ++i) { if (i >= n >> 20) total = total.add(one); }");
test("let total = none ?? x; if (some) total = none ?? one; for (let i = 0; i < n; ++i) total = total.add(one);");

for (const [conversion, values] of [["typeof v === 'object' ? v : new Decimal(v)", "x, 2"], ["typeof v === 'object' ? v : new Decimal(v)", "'1', 2"], ["typeof v === 'number' ? new Decimal(v) : v", "x, 2"], ["typeof v === 'number' ? new Decimal(v) : v", "x, 2.5"],
    ["typeof v === 'string' ? new Decimal(v) : v", "x, '1'"], ["typeof v === 'number' || typeof v === 'string' ? new Decimal(v) : v", "x, 2, '1', 2"], ["typeof v === 'number' || typeof v === 'string' ? new Decimal(v) : v", "'1', 2"]])
    test(`const values = [${values}]; let total = x; for (let i = 0; i < n; ++i) { const v = values[i & (values.length - 1)]; total = total.add(${conversion}); }`);
