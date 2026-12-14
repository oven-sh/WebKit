//@ requireOptions("--useDecimal=1", "--useGC=0", "--useConcurrentJIT=0", "--quickDFGTierUpThresholdFactor=0.2", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=100", "--thresholdForOptimizeSoon=100")
//@ runDefault
//@ runDefault("--useDecimalReuse=0")
// Only in these modes: others compile again on purpose.
// Code that is entered in a loop learns of its wrong guesses too.

load("./resources/decimal-rounds.js", "caller relative");

class Sub extends Decimal { }
const sub = new Sub(1);

for (const body of [
    "let a = x; for (let i = 0; i < n; ++i) a = (i & 1023) == 5 ? sub : x.add(a); return a;",
    "let a = x; for (let i = 0; i < n; ++i) a = (i & 1023) == 5 ? list[0] : x.add(a); return a;",
    "let a = x; for (let i = 0; i < n; ++i) a = (i & 1023) == 5 ? sub : (i & 1023) == 6 ? x.add(x) : a.add(x); return a;",
    "let a; for (let j = 0; j < n; j += 20) { a = list[0]; for (let i = 0; i < 20; ++i) a = x.add(a); } return a;",
]) {
    const run = Function("x", "sub", "list", "n", body);
    noInline(run);
    run(new Decimal("0.25"), sub, [sub], testLoopCount * 50);
    const compiles = numberOfDFGCompiles(run);
    if (compiles > 3 && compiles < 1000)
        throw new Error(`${body}: compiled ${compiles} times`);
}

// The instruction at which the branches meet is not blamed for it.
{
    const getter = () => $vm.ftlTrue();
    noDFG(getter);
    function run(x, o, n) {
        let a = x, isInlined;
        for (let i = 0; i < n; ++i) {
            if (i & 1023)
                a = x.add(a);
            else
                a = sub;
            isInlined = o.isInlined;
        }
        return isInlined && !a.isNaN();
    }
    noInline(run);
    if (!run(new Decimal(1), Object.defineProperty({ }, "isInlined", { get: getter }), testLoopCount * 50) && $vm.useFTLJIT())
        throw new Error("the access is generic");
}

// Nor is the total, for what that instruction meets.
{
    function run(x, list, n, y) {
        let total = x, count, before;
        y = 1;
        for (let i = 0; i < n * 3; ++i) {
            if (!(i % n))
                before = $vm.heapTotalBytesAllocated();
            y = list[i > n / 2 & (i & 1023) == 1000];
            if (i & 1023)
                total = total.add(x);
            else
                total = x;
            count = y * 2;
        }
        return [$vm.heapTotalBytesAllocated() - before, total, count];
    }
    noInline(run);
    const turns = testLoopCount * 10;
    const [bytes] = run(new Decimal(1), [1, true], turns, "");
    if ($vm.useFTLJIT() && (bytes >= 8 * turns || roundsOf(run) != 1))
        throw new Error(`${bytes} bytes in ${turns} turns, optimized again ${roundsOf(run)} times`);
}

// Errors do not make the call an ordinary one, whose result takes 32 bytes.
for (const [call, good, bad, isBad] of [
    ["new Decimal(y)", "1", "", "i > n / 2 & i < n * 2 & (i & 1023) == 1000"],
    ["x.round(y)", 1, 0.5, "i > n / 2 & i < n * 2 & (i & 1023) == 1000"],
    ["x.add(y)", new Decimal(1), new Intl.Locale("en"), "i == n + 5"],
]) {
    const run = Function("x", "list", "n", `
        let total = x, before;
        for (let i = 0; i < n * 3; ++i) {
            if (!(i % n))
                before = $vm.heapTotalBytesAllocated();
            try {
                if (${call.replace("y", `list[+(${isBad})]`)}.isNaN())
                    break;
            } catch { }
            total = total.add(x);
        }
        return [$vm.heapTotalBytesAllocated() - before, total];`);
    noInline(run);
    const turns = testLoopCount * 10;
    const [bytes] = run(new Decimal(1), [good, bad], turns);
    if ($vm.useFTLJIT() && (bytes >= 8 * turns || roundsOf(run) > 1))
        throw new Error(`${call}: ${bytes} bytes in ${turns} turns, optimized again ${roundsOf(run)} times`);
}
