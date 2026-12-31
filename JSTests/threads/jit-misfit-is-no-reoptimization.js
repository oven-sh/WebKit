//@ skip unless $jitTests and supportsJSThreads?
//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--useDollarVM=1", "--useJSThreadInlineJoin=0")
//@ run("default", "--useConcurrentJIT=0")
load("./resources/harness.js", "caller relative");

function optimizeWith(func, argument)
{
    for (let calls = 0; !func(argument); ++calls)
        assert(calls < 1e6, "it is not optimized");
}
noDFG(optimizeWith);

// A Thread compiles for both VMs, and the root has to leave that code.
function reoptimizationsOf(statement, [ofThread, ofRoot])
{
    const func = new Function("argument", `${statement}; return $vm.dfgTrue();`);
    noInline(func);
    func(ofThread);
    new Thread(optimizeWith, func, ofThread).join();
    optimizeWith(func, ofRoot);
    shouldBe(numberOfDFGCompiles(func), 2);
    return reoptimizationRetryCount(func);
}

shouldBe(reoptimizationsOf("argument(1)", [0, 1].map(() => value => value + 1)), 0);
shouldBe(reoptimizationsOf("argument.count++", [{ count: 0 }, { other: 0, count: 0 }]), 1);
const counts = { first: 0, second: 0 };
shouldBe(reoptimizationsOf("counts[argument]++", ["first", "second"]), 0);
