//@ requireOptions("--useConcurrentJIT=0", "--osrExitCountForReoptimization=2000000000", "--osrExitCountForReoptimizationFromLoop=2000000000", "--useGlobalInliningPlanner=0")
//@ runDefault("--useFTLJIT=0")
//@ runDefault("--thresholdForFTLOptimizeAfterWarmUp=1000")

// An exit ends with a write barrier for each function that was inlined. The one that exits has its frame by then.
if (platformSupportsSamplingProfiler() && $vm.useDFGJIT()) {
    load("./sampling-profiler/samplesWithoutFrames.js", "caller relative");

    const isOptimized = $vm.useFTLJIT() ? "$vm.ftlTrue()" : "$vm.dfgTrue()";
    const caller = new Function(`
        function nothing() { }
        function exits(box) { return box.value + 1; }
        return function caller(box) {
            if (box.isWarmingUp) {
                ${"nothing();".repeat(250)}
            }
            box.isOptimizedBefore = ${isOptimized};
            box.result = exits(box);
            box.isOptimizedAfter = ${isOptimized};
        }`)();
    noInline(caller);

    // A profile reifies names. The first of each kind of function jettisons the code that watches their structure.
    for (const kindOfFunction of [caller, preciseTime, () => { }, Tally.prototype.update])
        kindOfFunction.name;

    const box = { value: 1, result: 0, isWarmingUp: true, isOptimizedBefore: false, isOptimizedAfter: false };
    startSamplingProfiler({ intervalInMicroseconds: 50, recordsSamplesWithoutFrames: true });
    pauseSamplingProfiler();
    for (let i = 0; i < testLoopCount || !box.isOptimizedAfter; i++) {
        if (!(i % 1000))
            failIfOutOfTime(() => "not optimized");
        box.value = i & 1;
        box.isWarmingUp = !!(i & 1);
        caller(box);
    }

    box.isWarmingUp = false;
    box.value = 0.5;
    caller(box);
    new Tally().repeatUntil(tally => tally.withStackIncluding("caller") >= 200 && tally.withTopFrame("exits") > tally.withTopFrame("caller") + tally.withStack("(program)"), sampleOnly(() => {
        for (const end = preciseTime() + 0.002; preciseTime() < end;)
            caller(box);
        assert(box.isOptimizedBefore && !box.isOptimizedAfter, "does not exit");
    }));
}
