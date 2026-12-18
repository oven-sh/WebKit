//@ requireOptions("--useDecimal=1", "--useGC=0", "--useConcurrentJIT=0", "--quickDFGTierUpThresholdFactor=0.2", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=100", "--thresholdForOptimizeSoon=100")
//@ runDefault
// Only in this mode: others compile at other times.
// A method that only the interpreter has loaded, when the loop in front of it gets hot.

const x = new Decimal(1), turns = testLoopCount * 5;
class Sub extends Decimal { }
class Other {
    toString() { return ""; }
}
const sub = new Sub(1), other = new Other;
function tail(value) {
    "use strict";
    return value.toString();
}
for (const [use, early, usual, notices] of [
    ["result.value = list[i].toString();", [x, x], [x, x], true],
    ["list[i].toString();", [x, x], [x, x], true],
    ["result.value = list[i].add(x.abs());", [x, x], [x, x], true],
    ["result.value = tail(list[i]);", [x, x], [x, x], true],
    ["result.value = list[i].toString();", [other, other], [other, other]],
    ["result.value = list[i].toString();", [sub, sub], [sub, sub]],
    ["result.value = list[i].toString();", [x, x, other], [other, other]],
    ["result.value = list[i].toString();", [x, x, other, other, other], [other, other]],
    ["result.value = list[i].toString();", [x, x, "", ""], ["", x]],
    ["result.value = list[i].toString(x.abs());", [x, x, other], [other, other]],
    ["result.value = [list[i].toString === null, x.toString()];", [x, x, other], [other, other]],
    ["result.value = list[i].toString === null; result.value = x[list.name]();", [x, x, other], [other, other]],
]) {
    const run = Function("x", "n", "list", `
        // ${early.map(value => value.constructor.name)}
        let total = x;
        const result = { value: x, isInFTL: false };
        result.value = "";
        for (let i = 0; i < n; ++i)
            total = total.add(x);
        for (let i = 0; i < list.length; ++i) {
            ${use}
            result.isInFTL = $vm.ftlTrue();
        }
        return result.isInFTL && !total.isNaN();`);
    noInline(run);
    early.name = usual.name = "toString";
    run(x, 5, early);
    if ($vm.useFTLJIT() && (!run(x, turns, usual) || notices && run(x, 5, [x, sub])))
        throw new Error(`cold method: ${use} ${early.map(value => value.constructor.name)}`);
}
