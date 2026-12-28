//@ requireOptions("--useDecimal=1", "--useDecimalOperators=1")
//@ defaultRun
//@ run("optimized-bytecode", "--useBytecodeOptimizer=1", "--useConcurrentJIT=0")
//@ runFTLNoCJIT("--useBytecodeOptimizer=1")
//@ run("calls", "--maximumFunctionForCallInlineCandidateBytecodeCostForDFG=0", "--useFTLJIT=0", "--useConcurrentJIT=0")

load("./resources/decimal-operators-after-other-operands.js", "caller relative");

test("if (a >= b) return 'no less'; return 'less'", "less", "less", "less", "less", "less", "no less", "no less");
test("return a == b", "false", "false", "false", "false", "false", "false", "false");
