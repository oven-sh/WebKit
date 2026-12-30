//@ requireOptions("--useDecimal=1", "--useDecimalOperators=1")
//@ defaultRun
//@ run("optimized-bytecode", "--useBytecodeOptimizer=1", "--useConcurrentJIT=0")
//@ runFTLNoCJIT("--useBytecodeOptimizer=1")
//@ run("calls", "--maximumFunctionForCallInlineCandidateBytecodeCostForDFG=0", "--useFTLJIT=0", "--useConcurrentJIT=0")

load("./resources/decimal-operators-after-other-operands.js", "caller relative");

test("return -a", "-1", "-1.5", "-1.5m", "NaN", "-5", "-7", "-8");
test("const old = a--; return old", "1", "1.5", "1.5m", "NaN", "5", "7", "8");
