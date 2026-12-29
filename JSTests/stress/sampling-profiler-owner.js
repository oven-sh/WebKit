//@ defaultNoEagerRun
//@ runDefault("--scribbleFreeCells=1", "--sweepSynchronously=1")
//@ runDefault("--verifyGC=1")
//@ runDefault("--collectContinuously=1", "--scribbleFreeCells=1")

if (platformSupportsSamplingProfiler()) {
    load("./sampling-profiler/samplesWithoutFrames.js", "caller relative");

    // It would keep what it samples, and two profilers only share their ticks if none has a shorter interval.
    pauseSamplingProfiler();

    const create = () => createSamplingProfiler({ intervalInMicroseconds: stretchInSlowBuild(200) });
    const count = (profiler, name) => profiler.releaseSamples().stackTraces.filter(({ frames }) => frames.includes(name)).length;
    function sample(name, run) {
        const witness = create();
        for (let witnessed = 0; witnessed < 3; witnessed += count(witness, name)) {
            failIfOutOfTime(() => name);
            run();
        }
        witness.shutdown();
    }

    // Only samples refer to the function, and that refers to the owner.
    function createWithOwner(name, keep) {
        const owner = { };
        const profiler = create();
        profiler.setOwner(owner);
        sample(name, new Function("spin", "owner", `return function ${name}() { spin(1); return owner; }`)(spin, owner));
        keep?.(owner);
        return { name, profiler, owner: new WeakRef(owner) };
    }

    async function collect(gc) {
        // Optimized code does not clear its frame, which would have what the calls before have left there.
        await new Promise(resolve => setTimeout(resolve));
        for (let i = 0; i < 2; i++) {
            gc();
            for (let j = 0; j < 100; j++)
                new Function(`return function other${j}() { }`)();
        }
    }

    const keptKeys = [];
    const keptMaps = [];

    runAsyncTest(async () => {
        // An owner that has survived a collection is left to a full one.
        for (const gc of jscOptions().collectContinuously ? [fullGC] : [fullGC, edenGC]) {
            for (let dead = 0; dead < 5;) {
                failIfOutOfTime(() => `${gc.name}: ${dead}`);
                const { profiler, owner } = createWithOwner("abandoned");
                await collect(gc);
                if (!owner.deref()) {
                    sample("later", function later() { spin(1); });
                    assert(!profiler.releaseSamples().stackTraces.length, "it has outlived its owner");
                    profiler.start();
                    sample("again", new Function("spin", "return function again() { spin(1); }")(spin));
                    await collect(gc);
                    assert(count(profiler, "again"), "it has no owner now");
                    dead++;
                }
                profiler.shutdown();
            }

            // However late the collector finds the owner: behind weak maps, or behind the samples of the profiler before.
            const keepBehindMaps = owner => {
                for (let i = 0; i < 20; i++) {
                    const key = { };
                    keptMaps.push(new WeakMap([[key, owner]]));
                    owner = key;
                }
                keptKeys.push(owner);
            };
            const all = [createWithOwner("behindMaps", keepBehindMaps), createWithOwner("behindSamples")];
            all.forEach(({ profiler }) => profiler.pause());
            await collect(gc);
            for (const { name, owner } of all)
                assert(owner.deref(), `${gc.name}: the owner of ${name} is gone`);
            for (const { name, profiler } of all) {
                assert(count(profiler, name), `${gc.name}: ${name} is gone`);
                profiler.shutdown();
            }
        }
    });
}
