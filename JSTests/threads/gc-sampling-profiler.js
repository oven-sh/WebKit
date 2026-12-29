//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

if (platformSupportsSamplingProfiler()) {
    // The profiler sees the thread that has started it, here in a function that another thread has allocated.
    const spin = new Thread(() => function spin() {
        let last;
        for (let i = 0; i < 20000; ++i)
            last = { i };
        return last;
    }).join();
    // Without a map from addresses to origins, inlined code counts for its caller.
    noInline(spin);
    const state = { stop: false };
    const others = [0, 1].map(() => new Thread(() => {
        while (!Atomics.load(state, "stop"))
            spin();
    }));

    startSamplingProfiler();
    try {
        for (let seen = 0, deadline = preciseTime() + 60; seen < 5;) {
            assert(preciseTime() < deadline, "no samples");
            spin();
            if (seen % 2)
                edenGC();
            seen += samplingProfilerStackTraces().traces.some(trace => trace.frames.some(frame => frame.name === "spin"));
        }
    } finally {
        Atomics.store(state, "stop", true);
    }
    others.forEach(thread => thread.join());

    // It holds locks that a collection needs until it has suspended this thread, which has to be possible in join().
    new Thread(() => {
        for (let i = 0; i < 5; ++i) {
            Atomics.wait(state, "stop", true, 10);
            fullGC();
        }
    }).join();
}
