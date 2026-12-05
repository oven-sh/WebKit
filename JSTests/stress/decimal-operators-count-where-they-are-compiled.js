//@ requireOptions("--useDecimal=1", "--useDecimalOperators=1", "--useConcurrentJIT=0", "--maximumOptimizationCandidateBytecodeCost=1000", "--maximumFTLCandidateBytecodeCost=300", "--thresholdForFTLOptimizeAfterWarmUp=1000")
//@ runDefault
// The limits of size are for what the compilers have to look at.

let numberOfFunctions = 0;
const sum = (terms, result) => Function("a", `const sum = ${"a + ".repeat(terms)}a; return ${result}; // ${numberOfFunctions++}`);

function run(f, operands) {
    noInline(f);
    let result;
    for (let i = 0; i < testLoopCount; ++i)
        result = f(operands[i % operands.length]);
    return result;
}

const isOptimized = (...operands) => run(sum(30, "$vm.dfgTrue()"), operands);
const reachesLastTier = (...operands) => run(sum(10, "$vm.ftlTrue()"), operands);

function isInlined(tier, ...operands) {
    const callee = sum(4, `$vm.${tier}True()`);
    noDFG(callee);
    const caller = Function("callee", `return a => callee(a); // ${numberOfFunctions++}`)(callee);
    if (tier == "dfg")
        noFTL(caller);
    return run(caller, operands);
}

for (const [isOn, check] of [
    [$vm.useDFGJIT(), isOptimized],
    [$vm.useDFGJIT(), isInlined.bind(null, "dfg")],
    [$vm.useFTLJIT(), reachesLastTier],
    [$vm.useFTLJIT(), isInlined.bind(null, "ftl")],
]) {
    if (isOn && (!check(1) || !check({ valueOf: () => 1 }) || check(1, new Decimal(1))))
        throw new Error(check.name);
}

// Nothing has looked at the profiles of a function that has hardly run.
function isInlinedCold(value) {
    const callee = sum(4, "$vm.dfgTrue()");
    const caller = Function("callee", `return box => box && callee(box.value); // ${numberOfFunctions++}`)(callee);
    noFTL(caller);
    for (let i = 0; i < 3; ++i)
        caller({ value });
    run(caller, [null]);
    return caller({ value });
}
if ($vm.useDFGJIT() && (!isInlinedCold(1) || isInlinedCold(new Decimal(1))))
    throw new Error("isInlinedCold");

// What meets Decimals between two tiers is compiled for what it met before.
if ($vm.useFTLJIT()) {
    const f = Function("o", `const a = o.a, sum = ${"a + ".repeat(10)}a; return [sum, $vm.dfgTrue(), $vm.ftlTrue()];`);
    noInline(f);
    while (!f({ a: 1 })[1]) { }
    const decimal = { a: new Decimal(1) };
    f(decimal);
    if (!run(f, [{ a: 1 }])[2])
        throw new Error("not in the last tier");
    const [sum, , isInLastTier] = f(decimal);
    if (isInLastTier || sum != new Decimal(11))
        throw new Error("compiled for Decimals");
    if (run(f, [decimal, { a: 1 }])[2] || numberOfDFGCompiles(f) > 2)
        throw new Error("not settled");
}
