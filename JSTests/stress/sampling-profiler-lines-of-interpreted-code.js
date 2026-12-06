//@ runDefault("--useJIT=0")
//@ runDefault("--useJIT=0", "--sampleCCode=1")
//@ runDefault("--useJIT=0", "--collectExtraSamplingProfilerData=1")
//@ runDefault("--useAOT=1") if $aot

if (platformSupportsSamplingProfiler()) {
    load("./sampling-profiler/lines.js", "caller relative");

    startSamplingProfiler({ intervalInMicroseconds: 50 });
    const withoutCalls = defineFunction("withoutCalls", `0; for (let i = 0; i < ${testLoopCount * 10}; i++) result += i`, 1);
    expectFewOnWrongLine("withoutCalls", 1 / 10, line => line !== lineOfInitialValue, () => callInTurn(leavesOffset, withoutCalls));
    // The offset of the call is among those of the statements.
    expectFewOnWrongLine("inPrologue", 1 / 20, isNotRunOrNone, defineCaller(0, defineFunction("inPrologue", "0", 3), "callee(false);"));
}
