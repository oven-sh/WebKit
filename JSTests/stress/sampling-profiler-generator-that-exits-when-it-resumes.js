//@ requireOptions("--useConcurrentJIT=0", "--osrExitCountForReoptimization=2000000000", "--osrExitCountForReoptimizationFromLoop=2000000000", "--useGlobalInliningPlanner=0")
//@ runDefault("--useFTLJIT=0")
//@ runDefault("--useFTLJIT=0", "--maximumFunctionForCallInlineCandidateBytecodeCostForDFG=5000")
//@ runDefault("--useFTLJIT=0", "--maximumFunctionForCallInlineCandidateBytecodeCostForDFG=5000", "--maximumInliningCallerBytecodeCost=100")
//@ runDefault("--useFTLJIT=0", "--maximumFunctionForCallInlineCandidateBytecodeCostForDFG=5000", "--sampleCCode=1")
//@ runDefault("--thresholdForFTLOptimizeAfterWarmUp=1000")
//@ runDefault("--thresholdForFTLOptimizeAfterWarmUp=1000", "--maximumFunctionForCallInlineCandidateBytecodeCostForFTL=5000")
//@ runDefault("--thresholdForFTLOptimizeAfterWarmUp=1000", "--maximumFunctionForCallInlineCandidateBytecodeCostForFTL=5000", "--maximumInliningCallerBytecodeCost=100")

// The exit profiles the locals in a C function that does not tell the VM which frame called it.
// In each tier the generator is compiled on its own, inlined into caller(), or inlined into next(), which a tail call has left.
if (platformSupportsSamplingProfiler() && $vm.useDFGJIT()) {
    load("./sampling-profiler/samplesWithoutFrames.js", "caller relative");

    const isOptimized = $vm.useFTLJIT() ? "$vm.ftlTrue()" : "$vm.dfgTrue()";
    const locals = Array.from({ length: 100 }, (_, i) => "local" + i);
    const generator = new Function(`return function* generator(box) {
        let ${locals.map(local => local + " = 1")};
        for (;;) {
            local0 = box.value;
            yield;
            box.result = local0 + 1;
            box.generatorIsOptimized = ${isOptimized};
            if (box.looksAtFrame)
                box.frameHasBaselineCode = $vm.baselineJITTrue();
            if (box.isDone)
                return [${locals}];
        }
    }`)();
    const box = { value: 1, result: 0, looksAtFrame: false, frameHasBaselineCode: false, generatorIsOptimized: false, callerIsOptimized: false, callerStaysOptimized: false, isDone: false };
    const iterator = generator(box);

    // The conversion is made by a function that does tell, so that this is the last frame to be known.
    const caller = new Function("box", "iterator", "object", `return function caller() {
        box.callerIsOptimized = ${isOptimized};
        String(object);
        iterator.next();
        box.callerStaysOptimized = ${isOptimized};
    }`)(box, iterator, { });
    noInline(caller);

    // A profile reifies names. The first of each kind of function jettisons the code that watches their structure.
    for (const kindOfFunction of [caller, generator, iterator.next, preciseTime, () => { }, { method() { } }.method, Tally.prototype.update])
        kindOfFunction.name;

    startSamplingProfiler({ intervalInMicroseconds: 50, recordsSamplesWithoutFrames: true });
    pauseSamplingProfiler();
    for (let i = 0; i < testLoopCount * 3 || !box.generatorIsOptimized || !box.callerIsOptimized; i++) {
        if (!(i % 1000))
            failIfOutOfTime(() => "not optimized");
        box.value = i & 1;
        box.looksAtFrame = !(i & 7);
        caller();
    }
    box.looksAtFrame = true;
    caller();
    assert(box.generatorIsOptimized, "exits too early");

    const options = jscOptions();
    const isInlined = options["maximumFunctionForCallInlineCandidateBytecodeCostFor" + ($vm.useFTLJIT() ? "FTL" : "DFG")] === 5000;
    const isInlinedIntoCaller = isInlined && options.maximumInliningCallerBytecodeCost !== 100;
    assert(box.frameHasBaselineCode === isInlined, "is inlined: " + box.frameHasBaselineCode);

    box.looksAtFrame = false;
    box.value = "not an integer";
    caller(); // Saves it.
    caller();
    const isRight = tally => {
        const total = tally.withStackIncluding("caller") + tally.withStack("(program)");
        return total >= 200 && tally.withStackIncluding("generator", "generatorResume") > total * 2 / 3;
    };
    new Tally().repeatUntil(isRight, sampleOnly(() => {
        for (const end = preciseTime() + 0.002; preciseTime() < end;)
            caller();
        assert(box.callerIsOptimized && !box.generatorIsOptimized, "does not exit");
        assert(box.callerStaysOptimized !== isInlinedIntoCaller, "exits from another function");
    }));
}
