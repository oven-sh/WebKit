//@ defaultNoEagerRun
//@ runDefault("--useJIT=0")
//@ runDefault("--useAOT=1") if $aot
//@ runDefault("--collectExtraSamplingProfilerData=1")

// The error is made below the frame of the call, which has no function.
if (platformSupportsSamplingProfiler()) {
    load("./sampling-profiler/samplesWithoutFrames.js", "caller relative");

    const arrowFunction = () => { }, values = [1, 2];
    function makesTailCall(callee) {
        "use strict";
        return callee();
    }
    const operations = [
        function callsNumber(callee = 1) { callee(); },
        function callsWithSpread(callee = 1) { callee(...values); },
        function constructsNumber(callee = 1) { new callee; },
        function constructsArrowFunction(callee = arrowFunction) { new callee; },
        function callsWhatHasLeftItsFrame(callee = 1) { makesTailCall(callee); },
        function constructsArrowFunctionVirtually(callee = arrowFunction) { new callee; },
    ];
    [makesTailCall, ...operations].forEach(noInline);
    const constructors = Array.from({ length: 50 }, (_, i) => new Function(`this.x = ${i};`));
    for (let i = 0; i < testLoopCount; i++)
        operations.at(-1)(constructors[i % constructors.length]);

    const hasFrameOfCOnTop = jscOptions().collectExtraSamplingProfilerData;
    async function expectOnTop(name, step) {
        const isRight = tally => tally?.withStackIncluding("(unknown)") < 3 && !tally.withStack("(no frames)")
            && (hasFrameOfCOnTop ? tally.withStackIncluding(name) : tally.withTopFrame(name)) >= tally.stackTraces / 3;
        for (let tally, attempts = 0; !isRight(tally); attempts++) {
            assert(attempts < 10, `${name}: ${tally}`);
            tally = await new Tally().repeatAsyncUntil(tally => tally.stackTraces >= 60, async () => {
                startSamplingProfiler();
                for (const end = preciseTime() + 0.002; preciseTime() < end;)
                    await step().catch(() => { });
                pauseSamplingProfiler();
            });
        }
    }

    startSamplingProfiler({ intervalInMicroseconds: stretchInSlowBuild(20) });
    pauseSamplingProfiler();
    runAsyncTest(async () => {
        for (const operation of operations)
            await expectOnTop(operation.name, async () => { operation(); });
        // Nothing is below it.
        await expectOnTop("makesTailCall", () => Promise.resolve(1).then(makesTailCall));
    });
}
