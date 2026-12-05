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

// Behind a second shape or callee the code is not generic, so it notices a third.
const closure = () => () => 1;
const replace = (second, third) => (list, isThird) => list[0] = isThird ? third : second;
const read = o => o.value;
noDFG(read);
const constant = { value: 1 };
Object.assign({ value: 1 }, { second: 1, other: 1 }); // So that its structures are not watched.
for (const [body, first, change] of [
    ["total = total.add(x); count += o.value;", { value: 1 }, replace({ second: 1, value: 1 }, { third: 1, value: 1 })],
    ["total = total.add(x); count += read(o);", { value: 1 }, replace({ second: 1, value: 1 }, { third: 1, value: 1 })],
    ["total = total.add(x); count += o();", closure(), replace(() => 2, closure())],
    ["total = total.add(x); count += constant.value;", 0, (list, isThird) => constant[isThird ? "third" : "second"] = 1],
    // The check of x has the origin of the access. Its other uses keep the check of o from being hoisted.
    ["if (i & 1023) total = total.add(x); else total = x; count = o.value;", { value: 1 }, replace({ second: 1, value: 1 }, { third: 1, value: 1 })],
]) {
    const list = [first, first];
    let before;
    const next = i => {
        if (i == testLoopCount * 10)
            change(list, false);
        if (i == testLoopCount * 30) {
            before = reoptimizationRetryCount(sum);
            change(list, true);
        }
        return list[i & 1];
    };
    noInline(next);
    const sum = Function("total", "x", "next", "n", `let count = 0; for (let i = 0; i < n; ++i) { var o = next(i, o, o, o); ${body} } return count + total.isNaN();`);
    noInline(sum);
    sum(new Decimal(1), new Decimal(1), next, testLoopCount * 40);
    if ($vm.useFTLJIT() && reoptimizationRetryCount(sum) == before)
        throw new Error(`${body}: generic`);
}

// One error does not make the call an ordinary one, whose result takes 32 bytes.
for (const [call, good, bad] of [["new Decimal(y)", "1", ""], ["x.round(y)", 1, ""], ["x.add(y)", new Decimal(1), new Intl.Locale("en")]]) {
    const run = Function("x", "list", "n", `
        let total = x, before;
        for (let i = 0; i < n * 3; ++i) {
            if (!(i % n))
                before = $vm.heapTotalBytesAllocated();
            try {
                if (${call.replace("y", "list[+(i == n + 5)]")}.isNaN())
                    break;
            } catch { }
            total = total.add(x);
        }
        return [$vm.heapTotalBytesAllocated() - before, total];`);
    noInline(run);
    const turns = testLoopCount * 10;
    const [bytes] = run(new Decimal(1), [good, bad], turns);
    if ($vm.useFTLJIT() && bytes >= 8 * turns)
        throw new Error(`${call}: ${bytes} bytes in ${turns} turns`);
}
