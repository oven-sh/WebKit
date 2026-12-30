//@ requireOptions("--useDecimal=1", "--useDecimalOperators=1")
//@ defaultRun
//@ run("optimized-bytecode", "--useBytecodeOptimizer=1", "--useConcurrentJIT=0")
//@ runFTLNoCJIT("--useBytecodeOptimizer=1")
//@ run("calls", "--maximumFunctionForCallInlineCandidateBytecodeCostForDFG=0", "--useFTLJIT=0", "--useConcurrentJIT=0")

load("./resources/decimal-operators-after-other-operands.js", "caller relative");

for (const first of kinds) {
    shouldBe(optimized("return a == b", first)(d("1.0"), d("1")), "true", "equal values");
    for (const second of [[d("1"), 1], [1, d("1")], [d("1"), { }], [new Number(1), d("1")]])
        shouldBe(optimized("try { return a + b; } catch (e) { return e.name; }", first)(...second), "TypeError", "a Decimal and something else");
}
