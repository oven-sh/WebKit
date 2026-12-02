//@ skip if not $jitTests
//@ runDefault("--useConcurrentJIT=0", "--useDFGJIT=0", "--thresholdForJITAfterWarmUp=20")
//@ runDefault("--useConcurrentJIT=0", "--useDFGJIT=0", "--thresholdForJITAfterWarmUp=30")

if (platformSupportsSamplingProfiler()) {
    load("./sampling-profiler/lines.js", "caller relative");

    let numberOfFunctions = 0;
    function callTwice() {
        const isCompiled = defineFunction("isCompiled", numberOfFunctions++, 40);
        callInTurn(leavesOffset, isCompiled);
        callInTurn(leavesOffset, isCompiled);
    }
    // Then the call site links no more.
    while (numberOfFunctions < jscOptions().maxPolymorphicCallVariantListSize * 4)
        callTwice();

    const isCompiledOnEntry = jscOptions().thresholdForJITAfterWarmUp === 20;
    const isOnOtherLine = line => line === lineOfStatements || (line < lineOfStatements && !isCompiledOnEntry);
    startSamplingProfiler({ intervalInMicroseconds: 50 });
    expectFewOnWrongLine("isCompiled", 1 / 10, isOnOtherLine, callTwice);
}
