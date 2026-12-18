//@ requireOptions("--useDecimal=1", "--useConcurrentJIT=0", "--useDecimalReuse=0", "--thresholdForOptimizeAfterWarmUp=200", "--thresholdForOptimizeAfterLongWarmUp=200", "--thresholdForOptimizeSoon=200", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForFTLOptimizeSoon=1000")
//@ runDefault
// Only in this mode: in others the code may not have reached the FTL.
// These tests let null pass. An object in each turn takes 32 bytes, and the heap counts in blocks, of up to 64 KB.

load("./resources/decimal-rounds.js", "caller relative");

if (!$vm.useFTLJIT())
    quit();

const x = new Decimal(1), turns = 20000;
function test(starts, start) {
    const names = starts.map((_, i) => `value${i}`), sum = (total, n) => `for (let i = 0; i < n; ++i) { if (has) total = total.add(x); }`.replaceAll("total", total).replace("< n", `< ${n}`);
    const f = Function(`const shared = (value, has, x) => { let total = value === undefined ? new Decimal(1) : value; if (has) total = total.add(x); return total === null; };
        return (has, x, n, some, ${names}) => { ${starts.map((text, i) => text ? `let total${i} = ${text.replaceAll("@", names[i])}; ${sum(`total${i}`, 3)}` : `shared(${names[i]}, has, x);`).join("")} let total = ${start}; ${sum("total", "n")} return total.isNaN(); }`)();
    noInline(f);
    for (let i = 0; i < testLoopCount * 2; ++i) {
        const value = [x, null, undefined][i % 3];
        f(value !== null, x, 3, i & 1 ? x : undefined, ...starts.map(() => value));
        if (i < 3)
            edenGC(); // The profile of an argument has the last of them, until a collection takes note.
    }
    const before = $vm.heapTotalBytesAllocated();
    f(true, x, turns, x, ...starts.map(() => x));
    const bytes = $vm.heapTotalBytesAllocated() - before;
    if (roundsOf(f) > 2 || bytes >= 8 * turns)
        throw new Error(`${starts}; ${start}: optimized again ${roundsOf(f)} times, ${bytes} bytes`);
}

const wrong = "@ === undefined ? new Decimal(1) : @";
// Two lessons are enough, and they say nothing of a variable that needs no test.
test([wrong, wrong, wrong, wrong], "x");
// One is not held against another test, however often it is inlined.
test([wrong], "some ?? x");
test(["", ""], "some ?? x");
