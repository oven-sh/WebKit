//@ runDefault("--useJIT=0")
//@ runDefault("--useAOT=1") if $aot

// VM::topCallFrame may still have a frame that has returned. The registers that tell do not last that long in a slow build.
if (platformSupportsSamplingProfiler() && !$vm.assertEnabled() && !$vm.asanEnabled()) {
    load("./sampling-profiler/samplesWithoutFrames.js", "caller relative");

    var nothing;
    function callee() { return nothing | 0; }
    function calls(makesCall) { return makesCall ? callee() : nothing | 0; }
    function doesNotCall(makesCall) { return makesCall ? callee() : nothing | 0; }
    function caller() {
        for (let i = 0; i < testLoopCount; i++) {
            calls(true);
            doesNotCall(false);
        }
    }

    startSamplingProfiler({ intervalInMicroseconds: 50 });
    for (let tally, attempts = 0; !(tally?.withStackIncluding("callee", "doesNotCall") + tally?.withTopFrame("(unknown)") < 3); attempts++) {
        assert(attempts < 10, `${tally}`);
        tally = new Tally().repeatUntil(tally => tally.withTopFrame("doesNotCall") >= 250, sampleOnly(() => {
            for (const end = preciseTime() + 0.005; preciseTime() < end;)
                caller();
        }));
    }
}
