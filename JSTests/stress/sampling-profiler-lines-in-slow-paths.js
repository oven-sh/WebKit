//@ runDefault("--useJIT=0")
//@ runDefault("--useJIT=0", "--sampleCCode=1")
//@ runDefault("--useJIT=0", "--collectExtraSamplingProfilerData=1")
//@ runDefault("--useAOT=1") if $aot

if (platformSupportsSamplingProfiler()) {
    load("./sampling-profiler/lines.js", "caller relative");

    startSamplingProfiler({ intervalInMicroseconds: 50 });
    expectFewOnWrongLine("inLongJump", 1 / 20, isNotRunOrNone, defineCaller(20, defineFunction("inLongJump", "0", 10), "if (!i) leavesOffset(true); callee(false);"));
    // The registers that tell do not last that long in a slow build.
    if (!$vm.assertEnabled() && !$vm.asanEnabled())
        expectFewOnWrongLine("inSlowPath", 1 / 40, isNotRunOrNone, defineCaller(20, defineFunction("inSlowPath", "nothing | 0", 1), "leavesOffset(true); callee(false);"));
}
