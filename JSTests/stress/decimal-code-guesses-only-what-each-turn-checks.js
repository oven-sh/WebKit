//@ requireOptions("--useDecimal=1", "--useConcurrentJIT=0", "--maximumInliningDepth=1", "--thresholdForOptimizeAfterWarmUp=200", "--thresholdForOptimizeAfterLongWarmUp=200", "--thresholdForOptimizeSoon=200", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForFTLOptimizeSoon=200")
//@ runDefault
// A variable starts as a Decimal or as null, and the program tells them apart. The code does not leave for that.

load("./resources/decimal-rounds.js", "caller relative");

const x = new Decimal(1), list = new Array(20).fill(x), none = [];
function test(start, body) {
    const isResumed = start === "yield", counts = { entered: 0, ended: 0 };
    const f = (isResumed ? function* () { } : function () { }).constructor("value", "has", "list", "none", "counts",
        `let total = ${start}; const isOptimized = $vm.ftlTrue(); counts.entered += isOptimized; ${body} counts.ended += isOptimized & $vm.ftlTrue(); return total;`);
    noInline(f);
    for (let i = 0; i < testLoopCount; ++i) {
        const value = i & 1 ? x : null, result = f(value, i & 1, list, none, counts);
        if (isResumed) {
            result.next();
            result.next(value);
        }
        if (i < 2)
            edenGC(); // The profile of an argument has the last of them, until a collection takes note.
    }
    if ($vm.useDFGJIT() && $vm.useFTLJIT() && (!counts.entered || counts.entered !== counts.ended))
        throw new Error(`${start}; ${body}: ${counts.ended} of ${counts.entered}`);
}

for (const body of ["for (const y of list) { if (has) total = total.add(y); }", "for (const y of list) total = total ? total.add(y) : y;",
    "for (const y of list) { if (!total) break; total = total.add(y); }", "for (const y of list) { if (total === null) break; total = total.add(y); }",
    "for (let i = 0; i < list.length; ++i) { if (!total) break; total = total.add(list[i]); }",
    "for (let i = 0; i < list.length; ++i) { if (total === null) break; total = total.add(list[i]); }",
    "if (has) total = total.add(total); if (has) total = total.add(total); else has = list.length;",
    "for (let k = 0; k < 2; ++k) { if (has) { for (const y of list) total = total.add(y); } }"]) {
    test("value", body);
    test("yield", body);
}

// Where it has a profile of its own, that says enough.
for (const body of ["for (const y of list) { if (!has) break; total = total.add(y); }", "for (const y of has ? list : none) total = total.add(y);",
    "for (let k = 0; k < 2; ++k) { for (const y of has ? list : none) total = total.add(y); }"])
    test("value", body);

// In a loop that is entered while it runs, and while the variable is null.
for (const body of ["if (i === 3) total = x.add(x); else if (i === 4) total = total.add(x); else if (i === 5) total = null;",
    "if (i === 3) total = x.add(x); if (!total) continue; total = total.add(x); if (i === 5) total = null;"]) {
    const f = Function("x", "total", "n", `for (let i = 0; i < n; ++i) { ${body} } return total;`);
    noInline(f);
    f(x, null, testLoopCount * 20);
    if (roundsOf(f))
        throw new Error(`${body}: compiled again`);
}

// It does not tell them apart, but has no turns for null. That is learned once.
{
    let exits = 0;
    function* twice(list) {
        let total = yield;
        const isOptimized = $vm.ftlTrue();
        for (const y of list)
            total = total.add(y);
        for (const y of list)
            total = total.add(y);
        exits += isOptimized & !$vm.ftlTrue();
    }
    for (let i = 0; i < testLoopCount * 2; ++i) {
        const steps = twice(i & 1 ? list : none);
        steps.next();
        steps.next(i & 1 ? x : null);
    }
    if (exits > jscOptions().osrExitCountForReoptimization + 1)
        throw new Error(`${exits} exits`);
}
