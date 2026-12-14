//@ requireOptions("--useDecimal=1", "--useGC=0", "--useConcurrentJIT=0", "--quickDFGTierUpThresholdFactor=0.2", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=100", "--thresholdForOptimizeSoon=100")
//@ runDefault
// Only in this mode: others compile again on purpose.
// Behind a second shape or callee, code that is entered in a loop is not generic. So it notices a third.

load("./resources/decimal-rounds.js", "caller relative");

const closure = () => () => 1;
const replace = (second, third) => (list, isThird) => list[0] = isThird ? third : second;
const shapes = replace({ second: 1, value: 1 }, { third: 1, value: 1 });
const read = o => o.value, readToo = o => o.value, use = () => { };
noDFG(read);
noDFG(readToo);
noInline(use);
const constant = { value: 1 };
Object.assign({ value: 1 }, { second: 1, other: 1 }); // So that its structures are not watched.

// The other uses of o keep its check from being moved to the variable.
const pick = "var o = next(i, o, o, o);";
const oneLoop = body => `for (let i = 0; i < n; ++i) { ${pick} ${body} }`;
const inInnerLoop = body => `for (let j = 0; j < n; j += 50) { for (let i = j; i < j + 50; ++i) { ${pick} ${body} } }`;
const inOuterLoop = body => `for (let i = 0; i < n; i += 50) { ${pick} for (let j = 0; j < 50; ++j) { ${body} } }`;

for (const [loop, body, first, change] of [
    [oneLoop, "total = total.add(x); count += o.value;", { value: 1 }, shapes],
    [oneLoop, "total = total.add(x); count += read(o);", { value: 1 }, shapes],
    [oneLoop, "total = total.add(x); count += o();", closure(), replace(() => 2, closure())],
    [oneLoop, "total = total.add(x); count += constant.value;", 0, (list, isThird) => constant[isThird ? "third" : "second"] = 1],
    // The check of x has the origin of the access.
    [oneLoop, "if (i & 1023) total = total.add(x); else total = x; count = o.value;", { value: 1 }, shapes],
    // So has that of the result.
    [oneLoop, "total = total.add(x); use(count); count = o.value;", { value: 1 }, replace({ value: "" }, { third: 1, value: 1 })],
    // The DFG code runs the rest of the inner loop, and exits where the code of the FTL did.
    [inInnerLoop, "total = total.add(x); count += o.value;", { value: 1 }, shapes],
    // The check is in front of the inner loop.
    [inOuterLoop, "count += o.value; total = total.add(x);", { value: 1 }, shapes],
    [inOuterLoop, "count += readToo(o); total = total.add(x);", { value: 1 }, shapes],
]) {
    const list = [first, first];
    let before;
    const next = i => {
        if (i == testLoopCount * 5)
            change(list, false);
        if (i == testLoopCount * 15) {
            before = roundsOf(sum);
            change(list, true);
        }
        return list[i & 1];
    };
    noInline(next);
    const sum = Function("total", "x", "next", "n", `let count = 0; ${loop(body)} return count + total.isNaN();`);
    noInline(sum);
    sum(new Decimal(1), new Decimal(1), next, testLoopCount * 20);
    if ($vm.useFTLJIT() && roundsOf(sum) == before)
        throw new Error(`${loop(body)}: generic`);
}
