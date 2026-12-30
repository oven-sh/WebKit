//@ requireOptions("--useDecimal=1", "--useDecimalOperators=1", "--useConcurrentJIT=0", "--maximumOptimizationCandidateBytecodeCost=1000", "--maximumFTLCandidateBytecodeCost=300", "--maximumInliningCallerBytecodeCost=150", "--thresholdForFTLOptimizeAfterWarmUp=1000")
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

function inlines(terms, ...operands) {
    const callee = Function(`return $vm.dfgTrue(); // ${numberOfFunctions++}`);
    noDFG(callee);
    const caller = Function("callee", `return a => { const sum = ${"a + ".repeat(terms)}a; return [$vm.dfgTrue(), callee()]; }; // ${numberOfFunctions++}`)(callee);
    noFTL(caller);
    const [isOptimized, hasInlined] = run(caller, operands);
    if (!isOptimized)
        throw new Error("caller not optimized");
    return hasInlined;
}
// A caller counts a part of it only.
if ($vm.useDFGJIT() && !inlines(3, 1, new Decimal(1)))
    throw new Error("counts too much");

for (const [isOn, check] of [
    [$vm.useDFGJIT(), inlines.bind(null, 8)],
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
    const callee = () => $vm.ftlTrue();
    noDFG(callee);
    const f = Function("callee", `return o => { const a = o.a, sum = ${"a + ".repeat(6)}a; return [sum, $vm.dfgTrue(), $vm.ftlTrue(), callee()]; };`)(callee);
    noInline(f);
    for (let calls = 0; !f({ a: 1 })[1]; ++calls) {
        if (calls === testLoopCount)
            throw new Error("not optimized");
    }
    const decimal = { a: new Decimal(1) };
    f(decimal);
    const [, , hasReachedLastTier, hasInlined] = run(f, [{ a: 1 }]);
    if (!hasReachedLastTier)
        throw new Error("not in the last tier");
    if (!hasInlined)
        throw new Error("counts what it has left out");
    const [sum, , isInLastTier] = f(decimal);
    if (isInLastTier || sum != new Decimal(7))
        throw new Error("compiled for Decimals");
    if (run(f, [decimal, { a: 1 }])[2] || numberOfDFGCompiles(f) > 2)
        throw new Error("not settled");
}
