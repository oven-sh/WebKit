//@ defaultNoEagerRun

if (platformSupportsSamplingProfiler()) {
    load("./sampling-profiler/samplesWithoutFrames.js", "caller relative");

    const milliseconds = stretchInSlowBuild(4);
    const run = () => spin(milliseconds);
    run();

    const step = () => callWithCodeBlockSetLockedFor(milliseconds, run);
    startSamplingProfiler({ intervalInMicroseconds: stretchInSlowBuild(500), recordsSamplesWithoutFrames: true });
    for (let tally, batches = 0; !(tally?.withStackIncluding("repeatUntil") > 0.8 * tally?.stackTraces);) {
        assert(batches++ < 10, `${tally}`);
        tally = new Tally().repeatUntil(tally => tally.stackTraces >= 10, sampleOnly(step));
    }
}
