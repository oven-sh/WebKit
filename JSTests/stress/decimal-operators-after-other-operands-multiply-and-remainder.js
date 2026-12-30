//@ requireOptions("--useDecimal=1", "--useDecimalOperators=1")
//@ defaultRun
//@ run("optimized-bytecode", "--useBytecodeOptimizer=1", "--useConcurrentJIT=0")
//@ runFTLNoCJIT("--useBytecodeOptimizer=1")
//@ run("calls", "--maximumFunctionForCallInlineCandidateBytecodeCostForDFG=0", "--useFTLJIT=0", "--useConcurrentJIT=0")

load("./resources/decimal-operators-after-other-operands.js", "caller relative");

test("const c = a * b; return c", "2", "3.75", "3.375m", "NaN", "35", "14", "32");
test("const c = a % b; return c", "1", "1.5", "1.5m", "NaN", "5", "1", "0");
