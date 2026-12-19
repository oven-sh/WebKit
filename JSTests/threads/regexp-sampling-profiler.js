//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// Long enough for the other threads to be allowed to collect during a search.
const text = "abc def ".repeat(50000);

function profile() {
    startSamplingProfiler();
    for (const [regExp, method] of [[/(.+)/i, "exec"], [/[a-z ]+$/, "test"]]) {
        const deadline = preciseTime() + 60;
        do {
            assert(preciseTime() < deadline, `no samples of ${regExp}`);
            regExp[method](text);
        } while (!samplingProfilerStackTraces().traces.some(trace => trace.frames[0].name === String(regExp)));
    }
}

if (platformSupportsSamplingProfiler()) {
    new Thread(profile).join();
    profile();
}
