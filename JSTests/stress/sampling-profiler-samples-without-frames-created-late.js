//@ requireOptions("--forceSamplingProfilerToMissStacks=1")
//@ defaultNoEagerRun

// What the VM has entered is known to a profiler that is only created from there.
if (platformSupportsSamplingProfiler()) {
    load("./sampling-profiler/samplesWithoutFrames.js", "caller relative");

    function expectOnly(name) {
        const profiler = createSamplingProfiler({ intervalInMicroseconds: 100, recordsSamplesWithoutFrames: true });
        const tally = new Tally(profiler.releaseSamples).repeatUntil(tally => tally.stackTraces + tally.Program >= 10, () => spin(0.2));
        profiler.shutdown();
        assert(tally.withStack(name) === tally.stackTraces && !tally.Program, `${name}: ${tally}`);
    }
    // These enter the VM again, in one way and in the other.
    function expectOnlyWhenNested(name) {
        expectOnly(name);
        JSON.stringify({ toJSON: () => expectOnly(name) });
        new Float64Array(2).sort(() => expectOnly(name));
    }

    let calleeThatLeavesItsFrame;
    const entries = {
        noArguments: run => Promise.resolve().finally(function noArguments() { run(); }),
        oneArgument: run => Promise.resolve(1).then(function oneArgument() { run(); }),
        timer: run => setTimeout(function timer() { run(); }, 0),
        asyncFunction: run => (async function asyncFunction() { await undefined; run(); })(),
        tailCaller: run => setTimeout(calleeThatLeavesItsFrame = function tailCaller() { "use strict"; return run(); }, 0),
        "bound target": run => Promise.resolve().then(function target() { run(); }.bind()),
    };

    expectOnlyWhenNested("(program)");
    runAsyncTest(async () => {
        for (const [name, enter] of Object.entries(entries)) {
            await new Promise((resolve, reject) => enter(() => {
                try {
                    resolve(expectOnlyWhenNested(name));
                } catch (error) {
                    reject(error);
                }
            }));
        }
    });
}
