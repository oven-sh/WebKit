//@ slow!
//@ if $buildType == "debug" then runDefault("--maxSingleAllocationSize=524288") else skip end

if (platformSupportsSamplingProfiler()) {
    load("./sampling-profiler/samplesWithoutFrames.js", "caller relative");

    const profiler = createSamplingProfiler({ intervalInMicroseconds: 20, maximumStackDepth: 1 });
    for (let milliseconds = 200; !profiler.report().includes("(there was no room for more)"); milliseconds *= 2) {
        failIfOutOfTime(() => "it has room");
        spin(milliseconds);
    }
    profiler.shutdown();
}
