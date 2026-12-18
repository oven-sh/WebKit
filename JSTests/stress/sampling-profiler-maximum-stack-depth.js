//@ defaultRun
//@ runDefault("--samplingProfilerMaxStackDepth=50")
//@ runDefault("--samplingProfilerMaxStackDepth=320")

if (platformSupportsSamplingProfiler()) {
    load("./sampling-profiler/samplesWithoutFrames.js", "caller relative");

    function recurse(depth) {
        if (!depth)
            return spin(1);
        recurse(depth - 1);
        return depth;
    }
    noInline(recurse);

    function waitForStackTrace(isExpected, check = () => { }) {
        const tally = new Tally;
        for (;;) {
            failIfOutOfTime(() => tally);
            startSamplingProfiler();
            recurse(350);
            pauseSamplingProfiler();
            const stackTraces = tally.update();
            stackTraces.forEach(check);
            if (stackTraces.some(isExpected))
                return;
        }
    }

    const isInSpin = ({ frames }) => frames.slice(0, 2).includes("spin");
    const countRecurse = ({ frames }) => frames.filter(name => name === "recurse").length;

    // Nothing else does, from the first sample on.
    pauseSamplingProfiler();
    for (let i = 0; i < 5 && !jscOptions().samplingProfilerMaxStackDepth; i++) {
        const profiler = createSamplingProfiler({ intervalInMicroseconds: 500 });
        for (let count = 0; count < 3;) {
            failIfOutOfTime(() => count);
            profiler.start();
            recurse(2000);
            profiler.pause();
            for (const stackTrace of profiler.releaseSamples().stackTraces.filter(isInSpin)) {
                assert(countRecurse(stackTrace) === 2001, `${stackTrace.frames.length} frames`);
                count++;
            }
        }
        profiler.shutdown();
    }

    // That sample is not lost either.
    function takeOnlySample(depth) {
        if (depth)
            return takeOnlySample(depth - 1) + 0;
        const profiler = createSamplingProfiler({ intervalInMicroseconds: 1000 * 1000 * 1000, recordsSamplesWithoutFrames: true });
        let samples;
        do {
            failIfOutOfTime(() => "no sample");
            spin(1);
            samples = profiler.releaseSamples();
        } while (!samples.stackTraces.length && !samples.withoutFrames.length);
        profiler.shutdown();
        return samples.stackTraces[0]?.frames.length ?? 0;
    }
    noInline(takeOnlySample);
    for (let frames = 0; frames <= 2000 && !jscOptions().samplingProfilerMaxStackDepth; frames = takeOnlySample(2000))
        failIfOutOfTime(() => `${frames} frames`);

    // Not set, below what there is room for by then, above it, below what it has grown to, and no longer set.
    for (const maximumStackDepth of [undefined, 100, 300, 2, Infinity]) {
        const expected = jscOptions().samplingProfilerMaxStackDepth || (maximumStackDepth ?? Infinity);
        startSamplingProfiler({ intervalInMicroseconds: 500, maximumStackDepth });
        waitForStackTrace(
            stackTrace => expected === Infinity ? countRecurse(stackTrace) === 351 : isInSpin(stackTrace) && stackTrace.frames.length === expected,
            stackTrace => assert(countRecurse(stackTrace) <= expected, `${stackTrace.frames.length} frames, ${expected} at most`));
    }
}
