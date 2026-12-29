//@ skip unless $jitTests and supportsJSThreads?
//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--useDollarVM=1", "--useConcurrentJIT=0")
//@ run("default")
//@ run("inspectable-from-start", "--forceDebuggerBytecodeGeneration=1")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// Optimized code would not pause.
requiredTier = 2;
function work()
{
    debugger;
    return currentTier();
}
noInline(work);
new Thread(work).join();
shouldReachTier("work", work);

const oldCaller = callee => callee?.();
noInline(oldCaller);
oldCaller();

asyncTestStart(1);
$vm.enableDebuggerModeWhenIdle();
setTimeout(() => {
    if (jscOptions().forceDebuggerBytecodeGeneration)
        shouldBe(warmUp(work), 1);
    const newCallee = new Function("debugger; return currentTier();");
    shouldBe(warmUp(() => oldCaller(newCallee)), 1);
    asyncTestPassed();
});
