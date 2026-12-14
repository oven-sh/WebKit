//@ runDefault("--forceSamplingProfilerToFailAtStackDepth=256")

if (platformSupportsSamplingProfiler()) {
    load("./sampling-profiler/samplesWithoutFrames.js", "caller relative");

    function recurse(depth) {
        if (!depth)
            return spin(1);
        recurse(depth - 1);
        return depth;
    }
    noInline(recurse);

    // There is room for that many at first, so only the first walk does not get to the frame that it cannot make sense of.
    const depth = jscOptions().forceSamplingProfilerToFailAtStackDepth;
    for (let isServed = false; !isServed;) {
        failIfOutOfTime(() => "not served");
        const profilers = [depth, Infinity].map(maximumStackDepth => createSamplingProfiler({ intervalInMicroseconds: 200, maximumStackDepth }));
        recurse(350);
        isServed = profilers[0].releaseSamples().stackTraces.some(({ frames }) => frames.includes("spin") && frames.length === depth);
        profilers.forEach(profiler => profiler.shutdown());
    }
}
