// The JIT modes of run-jsc-stress-tests set requiredTier, as $vm.currentTier() numbers it. The options cannot stand in for it,
// because the engine may turn a tier off.
globalThis.requiredTier ??= 0;

var tierNames = ["LLInt", "Baseline JIT", "DFG", "FTL"];
var currentTier = $vm.currentTier;

function checkedTier(tier)
{
    if (tier !== (tier & 3))
        throw new Error(`${String(tier)} is not a tier`);
    return tier;
}

// Calls func, which returns the tier that it ended in, until that is the required one. Returns the highest.
var warmUp = (() => {
    // Also without compiler threads, a thread stays in the tier below while another compiles their shared code.
    let secondsForCompiler = 30;
    return (func, calls = 20000) => {
        let highest = checkedTier(func());
        for (let i = 0; i < calls && highest < requiredTier; ++i)
            highest = Math.max(highest, checkedTier(func()));
        for (const deadline = preciseTime() + secondsForCompiler; highest < requiredTier && preciseTime() < deadline;)
            highest = Math.max(highest, checkedTier(func()));
        // The test has failed by now, and only goes on to list its other failures.
        if (highest < requiredTier)
            secondsForCompiler = Math.min(secondsForCompiler, 0.2);
        return highest;
    };
})();

function shouldReachTier(what, func, calls)
{
    const tier = warmUp(func, calls);
    if (tier < requiredTier)
        throw new Error(`${what} stayed in the ${tierNames[tier]}`);
}
