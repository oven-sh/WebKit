//@ skip unless $jitTests and supportsJSThreads?
//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--useDollarVM=1", "--useJSThreadInlineJoin=0")
//@ run("default", "--useConcurrentJIT=0")
load("./resources/harness.js", "caller relative");

const closures = [0, 1].map(() => value => value + 1);
function call(closure)
{
    closure(1);
    return $vm.dfgTrue();
}
noInline(call);

function optimizeWith(closure)
{
    for (let calls = 0; !call(closure); ++calls)
        assert(calls < 1e6, "it is not optimized");
}
noDFG(optimizeWith);

// A Thread compiles for both VMs, with its closure inlined.
call(closures[0]);
new Thread(optimizeWith, closures[0]).join();

optimizeWith(closures[1]);
shouldBe(numberOfDFGCompiles(call), 2);
shouldBe(reoptimizationRetryCount(call), 0);
