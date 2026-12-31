//@ skip unless $jitTests and $aot and ["x86_64", "arm64"].include?($architecture)
//@ requireOptions("--useDollarVM=1", "--useConcurrentJIT=0", "--thresholdForOptimizeAfterWarmUp=100000000", "--thresholdForOptimizeAfterLongWarmUp=100000000")
//@ run("without-threads")
//@ run("default", "--useJSThreads=1", "--useJSThreadsJIT=1", "--fireNoThreadsWatchpointAtStart=1")
load("./resources/harness.js", "caller relative");

// With threads Baseline code stores the bits of a profile only if one is missing, which must lose none.
// Here the interpreter sees the operation only with firstOperands.

let serial = 0;
function check(opcode, expression, steps, firstOperands) {
    const func = new Function("runs", "a", "b", `if (runs) globalThis.result = ${expression}; return $vm.baselineJITTrue(); // ${serial++}`);
    if (firstOperands)
        assert(!func(true, ...firstOperands));
    for (let calls = 0; !func(false); ++calls)
        assert(calls < 100000, "not compiled");
    for (const [expected, a, b] of steps) {
        assert(func(true, a, b));
        shouldBe(result, new Function("a", "b", `return ${expression}`)(a, b));
        const actual = $vm.profilesFor(func).split("\n").find(line => line.startsWith(`op_${opcode} `));
        assert(actual.includes(expected), `${actual} lacks ${expected}`);
    }
}

function test() {
    check("div", "a / b", [["Result:<Int32>", 6, 3], ["Result:<NegZeroDouble|NonNegZeroDouble|Int32Overflow|Int52Overflow>", 1, 2]]);
    // The slow path has set some of the bits.
    check("div", "a / b", [["Result:<NonNegZeroDouble>", "1", 2], ["Result:<NegZeroDouble|NonNegZeroDouble|Int32Overflow|Int52Overflow>", 1, 2]]);
    check("mul", "a * b", [["Result:<Int32>", 2, 3], ["Result:<NonNegZeroDouble>", 0.5, 3], ["Result:<NegZeroDouble|NonNegZeroDouble>", -0.5, 0], ["Int52Overflow", 1e30, 3]]);
    check("add", "a + b", [["LHS ObservedType:<Int32|NonNumber>", 1, 2]], ["a", "b"]);
    check("to_number", "+a", [["ObservedType:<>", 1], ["ObservedType:<Number>", 1.5]]);
    check("to_numeric", "a++", [["ObservedType:<Number>", 1.5], ["ObservedType:<Number|NonNumber>", 1n]]);
}

if (globalThis.Thread)
    new Thread(test).join();
else
    test();
