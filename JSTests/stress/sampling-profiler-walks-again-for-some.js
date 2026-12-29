//@ runDefault("--forceSamplingProfilerToFailAtStackDepth=256")

if (platformSupportsSamplingProfiler()) {
    load("./sampling-profiler/samplesWithoutFrames.js", "caller relative");

    function recurse(depth) {
        if (!depth)
            return spin(stretchInSlowBuild(1));
        recurse(depth - 1);
        return depth;
    }
    noInline(recurse);

    // There is room for that many at first. Only a walk that has no more does not get to the frame that it cannot make sense of.
    const depth = jscOptions().forceSamplingProfilerToFailAtStackDepth;
    const create = maximumStackDepth => createSamplingProfiler({ intervalInMicroseconds: stretchInSlowBuild(200), maximumStackDepth });
    function isServed(profiler) {
        profiler.releaseSamples();
        recurse(350);
        return profiler.releaseSamples().stackTraces.some(({ frames }) => frames.includes("spin") && frames.length === depth);
    }
    function repeatUntilServed(limited) {
        for (;;) {
            failIfOutOfTime(() => "not served");
            const unlimited = create(Infinity);
            // So that no sample is taken for only one of them.
            spin(stretchInSlowBuild(1));
            if (isServed(limited))
                return unlimited;
            unlimited.shutdown();
        }
    }

    const limited = create(depth);
    repeatUntilServed(limited).shutdown();

    // The room has been given back.
    const unlimited = repeatUntilServed(limited);

    // It is not while there is a use for it.
    for (let i = 0; i < 5; i++) {
        create(1).shutdown();
        assert(!isServed(limited), "it had to make room again");
    }
    limited.shutdown();
    unlimited.shutdown();
}
