//@ runDefault("--forceSamplingProfilerToBeFullAtSize=8")

if (platformSupportsSamplingProfiler()) {
    load("./sampling-profiler/samplesWithoutFrames.js", "caller relative");

    const size = jscOptions().forceSamplingProfilerToBeFullAtSize;
    const create = recordsSamplesWithoutFrames => createSamplingProfiler({ intervalInMicroseconds: 100, recordsSamplesWithoutFrames });
    const note = "(there was no room for more)";
    const leaveVM = () => new Promise(resolve => setTimeout(resolve, 1));

    // One that is released after each step shares all its samples but the first with those that have room.
    async function repeatUntil(isDone, step, recordsSamplesWithoutFrames = true) {
        const witness = create(recordsSamplesWithoutFrames);
        await new Tally(witness.releaseSamples).repeatAsyncUntil(isDone, step);
        witness.shutdown();
    }

    function check(name, { stackTraces, withoutFrames, timestampOfDroppedSample }, time) {
        const description = name + ": " + JSON.stringify({ stackTraces, withoutFrames, timestampOfDroppedSample, time });
        assert(stackTraces.length + withoutFrames.length === size, "wrong size: " + description);
        assert(timestampOfDroppedSample < time, "not the first that was dropped: " + description);
        assert(stackTraces.every(({ timestamp }) => timestamp < timestampOfDroppedSample), "it went on with stack traces: " + description);
        assert(withoutFrames.every(({ last }) => last < timestampOfDroppedSample), "it went on with a run: " + description);
    }

    const steps = {
        stackTraces: () => spin(0.3),
        async runs() {
            setSamplingProfilerThreadIsIdle(true);
            await leaveVM();
            setSamplingProfilerThreadIsIdle(false);
            await leaveVM();
        },
        async both() {
            setSamplingProfilerThreadIsIdle(true);
            await leaveVM();
            spin(0.3);
        },
        collections: () => (fullGC(), spin(0.1)),
    };

    runAsyncTest(async () => {
        const profilers = Array.from({ length: 5 }, () => create(true));
        for (const [name, step] of Object.entries(steps)) {
            // That makes room. What takes the last place is not the same for all.
            for (const profiler of profilers) {
                profiler.releaseSamples();
                await step();
            }
            await repeatUntil(tally => tally.total >= 5 * size, step);

            // The first sample after a pause needs a place of its own.
            for (let i = 0; i <= size; i++) {
                for (const profiler of profilers) {
                    profiler.pause();
                    profiler.start();
                    profiler.report();
                }
                await repeatUntil(tally => tally.total >= 2, step);
            }

            const time = $.agent.monotonicNow();
            await repeatUntil(tally => tally.total >= 2, step);
            for (const profiler of profilers)
                check(name, profiler.releaseSamples(), time);
        }
        for (const profiler of profilers) {
            profiler.pause();
            profiler.releaseSamples();
            assert(profiler.releaseSamples().timestampOfDroppedSample === undefined, "an empty one has dropped nothing");
            assert(!profiler.report().includes(note), profiler.report());
            profiler.shutdown();
        }

        const onlyStackTraces = create(false);
        await repeatUntil(tally => tally.total >= size + 2, steps.stackTraces, false);
        const time = $.agent.monotonicNow();
        await repeatUntil(tally => tally.total >= 2, steps.stackTraces, false);
        assert(onlyStackTraces.report().split(`Total samples: ${size} ${note}`).length === 3, onlyStackTraces.report());
        check("only stack traces", onlyStackTraces.releaseSamples(), time);
        onlyStackTraces.shutdown();

        startSamplingProfiler({ intervalInMicroseconds: 100 });
        for (let i = 0; i < 2; i++) {
            await repeatUntil(tally => tally.total >= size + 2, steps.stackTraces, false);
            assert(samplingProfilerStackTraces().traces.length === size, "that makes room as well");
        }
        pauseSamplingProfiler();

        // A run that has the last place needs no other to go on.
        setSamplingProfilerThreadIsIdle(true);
        const profiler = create(true);
        for (let wentOn = false; !wentOn;) {
            failIfOutOfTime(() => "it did not go on");
            profiler.releaseSamples();
            for (let i = 0; i < size; i++) {
                profiler.pause();
                profiler.start();
                await leaveVM();
            }
            const { stackTraces, withoutFrames } = profiler.releaseSamples();
            const run = withoutFrames.at(-1);
            wentOn = stackTraces.length + withoutFrames.length === size && run?.count > 1 && !(stackTraces.at(-1)?.timestamp > run.first);
        }
        profiler.shutdown();
    });
}
