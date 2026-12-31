//@ skip unless $jitTests and supportsJSThreads?
//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--useDollarVM=1", "--useConcurrentJIT=0", "--useJSThreadInlineJoin=0", "--jitMemoryReservationSize=268435456", "--zeroExecutableMemoryOnFree=1", "--forceGCSlowPaths=1", "--thresholdForFTLOptimizeAfterWarmUp=1000")
//@ run("default")
//@ run("code-for-each-vm", "--useSharedOptimizedCode=0")
//@ run("ftl", "--useFTLJIT=1", "-e", "requiredTier = 3") if $isFTLPlatform
//@ run("ftl-code-for-each-vm", "--useFTLJIT=1", "--useSharedOptimizedCode=0", "-e", "requiredTier = 3") if $isFTLPlatform
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// Exits take turns, so that each frees the ramp of the one before unless that was kept.
requiredTier ||= 2;
function throwIf(shouldThrow, value)
{
    if (shouldThrow)
        throw value;
}
noInline(throwIf);

const [forHalf, forFull] = ["half", "full"].map(name => Array.from({ length: 20 }, (_, i) => {
    const func = new Function("one", "shouldThrow", `
        try {
            throwIf(shouldThrow, ${i});
        } catch (value) {
            return { value };
        }
        return { value: one - 1 + ${i}, tier: currentTier() }; // ${name}`);
    noInline(func);
    func(1, false);
    return func;
}));

new Thread(() => {
    for (const func of [...forHalf, ...forFull])
        shouldReachTier("it", () => func(1, false).tier);
    for (const functions of [forHalf, forFull]) {
        $vm.fillExecutablePool(functions === forHalf);
        for (let round = 0; round < 4; ++round) {
            functions.forEach((func, i) => {
                shouldBe((i % 2 ? func("1", false) : func(1, true)).value, i);
                // The second exit keeps the ramp or else has the code thrown away, at a poll.
                if (round !== 1)
                    shouldBe(func(1, false).tier === requiredTier, functions === forHalf || !round);
            });
        }
    }
}).join();
