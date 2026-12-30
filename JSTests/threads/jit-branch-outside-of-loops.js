//@ skip unless $isFTLPlatform and $jitTests and supportsJSThreads?
//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--useDollarVM=1", "--useJSThreadInlineJoin=0")
//@ run("default", "--useFTLJIT=1", "--useConcurrentJIT=0", "--thresholdForFTLOptimizeAfterWarmUp=1000")
//@ run("optimized-bytecode", "--useFTLJIT=1", "--useConcurrentJIT=0", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--useBytecodeOptimizer=1")
load("./resources/harness.js", "caller relative");

// A call that the compiling VM has never made is worth an exit only in a loop.
function staysInFTL(body)
{
    const func = new Function(`return function self(isRoot, first, second) { ${body}; return $vm.ftlTrue(); }`)();
    noInline(func);
    const first = new Function(`return 1 // ${body}`), second = new Function(`return 2 // ${body}`);
    function run(isRoot, count)
    {
        let isInFTL;
        while (count--)
            isInFTL = func(isRoot, first, second);
        return isInFTL;
    }
    noDFG(run);
    // Compiling shares the predictions of the root. The Thread has to leave that code, and then compiles for the FTL.
    new Thread(run, false, 1).join();
    while (!numberOfDFGCompiles(func))
        run(true, 1);
    assert(new Thread(run, false, 20000).join());
    assert(run(true, 20000));
    shouldBe(reoptimizationRetryCount(func), 0);
    return numberOfDFGCompiles(func) === 1;
}
noDFG(staysInFTL);

const state = { sum: 0 }, call = "state.sum = isRoot ? first() : second();", loop = "for (let i = 0; i < 2; ++i)";
shouldBe(staysInFTL(`${loop} { } ${call} ${loop} { }`), true);
shouldBe(staysInFTL(`for (const x of [1, 2]) { } ${call}`), true);
shouldBe(staysInFTL(`${loop} ${call}`), false);
shouldBe(staysInFTL(`for (const x of [1, 2]) ${call}`), false);
shouldBe(staysInFTL(`for (const x of [1, 2]) { try { state.sum += x; } catch { } } ${call}`), true);
shouldBe(staysInFTL(`if (!first) return; ${call} self()`), false);
