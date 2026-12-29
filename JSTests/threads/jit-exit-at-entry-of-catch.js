//@ skip unless $jitTests and supportsJSThreads?
//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--useDollarVM=1", "--useConcurrentJIT=0", "--validateSharedAccesses=1")
//@ run("dfg-stays", "-e", "globalThis.tier=2;globalThis.takesExit=false")
//@ run("dfg-exits", "--takeEveryNthExitOfThreads=1", "-e", "globalThis.tier=2;globalThis.takesExit=true")
//@ run("ftl-stays", "--useFTLJIT=1", "--thresholdForFTLOptimizeAfterWarmUp=1000", "-e", "globalThis.tier=3;globalThis.takesExit=false") if $isFTLPlatform
//@ run("ftl-exits", "--useFTLJIT=1", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--takeEveryNthExitOfThreads=1", "-e", "globalThis.tier=3;globalThis.takesExit=true") if $isFTLPlatform

// Optimized code polls when it is entered at a catch, and another thread can invalidate it there.
new Thread(() => { }).join();

function catches(i, currentTier)
{
    const double = i + 0.25, large = 2 ** 40 + i, object = { i };
    const tierOfThrow = currentTier();
    try {
        throw i * 2;
    } catch (thrown) {
        return [tierOfThrow, currentTier(), double, large, object, thrown];
    }
}
noInline(catches);

function test()
{
    let throwsInTier = 0, catchesInTier = 0;
    for (let i = 0; i < 20000; ++i) {
        const [tierOfThrow, tierOfCatch, double, large, object, thrown] = catches(i, $vm.currentTier);
        if (double !== i + 0.25 || large !== 2 ** 40 + i || object.i !== i || thrown !== i * 2)
            throw new Error(`call ${i} has ${[double, large, object.i, thrown]}`);
        throwsInTier += tierOfThrow === tier;
        catchesInTier += tierOfCatch === tier;
    }
    if (!throwsInTier || !catchesInTier !== takesExit)
        throw new Error(`tier ${tier} ran ${throwsInTier} throws and ${catchesInTier} catches`);
}
noDFG(test);
test();
