//@ requireOptions("--useDecimal=1", "--useConcurrentJIT=0", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForFTLOptimizeAfterWarmUp=1000")
//@ runDefault
// Only in this mode: others compile again on purpose.
// Code that is entered in a loop learns of its wrong guesses too.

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
