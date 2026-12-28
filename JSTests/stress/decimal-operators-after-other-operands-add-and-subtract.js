//@ requireOptions("--useDecimal=1", "--useDecimalOperators=1")
//@ defaultRun
//@ run("optimized-bytecode", "--useBytecodeOptimizer=1", "--useConcurrentJIT=0")
//@ runFTLNoCJIT("--useBytecodeOptimizer=1")
//@ run("calls", "--maximumFunctionForCallInlineCandidateBytecodeCostForDFG=0", "--useFTLJIT=0", "--useConcurrentJIT=0")

load("./resources/decimal-operators-after-other-operands.js", "caller relative");

test("return a + b", "3", "4", "3.75m", "xy", "12", "9", "12");
test("a -= b; return a", "-1", "-1", "-0.75m", "NaN", "-2", "5", "4");
